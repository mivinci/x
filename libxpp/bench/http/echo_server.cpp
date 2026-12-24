/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * echo_server.cpp - xpp::http::serve end-to-end benchmark server
 *
 * Usage: xpp_http_echo_server [port [workers [cert.pem key.pem]]]
 *   Default port: 8080. Omit workers to serve on the listener's loop.
 *
 * Routes:
 *   GET  /ping        → 200 "pong"           (minimal response — pure QPS)
 *   GET  /echo?size=N → 200 with N bytes of 'x' (payload throughput)
 *   POST /echo        → 200 echoing the request body
 *
 * Designed to be benchmarked with wrk:
 *   wrk -t4 -c100 -d10s http://127.0.0.1:8080/ping
 *   wrk -t4 -c100 -d10s http://127.0.0.1:8080/echo?size=1024
 *   wrk -t4 -c100 -d10s -s post.lua http://127.0.0.1:8080/echo
 */

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <limits>
#include <utility>

#include <examples/shutdown.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/executor.h>
#include <xpp/http/server.h>
#include <xpp/net/addr.h>
#include <xpp/net/tcp.h>
#include <xpp/net/tls.h>
#include <xpp/vec.h>

static int usage(const char *program) {
  fprintf(stderr,
          "Usage: %s [port [workers [cert.pem key.pem]]]\n"
          "  port: 0-65535 (default 8080, 0 selects a free port)\n"
          "  workers: positive integer (omit to serve on the listener's loop)\n"
          "  Supply a PEM certificate and matching private key to enable HTTPS.\n",
          program);
  return 1;
}

template <typename T> static bool parse_number(const char *text, T &out) {
  if (*text < '0' || *text > '9') return false;
  char *end;
  errno      = 0;
  auto value = std::strtoull(text, &end, 10);
  if (errno || *end || value > std::numeric_limits<T>::max()) return false;
  out = static_cast<T>(value);
  return true;
}

static size_t parse_size(const xpp::String &url) {
  size_t size = 64; // default
  auto   q    = url.find("size=");
  if (q.is_some()) {
    auto   b = url.as_bytes();
    size_t v = 0;
    for (size_t i = q.unwrap() + 5; i < b.size(); ++i) {
      uint8_t c = b.data()[i];
      if (c < '0' || c > '9') break;
      v = v * 10 + static_cast<size_t>(c - '0');
    }
    if (v > 0) size = v;
    if (size > 1048576) size = 1048576; // cap at 1 MB
  }
  return size;
}

static xpp::http::Router make_router() {
  xpp::http::Router router;
  router.route("GET /ping", [](xpp::http::Request) { return xpp::http::Response::ok("pong"); });
  router.route("GET /echo", [](xpp::http::Request req) -> xpp::http::Response {
    xpp::Vec<uint8_t> body;
    if (body.try_resize(parse_size(req.url()), 'x').is_err()) {
      return xpp::http::Response::builder()
        .status(xpp::http::StatusCode::ServiceUnavailable)
        .body();
    }
    return xpp::http::Response::ok(xpp::Bytes::from(std::move(body)));
  });
  router.route("POST /echo", [](xpp::http::Request req) {
    return req.into_body().bytes().map_ok(
      [](xpp::Bytes body) { return xpp::http::Response::ok(std::move(body)); });
  });
  return router;
}

static void report_ready(uint16_t port) {
  fprintf(stdout, "xpp echo server listening on 0.0.0.0:%u\n", static_cast<unsigned>(port));
  fprintf(stdout, "  GET  /ping        → 200 \"pong\"\n");
  fprintf(stdout, "  GET  /echo?size=N → 200 with N bytes\n");
  fprintf(stdout, "  POST /echo        → 200 echo body\n");
  fflush(stdout);
}

static int run_server(xpp::Promise<xpp::http::Result<void>> service) {
  auto result = service.await();
  if (result.is_ok()) return 0;
  std::cerr << "HTTP service failed: " << result.unwrap_err().message() << '\n';
  return 1;
}

int main(int argc, char *argv[]) {
  uint16_t port    = 8080;
  size_t   workers = 0;
  if (argc == 4 || argc > 5) return usage(argv[0]);
  if (argc > 1 && !parse_number(argv[1], port)) return usage(argv[0]);
  if (argc > 2 && (!parse_number(argv[2], workers) || workers == 0)) return usage(argv[0]);
  if (argc == 5 && (!*argv[3] || !*argv[4])) return usage(argv[0]);

  xpp::EventLoop loop;
  if (!loop) {
    fprintf(stderr, "Failed to create event loop\n");
    return 1;
  }
  xpp::WaitScope scope(loop);

  auto address = xpp::net::SocketAddrV4::from(xpp::net::Ipv4Addr::unspecified(), port);
  auto bound   = xpp::net::TcpListener::bind(xpp::net::SocketAddr::from(address)).await();
  if (bound.is_err()) {
    fprintf(stderr, "Failed to bind 0.0.0.0:%u: %s\n", static_cast<unsigned>(port),
            bound.unwrap_err().message());
    return 1;
  }
  auto listener = std::move(bound).unwrap();
  auto local    = listener.local_addr();
  if (!local) {
    fprintf(stderr, "Failed to get listening address\n");
    return 1;
  }
  port = local.unwrap().port();

  example::Shutdown stop;
  if (stop.install().is_err()) {
    fprintf(stderr, "Failed to register shutdown signals\n");
    return 1;
  }

  try {
    if (workers == 0) {
      auto service = xpp::http::serve(std::move(listener), make_router(), stop.signal.cancelled());
      report_ready(port);
      return run_server(std::move(service));
    }

    xpp::http::ServeOptions options;
    options.on_ready = [port] { report_ready(port); };
    options.shutdown = stop.signal.cancelled();
    if (argc == 5) {
#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
      // Authenticate the server without requiring client certificates.
      options.tls = xpp::net::TlsConfig::server(argv[3], argv[4]).with_skip_verify(true);
#else
      fprintf(stderr, "HTTPS requires a TLS backend\n");
      return 1;
#endif
    }

    xpp::Runtime runtime(workers);
    auto         service =
      xpp::http::serve(std::move(listener), runtime.executors(), make_router, std::move(options));
    return run_server(std::move(service));
  } catch (const std::exception &error) {
    fprintf(stderr, "HTTP service failed: %s\n", error.what());
    return 1;
  }
}
