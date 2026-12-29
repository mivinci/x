/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * echo_server.cpp - xpp::http::serve end-to-end benchmark server
 *
 * Usage: xpp_http_echo_server [port [workers [cert.pem key.pem]]]
 *   Default port: 8080. Omit workers to serve on the listener's loop.
 *   With explicit workers, XPP_BENCH_TRACING selects off (X_TRACING=OFF)
 *   or local, propagation-only, 1%, 100% (X_TRACING=ON).
 *
 * Routes:
 *   GET  /ping        → 200 "pong"           (minimal response — pure QPS)
 *   GET  /echo?size=N → 200 with N bytes of 'x' (payload throughput)
 *   POST /echo        → 200 echoing the request body
 *   GET  /compute?seed=N → 131072 wrapping multiply-adds, decimal result
 *
 * Designed to be benchmarked with wrk:
 *   wrk -t4 -c100 -d10s http://127.0.0.1:8080/ping
 *   wrk -t4 -c100 -d10s http://127.0.0.1:8080/echo?size=1024
 *   wrk -t4 -c100 -d10s -s post.lua http://127.0.0.1:8080/echo
 */

#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

#include <examples/shutdown.h>
#include <xpp/bytes.h>
#include <xpp/http/dispatch.h>
#include <xpp/http/proxy.h>
#include <xpp/http/server.h>
#include <xpp/io/error.h>
#include <xpp/net/addr.h>
#include <xpp/net/tcp.h>
#include <xpp/net/tls.h>
#include <xpp/option.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/promise/error.h>
#include <xpp/rc.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/string.h>
#include <xpp/tracing.h>
#include <xpp/vec.h>

namespace tr = xpp::tracing;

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

static uint64_t parameter(const xpp::String &url, const char *name, uint64_t fallback) {
  auto query = url.find(name);
  if (!query) return fallback;
  auto   bytes = url.as_bytes();
  size_t start = query.unwrap() + std::strlen(name);
  if (start == bytes.size()) return fallback;
  uint64_t value = 0;
  for (size_t i = start; i < bytes.size(); ++i) {
    uint8_t c = bytes.data()[i];
    if (c < '0' || c > '9') return fallback;
    if (value > (UINT64_MAX - (c - '0')) / 10) return fallback;
    value = value * 10 + (c - '0');
  }
  return value;
}

static xpp::http::Response compute(xpp::http::Request req) {
  uint64_t value = parameter(req.url(), "seed=", 1);
  for (unsigned i = 0; i < 131072; ++i)
    value = value * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
  char text[32];
  std::snprintf(text, sizeof(text), "%" PRIu64, value);
  return xpp::http::Response::ok(text);
}

static xpp::http::Router make_router(xpp::http::Dispatch mode) {
  xpp::http::Router router;
  router.route("GET /ping", [](xpp::http::Request) { return xpp::http::Response::ok("pong"); });
  router.route("GET /compute", xpp::http::dispatch(compute, mode));
  router.route("GET /echo", [](xpp::http::Request req) -> xpp::http::Response {
    xpp::Vec<uint8_t> body;
    auto              size = parameter(req.url(), "size=", 64);
    if (!size) size = 64;
    if (size > 1048576) size = 1048576;
    if (body.try_resize(size, 'x').is_err()) {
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
  fprintf(stdout, "  GET  /compute     → 200 decimal result\n");
  fflush(stdout);
}

static const char *async_message(xpp::AsyncError error) {
  switch (error) {
  case xpp::AsyncError::Cancelled:
    return "task cancelled";
  case xpp::AsyncError::ExecutorClosed:
    return "executor closed";
  case xpp::AsyncError::WorkPoolFull:
    return "work pool full";
  case xpp::AsyncError::OutOfMemory:
    return "out of memory";
  case xpp::AsyncError::SubmissionFailed:
    return "submission failed";
  }
  return "unknown async error";
}

using Factory = xpp::http::Callback<xpp::http::Router()>;

static xpp::Promise<int> run_server(uint16_t port, bool local, const char *cert, const char *key,
                                    Factory factory) {
  auto stop = xpp::Rc<example::Shutdown>::make();
  if (!stop->install()) {
    std::fprintf(stderr, "Failed to register shutdown signals\n");
    return xpp::resolve(1);
  }
  auto address = xpp::net::SocketAddrV4::from(xpp::net::Ipv4Addr::unspecified(), port);
  return xpp::net::TcpListener::bind(xpp::net::SocketAddr::from(address))
    .then([=](xpp::io::Result<xpp::net::TcpListener> binding) mutable -> xpp::Promise<int> {
      if (!binding) {
        std::fprintf(stderr, "Bind failed: %s\n", binding.unwrap_err().message());
        return xpp::resolve(1);
      }
      auto listener = std::move(binding).unwrap();
      auto address  = listener.local_addr();
      if (!address) return xpp::resolve(1);
      auto                    port = address.unwrap().port();
      xpp::http::ServeOptions options;
      options.on_ready = [port] { report_ready(port); };
      options.shutdown = stop->signal.cancelled();
      options.http3    = std::getenv("XPP_BENCH_HTTP3") != nullptr;
      if (cert) {
#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
        options.tls = xpp::net::TlsConfig::server(cert, key).with_skip_verify(true);
#else
        (void)key;
        std::fprintf(stderr, "HTTPS requires a TLS backend\n");
        return xpp::resolve(1);
#endif
      }
      auto service =
        local ? xpp::http::serve(std::move(listener), factory(), std::move(options.shutdown))
              : xpp::http::serve(std::move(listener), std::move(factory), std::move(options));
      if (local) report_ready(port);
      return std::move(service).then([stop](xpp::http::Result<void> result) {
        if (result) return 0;
        auto message = result.unwrap_err().message().as_bytes();
        std::fprintf(stderr, "HTTP service failed: %.*s\n", static_cast<int>(message.size()),
                     reinterpret_cast<const char *>(message.data()));
        return 1;
      });
    });
}

int main(int argc, char *argv[]) {
  uint16_t port    = 8080;
  size_t   workers = 0;
  if (argc == 4 || argc > 5) return usage(argv[0]);
  if (argc > 1 && !parse_number(argv[1], port)) return usage(argv[0]);
  if (argc > 2 && (!parse_number(argv[2], workers) || workers == 0 ||
                   workers > SIZE_MAX / sizeof(xpp::Executor)))
    return usage(argv[0]);
  if (argc == 5 && (!*argv[3] || !*argv[4])) return usage(argv[0]);

  const char *tracing = std::getenv("XPP_BENCH_TRACING");
  const char *sample  = std::getenv("XPP_BENCH_FLIGHT_SAMPLE");
#ifdef _WIN32
  const auto *snapshot = _wgetenv(L"XPP_BENCH_FLIGHT_PATH");
#else
  const auto *snapshot = std::getenv("XPP_BENCH_FLIGHT_PATH");
#endif
  if (tracing && sample) {
    std::fprintf(stderr, "Set only one of XPP_BENCH_TRACING and XPP_BENCH_FLIGHT_SAMPLE\n");
    return 1;
  }
  const bool recording = tracing && std::strcmp(tracing, "off") != 0;
  if (tracing && !recording && snapshot) {
    std::fprintf(stderr, "XPP_BENCH_FLIGHT_PATH requires an active flight recorder\n");
    return 1;
  }
  if (tracing && recording != (X_TRACING != 0)) {
    std::fprintf(stderr, "XPP_BENCH_TRACING=%s requires X_TRACING=%s\n", tracing,
                 recording ? "ON" : "OFF");
    return 1;
  }
  if (snapshot && !tracing && !sample) sample = "1";
  if (std::getenv("XPP_BENCH_HTTP3") && argc != 5) {
    std::fprintf(stderr, "XPP_BENCH_HTTP3 requires workers, certificate and key\n");
    return 1;
  }
  if ((sample || tracing) && !workers) {
    std::fprintf(stderr, "%s requires an explicit worker count\n",
                 tracing ? "XPP_BENCH_TRACING" : "XPP_BENCH_FLIGHT_SAMPLE");
    return 1;
  }
  tr::Subscriber                  subscriber;
  xpp::Option<tr::FlightRecorder> recorder;
  if (recording || sample) {
    auto registry = tr::registry();
    recorder      = tr::flight_recorder();
    if (sample) {
      char        *end  = nullptr;
      const double rate = std::strtod(sample, &end);
      if (end == sample || *end || !(rate >= 0.0 && rate <= 1.0)) {
        std::fprintf(stderr, "XPP_BENCH_FLIGHT_SAMPLE must be between 0 and 1\n");
        return 1;
      }
      recorder.unwrap().sample(rate);
    }
#if X_TRACING
    else if (std::strcmp(tracing, "local")) {
      double rate;
      if (!std::strcmp(tracing, "propagation-only"))
        rate = 0.0;
      else if (!std::strcmp(tracing, "1%"))
        rate = 0.01;
      else if (!std::strcmp(tracing, "100%"))
        rate = 1.0;
      else {
        std::fprintf(stderr, "Unknown XPP_BENCH_TRACING mode: %s\n", tracing);
        return 1;
      }
      // Sample at the registry so propagation still runs for unsampled requests.
      registry.distributed("echo").sample(rate);
    }
#endif
    auto built = registry.with(recorder.unwrap()).build();
    if (!built) {
      std::fprintf(stderr, "Cannot open flight recorder: %s\n", built.unwrap_err().message());
      return 1;
    }
    subscriber = std::move(built).unwrap();
  }
  auto mode = xpp::http::Dispatch::Adaptive;
  if (auto dispatch = std::getenv("XPP_BENCH_DISPATCH")) {
    if (!std::strcmp(dispatch, "local"))
      mode = xpp::http::Dispatch::Local;
    else if (!std::strcmp(dispatch, "parallel"))
      mode = xpp::http::Dispatch::Parallel;
    else if (std::strcmp(dispatch, "adaptive"))
      return usage(argv[0]);
  }
  Factory factory = [mode] { return make_router(mode); };
  if (auto upstream = std::getenv("XPP_BENCH_UPSTREAM")) {
    auto client = xpp::http::Client::builder()
                    .http1_only()
                    .proxy("")
                    .max_connections(256)
                    .max_connections_per_origin(256)
                    .build();
    if (!client) return 1;
    auto built = xpp::http::ReverseProxy::builder()
                   .upstream(upstream)
                   .client(std::move(client).unwrap())
                   .build();
    if (!built) {
      std::fprintf(stderr, "Invalid XPP_BENCH_UPSTREAM\n");
      return 1;
    }
    auto proxy = std::move(built).unwrap();
    factory    = [proxy] { return xpp::http::Router().fallback(proxy); };
  }
  const char *cert  = argc == 5 ? argv[3] : nullptr;
  const char *key   = argc == 5 ? argv[4] : nullptr;
  auto        start = [&] {
    return run_server(port, workers == 0, cert, key, std::move(factory)).into_result();
  };
  // Stop the runtime and flush tracing before taking the flight snapshot.
  xpp::Result<int, xpp::AsyncError> result = xpp::ok(1);
  {
    auto runtime = workers ? xpp::Runtime::builder().workers(workers).subscriber(subscriber).build()
                           : xpp::Runtime::builder().build();
    if (!runtime) {
      std::fprintf(stderr, "Runtime startup failed: %s\n",
                   xpp::runtime_error_message(runtime.unwrap_err()));
      return 1;
    }
    // Bind and accept on a runtime worker so the listener counts towards the CPU budget.
    result = runtime->block_on(start);
  }
  if (subscriber) {
    if (snapshot) {
      auto saved = recorder.unwrap().snapshot(xpp::Path(snapshot)).await();
      if (!saved) {
        std::fprintf(stderr, "Cannot save flight snapshot: %s\n", saved.unwrap_err().message());
        return 1;
      }
      std::fprintf(stderr, "snapshot records=%" PRIu64 " overwritten=%" PRIu64 "\n", saved->records,
                   saved->overwritten);
    }
    const auto stats = subscriber.stats();
    std::fprintf(stderr, "flight records=%" PRIu64 " dropped=%" PRIu64 "\n", stats.accepted,
                 stats.dropped);
  }
  if (!result) {
    std::fprintf(stderr, "HTTP service failed: %s\n", async_message(result.unwrap_err()));
    return 1;
  }
  return result.unwrap();
}
