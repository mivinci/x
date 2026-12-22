/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_drop --send report.pdf --receive reply.zip [--listen 192.168.1.10:8080]

#include "drop_page.h"
#include "drop_signal.h"
#include "drop_transfer.h"
#include "server.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <xpp/http/server.h>
#include <xpp/net/dns.h>

#include <x/base/random.h>

namespace {

struct Config {
  const char       *address     = "127.0.0.1:0";
  const char       *source      = nullptr;
  const char       *destination = nullptr;
  bool              share_turn  = false;
  xpp::p2p::Options peer;

  bool parse(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
      if (!std::strcmp(argv[i], "--relay-only"))
        peer.relay_only = true;
      else if (!std::strcmp(argv[i], "--share-turn"))
        share_turn = true;
      else if (i + 1 == argc)
        return false;
      else if (!std::strcmp(argv[i], "--listen"))
        address = argv[++i];
      else if (!std::strcmp(argv[i], "--send"))
        source = argv[++i];
      else if (!std::strcmp(argv[i], "--receive"))
        destination = argv[++i];
      else
        return false;
    }
    return source || destination;
  }

  bool servers() {
    peer.stun_server   = std::getenv("XPP_STUN_SERVER");
    peer.turn_server   = std::getenv("XPP_TURN_SERVER");
    peer.turn_username = std::getenv("XPP_TURN_USERNAME");
    peer.turn_password = std::getenv("XPP_TURN_PASSWORD");
    if (peer.stun_server && !valid_server(peer.stun_server)) return false;
    if (!peer.turn_server)
      return !share_turn && !peer.relay_only && !peer.turn_username && !peer.turn_password;
    return valid_server(peer.turn_server) && valid_text(peer.turn_username) &&
           valid_text(peer.turn_password) &&
           std::strlen(peer.turn_username) <= XTURN_MAX_CREDENTIAL_LEN &&
           std::strlen(peer.turn_password) <= XTURN_MAX_CREDENTIAL_LEN;
  }

  static bool valid_text(const char *value) {
    return value && *value && xpp::String::from_utf8(value).is_ok();
  }

  static bool valid_server(const char *value) {
    if (!valid_text(value)) return false;
    auto server = xpp::net::parse_host_port(value);
    return server && server.unwrap().second != 0;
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

xpp::Promise<void> connect_browser(xpp::ws::WebSocket socket, xpp::Arc<example::Share> share,
                                   Config config, xpp::Bytes key) {
  // The fragment never appears in the HTTP request or the WebSocket URL.
  using Login = xpp::Option<xpp::ws::Result<xpp::Option<xpp::ws::Message>>>;
  return xpp::timeout(5000, socket.messages().next_result())
    .then([socket, share, config, key](Login login) {
      if (!login || !login.unwrap() || !login.unwrap().unwrap())
        return socket.close(1008).discard();
      const auto &message = login.unwrap().unwrap().unwrap();
      if (!message.is_text() || !(message.data() == key)) return socket.close(1008).discard();
      if (share->busy) return socket.close(1013).discard();
      auto session = xpp::Arc<Session>::make(share);
      return example::signal(
        socket, config.peer, config.share_turn, [session](xpp::p2p::DataChannel channel) {
          return example::transfer(session->share, std::move(channel)).then([session]() {});
        });
    });
}

} // namespace

int main(int argc, char **argv) {
  Config config;
  if (!config.parse(argc, argv))
    return example::fail("usage: xpp_drop [--listen IPv4:port] [--send file] [--receive new-file] "
                         "[--relay-only] [--share-turn]");
  if (!config.servers())
    return example::fail("Check XPP_STUN_SERVER and XPP_TURN_SERVER (host:port), "
                         "XPP_TURN_USERNAME and XPP_TURN_PASSWORD");
  auto address = xpp::net::SocketAddrV4::parse(config.address);
  if (!address || address.unwrap().ip().is_unspecified())
    return example::fail("Use a specific local IPv4 address and port");

  xpp::EventLoop    loop;
  xpp::WaitScope    scope(loop);
  example::Shutdown stop;
  if (!stop.install()) return example::fail("Cannot register shutdown signals");
  auto share  = xpp::Arc<example::Share>::make();
  auto opened = share->files.open(config.source, config.destination);
  if (!opened) return example::fail(opened.unwrap_err().message());
  if (config.source) {
    const char *slash = std::strrchr(config.source, '/');
    auto        name  = xpp::String::from_utf8(slash ? slash + 1 : config.source);
    if (!name) return example::fail("Use a UTF-8 file name");
    share->info.name = std::move(name).unwrap();
    share->info.size = share->files.source_size();
    if (share->info.size > example::Transfer::max_size) return example::fail("File too large");
  }
  share->info.receive = config.destination != nullptr;
  auto bound = xpp::net::TcpListener::bind(xpp::net::SocketAddr::from(address.unwrap())).await();
  if (!bound) return example::fail(bound.unwrap_err().message());
  auto local = bound.unwrap().local_addr();
  if (!local) return example::fail("Cannot get listening address");
  char token[33];
  if (!make_key(token)) return example::fail("Cannot generate link");
  auto key = xpp::Bytes::from(token);

  xpp::http::Router router;
  router.route("GET /", [](xpp::http::Request) {
    return xpp::http::Response::builder()
      .header("Content-Type", "text/html; charset=utf-8")
      .header("Cache-Control", "no-store")
      .header("Referrer-Policy", "no-referrer")
      .body(example::drop_page);
  });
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

  std::printf("Open http://%s/#%s\n", local.unwrap().to_string().c_str(), token);
  std::fflush(stdout);
  int  status = 0;
  auto service =
    xpp::http::serve(std::move(bound).unwrap(), std::move(router), stop.signal.cancelled())
      .then([&](xpp::http::Result<void> result) {
        if (!result) status = example::fail("File share failed");
      });
  if (!stop.drain(std::move(service)).await())
    std::fprintf(stderr, "Closing unfinished sessions after shutdown timeout\n");
  return status;
}
