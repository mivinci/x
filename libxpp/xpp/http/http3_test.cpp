/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdio>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/promise/combinators.h>

#ifdef X_HAS_HTTP3
#include <x/quic/test_cert.h>
#endif

namespace xpp {
namespace http {
namespace {

TEST(Http3Test, BuildChecksServerBackendAndCredentials) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(Server::supports_http3(), xHttpServerSupportsHttp3() != 0);
  auto missing = Server::builder().http3().build();
  ASSERT_TRUE(missing.is_err());
  EXPECT_TRUE(missing.unwrap_err().is_protocol());
  auto invalid = Server::builder().http3().tls(net::TlsConfig::server("", "")).build();
  ASSERT_TRUE(invalid.is_err());
  EXPECT_TRUE(invalid.unwrap_err().is_protocol());
  EXPECT_TRUE(Server::builder().http3().http3(false).build().is_ok());
}

#ifdef X_HAS_HTTP3

String url(uint16_t port, const char *path = "/") {
  char buf[128];
  std::snprintf(buf, sizeof(buf), "https://127.0.0.1:%u%s", static_cast<unsigned>(port), path);
  return String::from_utf8(buf).unwrap();
}

ClientBuilder trusted_client(const quic_test::Certificate &certificate) {
  ClientBuilder builder;
  builder.tls(String::from_utf8(certificate.cert).unwrap()).timeout(5000).no_proxy("*");
  return builder;
}

TEST(Http3Test, OneRouterAdvertisesTheActualPortAndIsolatesStrictRequests) {
  EventLoop              loop;
  WaitScope              scope(loop);
  quic_test::Certificate certificate;
  ASSERT_TRUE(certificate.create());
  Version::Value seen = Version::Unknown;
  auto           server =
    Server::builder()
      .bind("127.0.0.1", 0)
      .http3()
      .tls(net::TlsConfig::server(certificate.cert, certificate.key))
      .route("GET /",
             [&](Request request) {
               seen = request.version();
               return Response::ok("welcome");
             })
      .route(
        "GET /custom",
        [](Request) { return Response::builder().header("Alt-Svc", "clear").status(204).body(); })
      .route("GET /redirect",
             [](Request) { return Response::builder().status(302).header("Location", "/").body(); })
      .route(
        "GET /downgrade",
        [](Request) {
          return Response::builder().status(302).header("Location", "http://127.0.0.1/").body();
        })
      .build()
      .unwrap();
  auto       running = server.serve();
  const auto port    = server.port();
  ASSERT_NE(port, 0);
  auto client = trusted_client(certificate).http3_only().redirect(4).build().unwrap();
  char advertised[32];
  std::snprintf(advertised, sizeof(advertised), "h3=\":%u\"", static_cast<unsigned>(port));

  auto h1    = Request::builder().http1_only().url(url(port)).body().unwrap();
  auto first = client.send(std::move(h1)).await().unwrap();
  EXPECT_EQ(first.version(), Version::H1);
  EXPECT_EQ(seen, Version::H1);
  ASSERT_TRUE(first.header("alt-svc"));
  EXPECT_EQ(first.header("alt-svc").unwrap(), advertised);
  EXPECT_EQ(first.text().await().unwrap(), "welcome");
  auto custom = Request::builder().http1_only().url(url(port, "/custom")).body().unwrap();
  auto empty  = client.send(std::move(custom)).await().unwrap();
  EXPECT_EQ(empty.status_code(), 204);
  ASSERT_TRUE(empty.header("alt-svc"));
  EXPECT_EQ(empty.header("alt-svc").unwrap(), "clear");

  if (Client::supports_http3()) {
    auto upgrade = client.get(url(port)).await().unwrap();
    EXPECT_EQ(upgrade.version(), Version::H3);
    EXPECT_EQ(seen, Version::H3);
    EXPECT_EQ(upgrade.text().await().unwrap(), "welcome");
  }

  // Some curl versions reuse a warm HTTP/1.1 connection for an HTTP/2
  // preference. Exercise strict HTTP/3 against each warm pool independently.
  client      = trusted_client(certificate).http3_only().redirect(4).build().unwrap();
  auto h2     = Request::builder().http2_prior_knowledge().url(url(port)).body().unwrap();
  auto second = client.send(std::move(h2)).await().unwrap();
  EXPECT_EQ(second.version(), Version::H2);
  EXPECT_EQ(seen, Version::H2);
  ASSERT_TRUE(second.header("alt-svc"));
  EXPECT_EQ(second.header("alt-svc").unwrap(), advertised);
  EXPECT_EQ(second.text().await().unwrap(), "welcome");

  if (Client::supports_http3()) {
    auto strict = client.get(url(port, "/redirect")).await();
    ASSERT_TRUE(strict.is_ok());
    EXPECT_EQ(strict.unwrap().version(), Version::H3);
    EXPECT_EQ(seen, Version::H3);
    EXPECT_FALSE(strict.unwrap().header("alt-svc"));
    EXPECT_EQ(strict.unwrap().text().await().unwrap(), "welcome");
    auto rejected = client.get(url(port, "/downgrade")).await();
    ASSERT_TRUE(rejected.is_err());
    EXPECT_TRUE(rejected.unwrap_err().is_protocol());
    auto next = client.get(url(port, "/custom")).await().unwrap();
    EXPECT_EQ(next.version(), Version::H3);
    EXPECT_EQ(next.status_code(), 204);
  } else {
    auto strict = client.get(url(port)).await();
    ASSERT_TRUE(strict.is_err());
    EXPECT_TRUE(strict.unwrap_err().is_protocol());
    auto preferred = Request::builder().http3().url(url(port)).body().unwrap();
    auto response  = client.send(std::move(preferred)).await().unwrap();
    EXPECT_EQ(response.version(), seen);
    EXPECT_EQ(response.text().await().unwrap(), "welcome");
  }
  // An idle curl connection cache does not drive the peer's GOAWAY.
  client = Client();
  ASSERT_TRUE(server.shutdown());
  EXPECT_TRUE(running.await());
}

TEST(Http3Test, OnlyPreferenceCanReachATcpOnlyOrigin) {
  EventLoop              loop;
  WaitScope              scope(loop);
  quic_test::Certificate certificate;
  ASSERT_TRUE(certificate.create());
  unsigned requests = 0;
  auto     server =
    Server::builder()
      .bind("127.0.0.1", 0)
      .tls(net::TlsConfig::server(certificate.cert, certificate.key).with_skip_verify(true))
      .route("GET /",
             [&](Request) {
               ++requests;
               return Response::ok("tcp");
             })
      .build()
      .unwrap();
  auto running = server.serve();
  ASSERT_NE(server.port(), 0);
  auto client    = trusted_client(certificate).http3().build().unwrap();
  auto preferred = client.get(url(server.port())).await();
  ASSERT_TRUE(preferred.is_ok());
  auto &response = preferred.unwrap();
  EXPECT_TRUE(response.version() == Version::H1 || response.version() == Version::H2);
  EXPECT_FALSE(response.header("alt-svc"));
  EXPECT_EQ(response.text().await().unwrap(), "tcp");
  ASSERT_EQ(requests, 1u);

  auto strict   = Request::builder().http3_only().url(url(server.port())).body().unwrap();
  auto rejected = client.send(std::move(strict)).await();
  EXPECT_TRUE(rejected.is_err());
  EXPECT_EQ(requests, 1u);
  ASSERT_TRUE(server.shutdown());
  EXPECT_TRUE(running.await());
}

TEST(Http3Test, ChannelUploadAndResponseCrossTheStreamWindowOnce) {
  if (!Client::supports_http3()) GTEST_SKIP() << "libcurl lacks strict HTTP/3";
  EventLoop              loop;
  WaitScope              scope(loop);
  quic_test::Certificate certificate;
  ASSERT_TRUE(certificate.create());
  unsigned requests = 0;
  auto     server   = Server::builder()
                  .bind("127.0.0.1", 0)
                  .tls(net::TlsConfig::server(certificate.cert, certificate.key))
                  .http3()
                  .route("POST /echo",
                         [&](Request req) {
                           EXPECT_EQ(req.version(), Version::H3);
                           ++requests;
                           return Response::ok(req.into_body());
                         })
                  .build()
                  .unwrap();
  auto running = server.serve();
  ASSERT_NE(server.port(), 0);
  auto         client = trusted_client(certificate).http1_only().build().unwrap();
  Vec<uint8_t> payload;
  payload.resize(320 * 1024 + 37, 0);
  for (size_t i = 0; i < payload.len(); ++i)
    payload[i] = static_cast<uint8_t>(i);
  auto bytes    = Bytes::from(std::move(payload));
  int  consumed = 0;
  auto upload   = [&] {
    auto channel = sync::mpsc::channel<Bytes>(2);
    channel.first.try_send(bytes.slice(0, 771)).unwrap();
    channel.first.try_send(bytes.slice(771, bytes.size() - 771)).unwrap();
    return Body::from_channel(std::move(channel.second), [&] { ++consumed; });
  };
  auto request = Request::builder()
                   .http3_only()
                   .method(Method::Post)
                   .url(url(server.port(), "/echo"))
                   .body(upload())
                   .unwrap();
  auto response = client.send(std::move(request)).await();
  ASSERT_TRUE(response.is_ok());
  EXPECT_EQ(response.unwrap().version(), Version::H3);
  auto data = response.unwrap().bytes().await();
  ASSERT_TRUE(data.is_ok());
  EXPECT_EQ(data.unwrap(), bytes);
  EXPECT_EQ(consumed, 2);
  EXPECT_EQ(requests, 1u);
  client = Client();
  ASSERT_TRUE(server.shutdown());
  EXPECT_TRUE(running.await());
}

#endif

} // namespace
} // namespace http
} // namespace xpp
