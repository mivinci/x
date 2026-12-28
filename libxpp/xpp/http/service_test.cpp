/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdio>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/http/service.h>
#include <xpp/http/test/server.h>
#include <xpp/http/version.h>
#include <xpp/promise.h>
#include <xpp/service.h>
#include <xpp/string.h>
#include <xpp/test/runtime.h>

#ifdef X_HAS_HTTP3
#include <x/quic/test_cert.h>
#endif

namespace xpp {
namespace http {
namespace {

Request get(const char *path = "/") {
  return Request::builder().method(Method::Get).url(path).body().unwrap();
}

String body(Result<Response> result) {
  return result.unwrap().bytes().await().unwrap().to_string().unwrap();
}

TEST(HttpService, AdaptsPlainHandlersAndPreservesApplicationErrors) {
  xpp::test::Runtime runtime;
  Router             router;
  router.route("/sync", service_handler([](Request) { return Response::ok("sync"); }));
  router.route("/async", service_handler([](Request) {
                 return after(3).then([] { return Response::ok("async"); });
               }));
  router.route("/result", service_handler([](Request) -> Result<Response> {
                 return ok(Response::ok("result"));
               }));
  router.route("/fail", service_handler([](Request) {
                 return resolve(Result<Response>(
                   err, Error(Error::Kind::Io, String::from_utf8("down").unwrap())));
               }));

  EXPECT_EQ(body(router(get("/sync")).await()), "sync");
  EXPECT_EQ(body(router(get("/async")).await()), "async");
  EXPECT_EQ(runtime.now_ms(), 3u);
  EXPECT_EQ(body(router(get("/result")).await()), "result");
  auto failure = router(get("/fail")).await();
  ASSERT_TRUE(failure.is_err());
  EXPECT_TRUE(failure.unwrap_err().is_io());
  EXPECT_EQ(failure.unwrap_err().message(), "down");
}

TEST(HttpService, OnePolicyLimitsSeparateCompositionsAndRoutes) {
  xpp::test::Runtime runtime;
  auto               policy  = ServicePolicy().concurrency_limit(1).load_shed().timeout(7);
  auto               pending = async<void>();
  int                calls   = 0;
  Router             router;
  router.layer(service_layer(policy)).route("/slow", [&](Request) {
    ++calls;
    return std::move(pending.first).then([] { return Result<Response>(ok, Response::ok()); });
  });
  router.route("/fast", [&](Request) {
    ++calls;
    return Response::ok();
  });
  auto other = service_handler(policy.wrap([&](Request) {
    ++calls;
    return Response::ok();
  }));

  auto first = runtime.spawn([&] { return router(get("/slow")); });
  runtime.run_until_idle();
  ASSERT_EQ(calls, 1);
  EXPECT_FALSE(first.is_finished());
  EXPECT_EQ(router(get("/fast")).await().unwrap().status_code(), 503);
  EXPECT_EQ(other(get()).await().unwrap().status_code(), 503);
  EXPECT_EQ(calls, 1);
  runtime.advance(7);
  ASSERT_TRUE(first.is_finished());
  EXPECT_EQ(first.join().await().unwrap().status_code(), 504);
  EXPECT_FALSE(pending.second.is_pending());
  EXPECT_EQ(router(get("/fast")).await().unwrap().status_code(), 200);
  EXPECT_EQ(calls, 2);
}

TEST(HttpService, MapsRateLimitAndOpenCircuit) {
  xpp::test::Runtime runtime;
  auto limited = service_handler(service([](Request) { return Response::ok(); }).rate_limit(1, 10));
  EXPECT_EQ(limited(get()).await().unwrap().status_code(), 200);
  EXPECT_EQ(limited(get()).await().unwrap().status_code(), 429);
  runtime.advance(10);
  EXPECT_EQ(limited(get()).await().unwrap().status_code(), 200);

  auto broken = service_handler(
    service([](Request) -> Result<Response> {
      return err(Error(Error::Kind::Connect, String::from_utf8("offline").unwrap()));
    }).circuit_breaker(1, 50));
  EXPECT_TRUE(broken(get()).await().unwrap_err().is_connect());
  EXPECT_EQ(broken(get()).await().unwrap().status_code(), 503);
}

TEST(HttpService, QueueRetainsMoveOnlyBodyAndRouteParameters) {
  xpp::test::Runtime runtime;
  auto               release = async<void>();
  int                calls   = 0;
  Router             router;
  router.layer(service_layer(ServicePolicy().concurrency_limit(1).buffer(1).load_shed()));
  router.route("/block", [&](Request) {
    return std::move(release.first).then([] { return Result<Response>(ok, Response::ok()); });
  });
  router.route("POST /echo/:id", [&](Request request, String id) {
    ++calls;
    EXPECT_EQ(id, "42");
    EXPECT_EQ(request.param("id").unwrap(), "42");
    return request.into_body().bytes().map_ok(
      [](Bytes bytes) { return Response::ok(std::move(bytes)); });
  });

  auto block = runtime.spawn([&] { return router(get("/block")); });
  runtime.run_until_idle();
  auto second = runtime.spawn([&] {
    auto request = Request::builder().method(Method::Post).url("/echo/42").body("payload");
    return router(std::move(request).unwrap());
  });
  runtime.run_until_idle();
  EXPECT_EQ(calls, 0);
  EXPECT_FALSE(second.is_finished());
  EXPECT_EQ(router(get("/block")).await().unwrap().status_code(), 503);
  release.second.resolve();
  runtime.run_until_idle();
  ASSERT_TRUE(second.is_finished());
  EXPECT_TRUE(block.join().await());
  EXPECT_EQ(body(second.join().await()), "payload");
  EXPECT_EQ(calls, 1);
}

void check_admission(Version::Value version) {
  EventLoop    loop;
  WaitScope    scope(loop);
  auto         entered     = async<void>();
  auto         release     = async<void>();
  auto         builder     = Client::builder();
  const size_t connections = version == Version::H1 ? 2 : 1;
  builder.error_for_status(false)
    .no_proxy("*")
    .timeout(5000)
    .max_connections(connections)
    .max_connections_per_origin(connections);
  if (version == Version::H1) builder.http1_only();
  if (version == Version::H2) builder.http2_prior_knowledge();
#ifdef X_HAS_HTTP3
  quic_test::Certificate certificate;
  if (version == Version::H3) {
    ASSERT_TRUE(certificate.create());
    builder.http3_only().tls(String::from_utf8(certificate.cert).unwrap());
  }
#endif
  test::Server server([&](ServerBuilder &routes) {
#ifdef X_HAS_HTTP3
    if (version == Version::H3)
      routes.http3().tls(net::TlsConfig::server(certificate.cert, certificate.key));
#endif
    routes.layer(service_layer(ServicePolicy().concurrency_limit(1).load_shed()));
    auto hold = service_handler([&](Request request) {
      EXPECT_EQ(request.version(), version);
      auto child = request.scope().spawn_local([&] {
        entered.second.resolve();
        return std::move(release.first);
      });
      return child.join().then([] { return Response::ok("joined"); });
    });
    routes.route("/hold", std::move(hold));
    routes.route("/", [](Request) { return Response::ok("free"); });
  });
  auto url = [&](const char *path) {
    char        address[64];
    const char *scheme = version == Version::H3 ? "https" : "http";
    std::snprintf(address, sizeof(address), "%s://127.0.0.1:%u%s", scheme,
                  static_cast<unsigned>(server.port()), path);
    return String::from_utf8(address).unwrap();
  };
  auto client = builder.build().unwrap();
  auto held   = client.get(url("/hold"));
  ASSERT_TRUE(timeout(5000, std::move(entered.first)).await());
  // H2 and H3 must carry the rejection on the connection with the held stream.
  auto other = client.get(url("/")).await();
  release.second.resolve();
  ASSERT_TRUE(other);
  EXPECT_EQ(other.unwrap().version(), version);
  EXPECT_EQ(other.unwrap().status_code(), 503);
  EXPECT_EQ(body(held.await()), "joined");
  EXPECT_EQ(body(client.get(url("/")).await()), "free");
}

TEST(HttpService, AdmissionAcrossHttp1Connections) {
  check_admission(Version::H1);
}

TEST(HttpService, AdmissionAcrossHttp2Streams) {
  check_admission(Version::H2);
}

#ifdef X_HAS_HTTP3
TEST(HttpService, AdmissionAcrossHttp3Streams) {
  check_admission(Version::H3);
}
#endif

TEST(HttpService, TimedOutRequestStopsItsPendingChildBeforeSending504) {
  EventLoop    loop;
  WaitScope    scope(loop);
  auto         gate = async<void>();
  test::Server server([&](ServerBuilder &builder) {
    builder.layer(service_layer(ServicePolicy().timeout(50)));
    builder.route("/", [&](Request request) {
      auto child = request.scope().spawn_local([](Promise<void> signal) { return signal; },
                                               std::move(gate.first));
      return child.join().then([] { return Result<Response>(ok, Response::ok()); });
    });
  });
  auto         client = Client::builder().error_for_status(false).build().unwrap();
  auto         reply  = timeout(5000, client.get(test::url_for(server.port()))).await();
  ASSERT_TRUE(reply);
  ASSERT_TRUE(reply.unwrap());
  EXPECT_EQ(reply.unwrap().unwrap().status_code(), 504);
  EXPECT_FALSE(gate.second.is_pending());
}

TEST(HttpService, ClientReplaysAnIdempotentGetFromAnOwnedUrl) {
  EventLoop    loop;
  WaitScope    scope(loop);
  int          calls = 0;
  test::Server server([&](Request) {
    if (++calls == 1) return Response::builder().status(StatusCode::ServiceUnavailable).body();
    return Response::ok("available");
  });
  auto         client = Client::builder().build().unwrap();
  auto         fetch =
    service([&](String url) { return client.get(url); })
      .timeout(5000)
      .retry(1, 1, [](const Error &error) {
        return error.status() && error.status().unwrap() == StatusCode::ServiceUnavailable;
      });
  auto reply = fetch(test::url_for(server.port())).await();
  ASSERT_TRUE(reply);
  EXPECT_EQ(reply.unwrap().text().await().unwrap(), "available");
  EXPECT_EQ(calls, 2);
}

} // namespace
} // namespace http
} // namespace xpp
