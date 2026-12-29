/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_stream_proxy UPSTREAM [PORT] [OPTIONS] --  streaming reverse proxy.
// UPSTREAM is a loopback port or an HTTP(S) origin; --upstream adds targets.

#include "server.h"

#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/cli.h>
#include <xpp/http/client.h>
#include <xpp/http/proxy.h>
#include <xpp/http/server.h>
#include <xpp/http/service.h>
#include <xpp/net/addr.h>
#include <xpp/net/tcp.h>
#include <xpp/net/tls.h>
#include <xpp/option.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/service.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace {

struct Args : xpp::cli::Parser<Args> {
  xpp::String               upstream;
  uint16_t                  port    = 0;
  size_t                    workers = 4;
  bool                      http3   = false;
  xpp::Vec<xpp::String>     origins;
  xpp::Option<xpp::PathBuf> cert;
  xpp::Option<xpp::PathBuf> key;
  xpp::Option<xpp::PathBuf> ca;

  static void cli(Command &cmd) {
    cmd.arg("UPSTREAM", &Args::upstream)
      .positional()
      .help("Upstream port on 127.0.0.1 or a full HTTP(S) origin");
    cmd.arg("PORT", &Args::port)
      .positional()
      .optional()
      .max_digits(5)
      .help("Proxy port (default: let the OS choose)");
    cmd.arg("upstream", &Args::origins).help("Additional upstream origin (repeatable)");
    cmd.arg("workers", &Args::workers).min(1).help("Number of runtime workers (default 4)");
    cmd.arg("http3", &Args::http3)
      .help("Serve HTTP/3 on the HTTPS port (requires --cert and --key)");
    cmd.arg("cert", &Args::cert).help("PEM certificate chain for inbound TLS");
    cmd.arg("key", &Args::key).help("PEM private key for inbound TLS");
    cmd.arg("ca", &Args::ca).help("PEM CA certificate for outbound TLS");
  }
};

int report_error(const xpp::http::Error &error) {
  auto text = error.message().as_bytes();
  std::fprintf(stderr, "%.*s\n", static_cast<int>(text.size()),
               reinterpret_cast<const char *>(text.data()));
  return 1;
}

// A bare decimal argument selects a loopback upstream.
xpp::String origin_of(xpp::String value) {
  if (!value.empty() && value.as_bytes()[0] >= '0' && value.as_bytes()[0] <= '9') {
    auto origin = xpp::String::from_utf8("http://127.0.0.1:").unwrap();
    origin.push_str(value);
    return origin;
  }
  return value;
}

xpp::Promise<int> run(Args args) {
  if (args.cert.is_some() != args.key.is_some())
    return xpp::resolve(example::fail("--cert and --key must be given together"));
  if (args.http3 && !args.cert)
    return xpp::resolve(example::fail("--http3 requires --cert and --key"));
  auto stop = xpp::Rc<example::Shutdown>::make();
  if (!stop->install()) return xpp::resolve(example::fail("cannot register shutdown signals"));

  auto client = xpp::http::Client::builder();
  client.proxy("").timeout(30000).max_connections(256).max_connections_per_origin(128);
  if (args.ca) client.tls(args.ca.unwrap().as_path());
  auto built = client.build();
  if (!built) return xpp::resolve(report_error(built.unwrap_err()));

  auto builder = xpp::http::ReverseProxy::builder();
  builder.upstream(origin_of(std::move(args.upstream)));
  for (auto &origin : args.origins)
    builder.upstream(std::move(origin));
  auto proxy = builder.client(std::move(built).unwrap()).build();
  if (!proxy) return xpp::resolve(report_error(proxy.unwrap_err()));

  // All routers share the pool, the load samples and one admission budget.
  auto handler = xpp::http::streaming_service_handler(
    xpp::service(std::move(proxy).unwrap()).concurrency_limit(128).buffer(256).timeout(30000));

  xpp::http::ServeOptions options;
  options.shutdown = stop->signal.cancelled();
  options.http3    = args.http3;
  if (args.cert) {
#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
    // Clients verify this server. The example does not require client certificates.
    options.tls =
      xpp::net::TlsConfig::server(args.cert.unwrap().as_path(), args.key.unwrap().as_path())
        .with_skip_verify(true);
#else
    return xpp::resolve(example::fail("inbound TLS requires a TLS backend"));
#endif
  }

  auto addr   = xpp::net::SocketAddrV4::from(xpp::net::Ipv4Addr::localhost(), args.port);
  auto config = xpp::Rc<xpp::http::ServeOptions>::make(std::move(options));
  return xpp::net::TcpListener::bind(xpp::net::SocketAddr::from(addr))
    .then([stop, handler, config](xpp::io::Result<xpp::net::TcpListener> binding) {
      if (!binding) return xpp::resolve(example::fail(binding.unwrap_err().message()));
      auto local = binding->local_addr();
      if (!local) return xpp::resolve(example::fail("cannot read listener address"));
      auto port        = local.unwrap().port();
      config->on_ready = [port] {
        std::printf("Listening on 127.0.0.1:%u\n", static_cast<unsigned>(port));
        std::fflush(stdout);
      };
      auto factory = [handler] { return xpp::http::Router().fallback(handler); };
      auto service = xpp::http::serve(std::move(binding).unwrap(), factory, std::move(*config))
                       .then([stop](xpp::http::Result<void> result) {
                         return result ? 0 : report_error(result.unwrap_err());
                       });
      return stop->drain(std::move(service), "Closing unfinished requests after shutdown timeout");
    });
}

} // namespace

int main(int argc, char **argv) {
  auto args = Args::parse(argc, argv);
  if (!args) return args.unwrap_err().report();
  size_t workers = args->workers;
  if (workers > SIZE_MAX / sizeof(xpp::Executor)) return example::fail("worker count out of range");
  auto runtime = xpp::Runtime::builder().workers(workers).build();
  if (!runtime) return example::fail(xpp::runtime_error_message(runtime.unwrap_err()));
  return runtime->block_on(run, std::move(*args));
}
