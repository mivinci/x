/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_drop --send report.pdf --receive reply.zip [--listen 192.168.1.10:8080]
// Add --cert CERT --key KEY to serve the page and WebTransport over HTTPS.

#include "drop_page.h"
#include "drop_signal.h"
#include "drop_transfer.h"
#ifdef X_HAS_WEBTRANSPORT
#include "drop_webtransport.h"
#endif
#include "server.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <xpp/cli.h>
#include <xpp/http/server.h>
#include <xpp/net/addr.h>
#include <xpp/net/dns.h>
#ifdef X_HAS_WEBTRANSPORT
#include <xpp/net/tls.h>
#include <xpp/webtransport.h>
#endif
#include <xpp/path.h>
#include <xpp/rc.h>
#include <xpp/rtc/data_channel.h>
#include <xpp/runtime.h>

#include <x/base/random.h>
#include <x/rtc/ice.h>

template <> struct xpp::cli::Value<xpp::net::SocketAddrV4> {
  static bool read(const char *text, xpp::net::SocketAddrV4 &out) {
    auto address = xpp::net::SocketAddrV4::parse(text);
    if (!address || address->ip().is_unspecified()) return false;
    out = *address;
    return true;
  }
};

namespace {

struct Args : xpp::cli::Parser<Args> {
  xpp::net::SocketAddrV4 address = xpp::net::SocketAddrV4::from(xpp::net::Ipv4Addr::localhost(), 0);
  xpp::Option<xpp::PathBuf> source;
  xpp::Option<xpp::PathBuf> destination;
#ifdef X_HAS_WEBTRANSPORT
  xpp::Option<xpp::PathBuf> cert;
  xpp::Option<xpp::PathBuf> key;
#endif
  bool relay_only = false;
  bool share_turn = false;

  static void cli(Command &cmd) {
    cmd.arg("listen", &Args::address).help("Specific local IPv4:port (default 127.0.0.1:0)");
    cmd.arg("send", &Args::source).help("File to send to the browser");
    cmd.arg("receive", &Args::destination).help("New file to receive from the browser");
#ifdef X_HAS_WEBTRANSPORT
    cmd.arg("cert", &Args::cert).help("Serve WebTransport with a trusted PEM certificate chain");
    cmd.arg("key", &Args::key).help("PEM private key matching --cert");
#endif
    cmd.arg("relay-only", &Args::relay_only).help("Use only TURN relay candidates");
    cmd.arg("share-turn", &Args::share_turn).help("Share TURN credentials with the browser");
  }
};

struct Config {
  bool                 share_turn = false;
  example::DropOptions peer;
#ifdef X_HAS_WEBTRANSPORT
  struct Identity {
    xpp::PathBuf cert;
    xpp::PathBuf key;
  };
  xpp::Option<Identity> identity;
#endif

  bool servers() {
#ifdef X_HAS_WEBTRANSPORT
    if (identity) return true;
#endif
    peer.stun_server   = std::getenv("XPP_STUN_SERVER");
    peer.turn_server   = std::getenv("XPP_TURN_SERVER");
    peer.turn_username = std::getenv("XPP_TURN_USERNAME");
    peer.turn_password = std::getenv("XPP_TURN_PASSWORD");
    if (peer.stun_server && !valid_server(peer.stun_server)) return false;
    if (!peer.turn_server)
      return !share_turn && !peer.relay_only && !peer.turn_username && !peer.turn_password;
    return valid_server(peer.turn_server) && valid_text(peer.turn_username) &&
           valid_text(peer.turn_password) &&
           std::strlen(peer.turn_username) <= XRTC_ICE_CREDENTIAL_MAX &&
           std::strlen(peer.turn_password) <= XRTC_ICE_CREDENTIAL_MAX;
  }

  static bool valid_text(const char *value) {
    return value && *value && xpp::String::from_utf8(value).is_ok();
  }

  static bool valid_server(const char *value) {
    if (!valid_text(value)) return false;
    auto server = xpp::net::parse_host_port(value);
    return server && server->second != 0;
  }
};

bool make_key(char (&key)[33]) {
  uint8_t random[16];
  if (xRandomBytes(random, sizeof(random)) != xErrno_Ok) return false;
  const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < sizeof(random); ++i) {
    key[2 * i]     = digits[random[i] >> 4];
    key[2 * i + 1] = digits[random[i] & 15];
  }
  key[32] = '\0';
  return true;
}

// Releasing the last copy also releases admission on timeout or cancellation.
struct Session {
  explicit Session(xpp::Arc<example::Share> share) : share(std::move(share)) {
    this->share->busy = true;
  }
  ~Session() {
    share->busy = false;
  }
  xpp::Arc<example::Share> share;
};

using Login = xpp::Option<xpp::ws::Result<xpp::Option<xpp::ws::Message>>>;

bool matches_key(const Login &login, const xpp::Bytes &key) {
  XPP_IF_SOME(result, login) {
    if (!*result) return false;
    XPP_IF_SOME(message, **result) {
      return message->is_text() && message->data() == key;
    }
  }
  return false;
}

xpp::Promise<void> connect_browser(xpp::ws::WebSocket socket, xpp::Arc<example::Share> share,
                                   Config config, xpp::Bytes key) {
  // The fragment never appears in the HTTP request or the WebSocket URL.
  return xpp::timeout(5000, socket.messages().next_result())
    .then([socket, share, config, key](Login login) {
      if (!matches_key(login, key)) return socket.close(1008).discard();
      if (share->busy) return socket.close(1013).discard();
      auto session = xpp::Arc<Session>::make(share);
      return example::signal(
        socket, config.peer, config.share_turn, [session](xpp::rtc::DataChannel channel) {
          return example::transfer(session->share, std::move(channel)).then([session]() {});
        });
    });
}

xpp::http::Router routes(const xpp::Arc<example::Share> &share, const Config &config,
                         const xpp::Bytes &key) {
  xpp::http::Router router;
  auto              page = [](xpp::http::Request) {
    return xpp::http::Response::builder()
      .header("Content-Type", "text/html; charset=utf-8")
      .header("Cache-Control", "no-store")
      .header("Referrer-Policy", "no-referrer")
      .body(example::drop_page);
  };
#ifdef X_HAS_WEBTRANSPORT
  if (config.identity) {
    router.route("GET /transport", page);
    router.route("CONNECT /transport", [share, key](xpp::http::Request request) {
      return xpp::webtransport::accept(
        std::move(request), [share, key](xpp::webtransport::Session session) {
          return example::drop_webtransport(std::move(session), share, key);
        });
    });
    return router;
  }
#endif
  router.route("GET /", page);
  router.route("GET /signal", [share, config, key](xpp::http::Request) {
    xpp::ws::Options options;
    options.max_message_bytes = 16384;
    options.max_write_bytes   = 16384 + 14;
    options.close_timeout_ms  = 1000;
    return xpp::ws::upgrade(
      [share, config, key](xpp::ws::WebSocket socket) {
        return connect_browser(std::move(socket), share, config, key);
      },
      options);
  });

  return router;
}

xpp::Promise<int> run(xpp::net::SocketAddr address, Config config, xpp::Arc<example::Share> share) {
  auto stop = xpp::Rc<example::Shutdown>::make();
  if (!stop->install()) return xpp::resolve(example::fail("Cannot register shutdown signals"));
  return xpp::net::TcpListener::bind(address).then(
    [stop, config, share](xpp::io::Result<xpp::net::TcpListener> bound) {
      if (!bound) return xpp::resolve(example::fail(bound.unwrap_err().message()));
      auto text = bound->local_addr()
                    .map([](const xpp::net::SocketAddr &local) { return local.to_string(); })
                    .unwrap_or({});
      if (text.empty()) return xpp::resolve(example::fail("Cannot get listening address"));
      char token[33];
      if (!make_key(token)) return xpp::resolve(example::fail("Cannot generate link"));
      auto key  = xpp::Bytes::from(token);
      auto show = [text, token](const char *scheme, const char *path) {
        std::printf("Open %s://%.*s%s#%s\n", scheme, static_cast<int>(text.len()),
                    reinterpret_cast<const char *>(text.as_bytes().data()), path, token);
        std::fflush(stdout);
      };
      xpp::Promise<xpp::http::Result<void>> serving;
#ifdef X_HAS_WEBTRANSPORT
      XPP_IF_SOME(identity, config.identity) {
        xpp::http::ServeOptions options;
        options.tls      = xpp::net::TlsConfig::server(identity->cert, identity->key);
        options.http3    = true;
        options.shutdown = stop->signal.cancelled();
        options.on_ready = [show] { show("https", "/transport"); };
        auto factory     = [share, config, key] { return routes(share, config, key); };
        serving          = xpp::http::serve(std::move(*bound), factory, std::move(options));
      }
#endif
      if (!serving) {
        show("http", "/");
        serving =
          xpp::http::serve(std::move(*bound), routes(share, config, key), stop->signal.cancelled());
      }
      auto service = serving.then([](xpp::http::Result<void> result) {
        return result ? 0 : example::fail("File share failed");
      });
      return stop->drain(std::move(service), "Closing unfinished sessions after shutdown timeout");
    });
}

} // namespace

int main(int argc, char **argv) {
  auto args = Args::parse(argc, argv);
  if (!args) return args.unwrap_err().report();
  if (!args->source && !args->destination)
    return xpp::cli::Exit(xpp::cli::ExitKind::Usage, argc, "Specify --send, --receive or both")
      .report();

  Config config;
  config.share_turn      = args->share_turn;
  config.peer.relay_only = args->relay_only;
#ifdef X_HAS_WEBTRANSPORT
  XPP_IF_SOME(cert, args->cert) {
    if (args->relay_only || args->share_turn) return example::fail("TURN options require WebRTC");
    XPP_IF_SOME(key, args->key) {
      config.identity = Config::Identity{std::move(*cert), std::move(*key)};
    }
  }
  if (!config.identity && (args->cert || args->key))
    return example::fail("Specify both --cert and --key for WebTransport");
#endif
  if (!config.servers())
    return example::fail("Check XPP_STUN_SERVER and XPP_TURN_SERVER (host:port), "
                         "XPP_TURN_USERNAME and XPP_TURN_PASSWORD");
  auto share  = xpp::Arc<example::Share>::make();
  auto opened = share->files.open(args->source, args->destination);
  if (!opened) return example::fail(opened.unwrap_err().message());
  XPP_IF_SOME(source, args->source) {
    auto name =
      source->as_path().file_name().and_then([](xpp::OsStr value) { return value.to_string(); });
    XPP_IF_SOME(file, name) {
      share->info.name = std::move(*file);
    }
    else {
      return example::fail("Use a UTF-8 file name");
    }
    share->info.size = share->files.source_size();
    if (share->info.size > example::Transfer::max_size) return example::fail("File too large");
  }
  share->info.receive = args->destination.is_some();

  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) return example::fail(xpp::runtime_error_message(runtime.unwrap_err()));
  return runtime->block_on(run, xpp::net::SocketAddr::from(args->address), config,
                           std::move(share));
}
