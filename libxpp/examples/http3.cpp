/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_http3 cert.pem key.pem [port]  --  one HTTPS router on TCP and UDP.

#include "server.h"

#include <cstdio>
#include <utility>

#include <xpp/event.h>
#include <xpp/http/server.h>
#include <xpp/net/tls.h>

int main(int argc, char **argv) {
  if (argc < 3 || argc > 4) return example::fail("usage: xpp_http3 cert.pem key.pem [port]");
  auto port = example::port_number(argc == 4 ? argv[3] : "0");
  if (!port) return example::fail("expected port 0..65535");

  xpp::EventLoop    loop;
  xpp::WaitScope    scope(loop);
  example::Shutdown stop;
  if (!stop.install()) return example::fail("cannot register shutdown signals");
  auto built =
    xpp::http::Server::builder()
      .bind("127.0.0.1", port.unwrap())
      .tls(xpp::net::TlsConfig::server(argv[1], argv[2]))
      .http3()
      .route("GET /",
             [](xpp::http::Request) { return xpp::http::Response::ok("hello over HTTP\n"); })
      .route(
        "POST /echo",
        [](xpp::http::Request request) { return xpp::http::Response::ok(request.into_body()); })
      .build();
  if (!built) return example::fail("cannot create HTTP/3 server, check the certificate and key");
  auto server  = std::move(built).unwrap();
  auto running = server.serve();
  if (!server.port()) return example::fail("cannot listen on both TCP and UDP");
  std::printf("Listening on https://127.0.0.1:%u\n", static_cast<unsigned>(server.port()));
  std::fflush(stdout);

  stop.signal.cancelled().await();
  if (!server.shutdown() || !running.await()) return example::fail("shutdown failed");
  return 0;
}
