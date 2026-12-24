/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_http3 cert.pem key.pem [port]  --  one HTTPS router on TCP and UDP.

#include "server.h"

#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/http/server.h>
#include <xpp/net/tls.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>

namespace {

struct Service {
  example::Shutdown                     stop;
  xpp::http::Server                     server;
  xpp::Promise<xpp::http::Result<void>> running;
};

xpp::Promise<int> run(const char *cert, const char *key, uint16_t port) {
  auto service = xpp::Rc<Service>::make();
  if (!service->stop.install())
    return xpp::resolve(example::fail("cannot register shutdown signals"));
  auto built =
    xpp::http::Server::builder()
      .bind("127.0.0.1", port)
      .tls(xpp::net::TlsConfig::server(cert, key))
      .http3()
      .route("GET /",
             [](xpp::http::Request) { return xpp::http::Response::ok("hello over HTTP\n"); })
      .route(
        "POST /echo",
        [](xpp::http::Request request) { return xpp::http::Response::ok(request.into_body()); })
      .build();
  if (!built)
    return xpp::resolve(
      example::fail("cannot create HTTP/3 server, check the certificate and key"));
  service->server  = std::move(built).unwrap();
  service->running = service->server.serve();
  if (!service->server.port())
    return xpp::resolve(example::fail("cannot listen on both TCP and UDP"));
  std::printf("Listening on https://127.0.0.1:%u\n", static_cast<unsigned>(service->server.port()));
  std::fflush(stdout);

  return service->stop.signal.cancelled()
    .then([service] { return service->server.shutdown(); })
    .and_then([service] { return std::move(service->running); })
    .then(
      [](xpp::http::Result<void> result) { return result ? 0 : example::fail("shutdown failed"); });
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 3 || argc > 4) return example::fail("usage: xpp_http3 cert.pem key.pem [port]");
  auto port = example::port_number(argc == 4 ? argv[3] : "0");
  if (!port) return example::fail("expected port 0..65535");
  xpp::Runtime runtime;
  return runtime.block_on(run, argv[1], argv[2], *port);
}
