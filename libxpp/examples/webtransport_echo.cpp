/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_webtransport_echo CERT KEY [PORT] [--workers N] [--origin https://localhost]

#include "server.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/cli.h>
#include <xpp/http/server.h>
#include <xpp/io/utils.h>
#include <xpp/net/tls.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/string.h>
#include <xpp/webtransport.h>

namespace {

struct Args : xpp::cli::Parser<Args> {
  xpp::PathBuf cert, key;
  xpp::String  origin;
  uint16_t     port    = 0;
  size_t       workers = 1;

  static void cli(Command &cmd) {
    cmd.arg("CERT", &Args::cert).positional().help("PEM certificate chain");
    cmd.arg("KEY", &Args::key).positional().help("PEM private key");
    cmd.arg("PORT", &Args::port).positional().optional().max_digits(5);
    cmd.arg("workers", &Args::workers).min(1).help("Runtime workers (default 1)");
    cmd.arg("origin", &Args::origin).help("Exact allowed origin (default same origin)");
  }
};

// for_each_concurrent keeps the item alive for the entire copy.
xpp::Promise<void> echo_bi(xpp::webtransport::Result<xpp::webtransport::BiStream> &&item) {
  if (!item) return xpp::resolve();
  auto &stream = *item;
  return xpp::io::copy(stream, stream).then([&stream](xpp::io::Result<void> copied) {
    if (copied)
      stream.finish();
    else
      stream.reset(1);
  });
}

struct Echo {
  xpp::webtransport::Session session;

  xpp::Promise<void> echo_uni(xpp::webtransport::RecvStream &input) {
    return session.open_uni().then(
      [&input](xpp::webtransport::Result<xpp::webtransport::SendStream> opened) {
        if (!opened) return xpp::resolve();
        auto output = xpp::Rc<xpp::webtransport::SendStream>::make(std::move(*opened));
        return xpp::io::copy(input, *output).then([output](xpp::io::Result<void> copied) {
          if (copied)
            output->finish();
          else
            output->reset(1);
        });
      });
  }

  xpp::Promise<void> operator()() {
    auto bi  = session.incoming_bi().for_each_concurrent(32, echo_bi);
    auto uni = session.incoming_uni().for_each_concurrent(
      32, [this](xpp::webtransport::Result<xpp::webtransport::RecvStream> &&s) {
        return s ? echo_uni(*s) : xpp::resolve();
      });
    auto datagrams =
      session.datagrams().for_each([this](xpp::webtransport::Result<xpp::Bytes> message) {
        // Congestion may discard a datagram. Reliable streams keep flowing.
        XPP_IF_OK(bytes, message) {
          session.try_send_datagram(std::move(*bytes));
        }
        return xpp::resolve();
      });
    return xpp::all(std::move(bi), std::move(uni), std::move(datagrams)).discard();
  }
};

xpp::Promise<int> run(Args args) {
  auto stop = xpp::Rc<example::Shutdown>::make();
  if (!stop->install()) return xpp::resolve(example::fail("Cannot register shutdown signals"));
  auto address = xpp::net::SocketAddrV4::from(xpp::net::Ipv4Addr::localhost(), args.port);
  return xpp::net::TcpListener::bind(xpp::net::SocketAddr::from(address))
    .then([stop, args](xpp::io::Result<xpp::net::TcpListener> listener) {
      if (!listener) return xpp::resolve(example::fail(listener.unwrap_err().message()));
      auto port = listener->local_addr()
                    .map([](const xpp::net::SocketAddr &address) { return address.port(); })
                    .unwrap_or(0);
      if (!port) return xpp::resolve(example::fail("Cannot read listener address"));
      xpp::http::ServeOptions options;
      options.http3    = true;
      options.tls      = xpp::net::TlsConfig::server(args.cert, args.key);
      options.shutdown = stop->signal.cancelled();
      options.on_ready = [port] {
        std::printf("Listening on 127.0.0.1:%u\n", static_cast<unsigned>(port));
        std::fflush(stdout);
      };
      auto origin  = args.origin;
      auto factory = [origin] {
        xpp::http::Router router;
        router.route("CONNECT /echo", [origin](xpp::http::Request request) {
          return xpp::webtransport::accept(
            std::move(request),
            [](xpp::webtransport::Session session) { return xpp::lazy(Echo{std::move(session)}); },
            origin.as_str());
        });
        return router;
      };
      auto service = xpp::http::serve(std::move(*listener), factory, std::move(options))
                       .then([stop](xpp::http::Result<void> result) {
                         return result ? 0 : example::fail("WebTransport server failed");
                       });
      return stop->drain(std::move(service), "Closing unfinished WebTransport sessions");
    });
}

} // namespace

int main(int argc, char **argv) {
  auto args = Args::parse(argc, argv);
  if (!args) return args.unwrap_err().report();
  auto runtime = xpp::Runtime::builder().workers(args->workers).build();
  if (!runtime) return example::fail(xpp::runtime_error_message(runtime.unwrap_err()));
  return runtime->block_on(run, std::move(*args));
}
