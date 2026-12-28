/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/http/proxy.h>
#include <xpp/http/service.h>
#include <xpp/http/test/server.h>
#include <xpp/sync/mpsc.h>
#include <xpp/sync/semaphore.h>

namespace xpp {
namespace http {
namespace {

Request get(const char *path = "/") {
  return Request::builder().url(path).body().unwrap();
}

TEST(ReverseProxy, ValidatesConfigurationBeforeOpeningAnyConnections) {
  EXPECT_FALSE(ReverseProxy::builder().build());
  for (auto bad : {"", "ftp://host", "http://host:0", "http://user@test", "http://host/path",
                   "http://host?", "http://host#", "http://host:123456", "http://[bad]"}) {
    SCOPED_TRACE(bad);
    EXPECT_FALSE(ReverseProxy::builder().upstream(bad).build());
  }
  EXPECT_FALSE(ReverseProxy::builder().upstream("http://x", 0).build());
  EXPECT_FALSE(ReverseProxy::builder().upstream("http://x").client(Client()).build());
  EXPECT_FALSE(ReverseProxy::builder()
                 .upstream("http://x", SIZE_MAX)
                 .upstream("http://y")
                 .balance(Balance::WeightedRoundRobin)
                 .build());
  EXPECT_TRUE(ReverseProxy::builder().upstream("https://[::1]:443/").build());
}

TEST(ReverseProxy, RefusesNonOriginTargetsAndTunnels) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      proxy = ReverseProxy::builder().upstream("http://127.0.0.1:1").build().unwrap();
  for (auto bad : {"", "http://other/path", "/#fragment", "relative"})
    EXPECT_EQ(proxy(get(bad)).await().unwrap().status_code(), 400);
  auto tunnel = Request::builder().method(Method::Connect).url("other:123").body().unwrap();
  EXPECT_EQ(proxy(std::move(tunnel)).await().unwrap().status_code(), 405);
}

TEST(ReverseProxy, CopiesShareRotationAndReducedWeights) {
  EventLoop    loop;
  WaitScope    scope(loop);
  test::Server first([](Request) { return Response::ok("a"); });
  test::Server second([](Request) { return Response::ok("b"); });
  for (auto mode : {Balance::RoundRobin, Balance::WeightedRoundRobin}) {
    auto proxy = ReverseProxy::builder()
                   .upstream(first.url(), 2000000)
                   .upstream(second.url(), 1000000)
                   .balance(mode)
                   .build()
                   .unwrap();
    auto   copy = proxy;
    String order;
    for (int i = 0; i < 6; ++i) {
      auto response = (i % 2 ? proxy : copy)(get()).await();
      ASSERT_TRUE(response);
      order.push_str(response->text().await().unwrap());
    }
    EXPECT_EQ(order, mode == Balance::RoundRobin ? "ababab" : "abaaba");
  }
}

TEST(ReverseProxy, InterleavesLargeCoprimeWeights) {
  EventLoop    loop;
  WaitScope    scope(loop);
  test::Server a([](Request) { return Response::ok("a"); });
  test::Server b([](Request) { return Response::ok("b"); });
  auto         proxy = ReverseProxy::builder()
                 .upstream(a.url(), 1001)
                 .upstream(b.url(), 1000)
                 .balance(Balance::WeightedRoundRobin)
                 .build()
                 .unwrap();
  String tags;
  for (int i = 0; i < 8; ++i)
    tags.push_str(proxy(get()).await().unwrap().text().await().unwrap());
  EXPECT_EQ(tags, "abababab");
}

TEST(ReverseProxy, BusyUntilResponseEofOrDrop) {
  EventLoop    loop;
  WaitScope    scope(loop);
  test::Server first([](Request) { return Response::ok("a"); });
  test::Server second([](Request) { return Response::ok("b"); });
  auto         proxy =
    ReverseProxy::builder().upstream(first.url()).upstream(second.url()).build().unwrap();
  // Hold two unread responses. Whichever one is consumed first becomes
  // the only idle choice. The other remains busy across repeated calls.
  auto a      = proxy(get()).await().unwrap();
  auto b      = proxy(get()).await().unwrap();
  auto chosen = a.text().await().unwrap();
  for (int i = 0; i < 5; ++i) {
    auto next = proxy(get()).await().unwrap();
    EXPECT_EQ(next.text().await().unwrap(), chosen);
  }
  auto held = proxy(get()).await().unwrap();
  b         = Response();
  auto next = proxy(get()).await().unwrap();
  EXPECT_NE(next.text().await().unwrap(), chosen);
  EXPECT_EQ(held.text().await().unwrap(), chosen);
}

TEST(ReverseProxy, FailedUpstreamAndDeadlineBecomeGatewayResponses) {
  EventLoop    loop;
  WaitScope    scope(loop);
  test::Server unreachable([](Request) { return Response::ok(); });
  auto         url = unreachable.url();
  unreachable.close();
  auto client = Client::builder().timeout(100).proxy("").build().unwrap();
  auto proxy  = ReverseProxy::builder().upstream(url).client(client).build().unwrap();
  EXPECT_EQ(proxy(get()).await().unwrap().status_code(), 502);
  auto         blocked = xpp::async<void>();
  test::Server pending([&](Request) {
    return blocked.first.then([] { return Result<Response>(ok, Response::ok()); });
  });
  auto slow     = ReverseProxy::builder().upstream(pending.url()).client(client).build().unwrap();
  auto response = slow(get()).await();
  blocked.second.resolve();
  ASSERT_TRUE(response);
  EXPECT_EQ(response->status_code(), 504);
}

TEST(ReverseProxy, TemporaryProxyKeepsAPendingUploadAlive) {
  EventLoop    loop;
  WaitScope    scope(loop);
  auto         entered = xpp::async<void>();
  test::Server upstream([&](Request request) {
    entered.second.resolve();
    return Response::ok(request.into_body());
  });
  auto         chunks = sync::mpsc::channel<Bytes>(2);
  auto         req    = Request::builder()
               .method(Method::Post)
               .url("/")
               .body(Body::from_channel(std::move(chunks.second)))
               .unwrap();
  auto response = ReverseProxy::builder().upstream(upstream.url()).build().unwrap()(std::move(req));
  ASSERT_TRUE(timeout(5000, std::move(entered.first)).await());
  ASSERT_TRUE(chunks.first.try_send(Bytes::from("first")));
  auto reply = timeout(5000, std::move(response)).await();
  ASSERT_TRUE(reply);
  ASSERT_TRUE(reply.unwrap());
  ASSERT_TRUE(chunks.first.try_send(Bytes::from("second")));
  chunks.first.close();
  auto text = timeout(5000, reply.unwrap()->text()).await();
  ASSERT_TRUE(text);
  ASSERT_TRUE(text.unwrap());
  EXPECT_EQ(text.unwrap().unwrap(), "firstsecond");
}

TEST(HttpStreamPermit, FollowsTheConsumerThroughReadsErrorsAndCancellation) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      handler = streaming_service_handler(
    xpp::service([](Request request) { return Response::ok(request.into_body()); })
      .concurrency_limit(1)
      .load_shed());
  auto status   = [&] { return handler(get()).await().unwrap().status_code(); };
  auto transfer = [&](Body body) {
    return handler(Request::builder().url("/").body(std::move(body)).unwrap()).await().unwrap();
  };
  auto channel  = sync::mpsc::channel<Bytes>(1);
  auto response = transfer(Body::from_channel(std::move(channel.second)));
  auto body     = response.into_body();
  EXPECT_EQ(status(), 503);
  channel.first.try_send(Bytes::from("ok")).unwrap();
  channel.first.close();
  char c;
  EXPECT_EQ(body.read(&c, 1).await().unwrap(), 1u);
  EXPECT_EQ(status(), 503);
  auto stream = std::move(body).into_stream();
  ASSERT_TRUE(stream.next().await());
  EXPECT_EQ(status(), 503);
  EXPECT_FALSE(stream.next().await());
  EXPECT_EQ(status(), 200);
  {
    auto open    = sync::mpsc::channel<Bytes>(1);
    auto dropped = transfer(Body::from_channel(std::move(open.second)));
    EXPECT_EQ(status(), 503);
  }
  EXPECT_EQ(status(), 200);
  auto failed = sync::mpsc::channel<Bytes>(1);
  auto error =
    Arc<Option<Error>>::make(Error(Error::Kind::Body, String::from_utf8("bad").unwrap()));
  auto failure = transfer(Body::from_channel(std::move(failed.second), {}, error));
  failed.first.close();
  EXPECT_EQ(status(), 503);
  EXPECT_FALSE(failure.body().read(&c, 1).await());
  EXPECT_EQ(status(), 200);
}

TEST(HttpStreamPermit, AnEmptyCompletedStreamDoesNotRetainPermits) {
  EventLoop    loop;
  WaitScope    scope(loop);
  test::Server upstream([](Request) { return Response::builder().status(204).body(); });
  auto         client   = Client::builder().proxy("").timeout(5000).build().unwrap();
  auto         response = client.get(upstream.url()).await().unwrap();
  auto         body     = response.into_body();
  ASSERT_EQ(body.remaining_size().unwrap(), 0u);
  sync::Semaphore slots(1);
  body.hold(slots.try_acquire().unwrap());
  EXPECT_EQ(slots.available_permits(), 1u);
}

TEST(HttpStreamPermit, BufferedBodiesAndStackedGuardsReleaseExactlyOnce) {
  EventLoop       loop;
  WaitScope       scope(loop);
  sync::Semaphore slots(2);
  Body            body = Body::from("ab");
  body.hold(slots.try_acquire().unwrap());
  body.hold(slots.try_acquire().unwrap());
  EXPECT_EQ(slots.available_permits(), 0u);
  char c;
  EXPECT_EQ(body.read(&c, 1).await().unwrap(), 1u);
  EXPECT_EQ(slots.available_permits(), 0u);
  EXPECT_EQ(body.read(&c, 1).await().unwrap(), 1u);
  EXPECT_EQ(slots.available_permits(), 2u);
  body.hold(slots.try_acquire().unwrap());
  EXPECT_EQ(slots.available_permits(), 2u);
}

} // namespace
} // namespace http
} // namespace xpp
