/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <stdexcept>
#include <utility>

#include <xpp/event.h>
#include <xpp/http/test/server.h>
#include <xpp/promise/combinators.h>
#include <xpp/sse.h>
#include <xpp/task/spawn.h>
#include <xpp/test.h>

namespace xpp {
namespace sse {
namespace {

using Events = Stream<http::Result<Event>>;

http::Result<Option<Event>> pull(Events &events) {
  auto next = timeout(3000, events.next_result()).await();
  if (!next) throw std::runtime_error("SSE subscription timed out");
  return std::move(next).unwrap();
}

http::Response stream_response(const char *body) {
  return http::Response::builder()
    .header("Content-Type", "Text/Event-Stream ; charset=UTF-8")
    .body(body);
}

class SseSubscriptionTest : public xpp::test::Fixture {
protected:
  EventLoop loop;
  WaitScope scope{loop};
};

TEST_F(SseSubscriptionTest, ReconnectSendsOnlyCommittedIdsAndHonorsResetsAnd204) {
  unsigned           requests = 0;
  http::test::Server server([&](http::Request req) {
    EXPECT_EQ(req.method(), http::Method::Get);
    EXPECT_EQ(req.headers().get("Accept").unwrap(), "text/event-stream");
    EXPECT_EQ(req.headers().get("Cache-Control").unwrap(), "no-cache");
    EXPECT_EQ(req.headers().get("X-Reader").unwrap(), "reader");
    auto id = req.headers().get("Last-Event-ID");
    switch (++requests) {
    case 1:
      EXPECT_FALSE(id);
      return stream_response(
        "id: 1\ndata: alpha\n\nretry: 0\nid: 2\n\nid: uncommitted\ndata: partial");
    case 2:
      EXPECT_TRUE(id && id.unwrap() == "2");
      return stream_response("data: beta\n\n");
    case 3:
      EXPECT_TRUE(id && id.unwrap() == "2");
      return stream_response("id:\ndata: gamma\n\n");
    default:
      EXPECT_FALSE(id);
      return http::Response::no_content();
    }
  });
  Options            options;
  options.max_reconnects = 5;
  options.retry_ms       = 60000;
  auto client            = http::Client::builder().header("X-Reader", "reader").build().unwrap();
  auto events            = subscribe(std::move(client), server.url(), options);
  { auto unpolled = events.next(); }
  EXPECT_EQ(requests, 0u);
  auto first = pull(events).unwrap().unwrap();
  EXPECT_EQ(first.data, "alpha");
  EXPECT_EQ(first.id.unwrap(), "1");
  EXPECT_EQ(requests, 1u);
  auto second = pull(events).unwrap().unwrap();
  EXPECT_EQ(second.data, "beta");
  EXPECT_EQ(second.id.unwrap(), "2");
  EXPECT_EQ(second.retry_ms.unwrap(), 0u);
  auto third = pull(events).unwrap().unwrap();
  EXPECT_EQ(third.data, "gamma");
  ASSERT_TRUE(third.id);
  EXPECT_TRUE(third.id.unwrap().empty());
  EXPECT_FALSE(pull(events).unwrap());
  EXPECT_FALSE(pull(events).unwrap());
  EXPECT_EQ(requests, 4u);
}

TEST_F(SseSubscriptionTest, BoundedRetryDelaySurvivesCancelledPullWithoutRepeatingEvent) {
  int                requests = 0;
  http::test::Server server([&](http::Request req) {
    if (++requests == 1) return stream_response("retry: 99999999\nid: 8\ndata: first\n\n");
    EXPECT_EQ(req.headers().get("Last-Event-ID").unwrap(), "8");
    return stream_response("data: second\n\n");
  });
  Options            options;
  options.max_retry_ms   = 10;
  options.max_reconnects = 1;
  auto events            = subscribe(server.url(), options);
  EXPECT_EQ(pull(events).unwrap().unwrap().data, "first");
  // The next task must take over the running timer's wake registration.
  EXPECT_FALSE(spawn_local([&] { return timeout(0, events.next()); }).join().await());
  EXPECT_EQ(requests, 1);
  auto resumed = spawn_local([&] { return timeout(2000, events.next_result()); }).join().await();
  ASSERT_TRUE(resumed && resumed.unwrap() && resumed.unwrap().unwrap());
  EXPECT_EQ(resumed.unwrap().unwrap().unwrap().data, "second");
  EXPECT_FALSE(pull(events).unwrap());
  EXPECT_EQ(requests, 2);
}

TEST_F(SseSubscriptionTest, ResetAlsoClearsAnInitialIdFromTheClient) {
  int                requests = 0;
  http::test::Server server([&](http::Request req) {
    auto id = req.headers().get("Last-Event-ID");
    if (++requests == 1) {
      EXPECT_TRUE(id && id.unwrap() == "previous");
      return stream_response("id:\nretry: 0\n\n");
    }
    EXPECT_FALSE(id);
    return http::Response::no_content();
  });
  auto client = http::Client::builder().header("Last-Event-ID", "previous").build().unwrap();
  auto events = subscribe(std::move(client), server.url());
  EXPECT_FALSE(pull(events).unwrap());
  EXPECT_EQ(requests, 2);
}

TEST_F(SseSubscriptionTest, InactiveClientFailsWithoutStartingARetryTimer) {
  auto events = subscribe(http::Client{}, "http://127.0.0.1/events");
  auto result = timeout(0, events.next_result()).await();
  ASSERT_TRUE(result);
  ASSERT_FALSE(result.unwrap());
  EXPECT_TRUE(result.unwrap().unwrap_err().is_io());
  EXPECT_FALSE(pull(events).unwrap());
}

TEST_F(SseSubscriptionTest, AnotherTaskResumesTheSameRequestAfterCancellingAPull) {
  int                requests = 0;
  auto               entered  = xpp::async<void>();
  auto               reply    = xpp::async<http::Result<http::Response>>();
  http::test::Server server([&](http::Request) {
    ++requests;
    entered.second.resolve();
    return std::move(reply.first);
  });
  auto               events = subscribe(server.url());
  auto               first  = spawn_local([&] { return timeout(0, events.next_result()); }).join();
  EXPECT_FALSE(first.await());
  ASSERT_TRUE(timeout(2000, std::move(entered.first)).await());
  auto resumed = spawn_local([&] { return timeout(2000, events.next_result()); }).join();
  reply.second.resolve(http::Result<http::Response>(ok, stream_response("data: resumed\n\n")));
  auto next = resumed.await();
  ASSERT_TRUE(next && next.unwrap() && next.unwrap().unwrap());
  EXPECT_EQ(next.unwrap().unwrap().unwrap().data, "resumed");
  EXPECT_EQ(requests, 1);
}

TEST_F(SseSubscriptionTest, InterruptedTransferRetriesFromLastCompleteEvent) {
  int                requests = 0;
  http::test::Server server([&](http::Request req) {
    if (++requests > 1) {
      EXPECT_EQ(req.headers().get("Last-Event-ID").unwrap(), "12");
      return stream_response("data: resumed\n\n");
    }
    auto pipe  = sync::mpsc::channel<Bytes>(1);
    auto error = Arc<Option<http::Error>>::make();
    *error     = http::Error(http::Error::Kind::Io, String::from_utf8("interrupted").unwrap());
    pipe.first.try_send(Bytes::from("id: 12\ndata: committed\n\nid: 13\ndata: trunc")).unwrap();
    pipe.first.close();
    return http::Response::builder()
      .header("Content-Type", "text/event-stream")
      .body(http::Body::from_channel(std::move(pipe.second), {}, std::move(error)));
  });
  Options            options;
  options.max_reconnects = 1;
  options.retry_ms       = 1;
  auto events            = subscribe(server.url(), options);
  auto before            = pull(events);
  ASSERT_TRUE(before && before.unwrap());
  EXPECT_EQ(before.unwrap().unwrap().data, "committed");
  auto after = pull(events);
  ASSERT_TRUE(after && after.unwrap());
  EXPECT_EQ(after.unwrap().unwrap().data, "resumed");
  EXPECT_FALSE(pull(events).unwrap());
  EXPECT_EQ(requests, 2);
}

TEST_F(SseSubscriptionTest, InvalidStatusAndMimeAreTerminalEvenWithRetries) {
  int                requests = 0;
  http::test::Server server([&](http::Request req) {
    ++requests;
    if (req.url() == "/missing") return http::Response::not_found();
    if (req.url() == "/status")
      return http::Response::builder()
        .status(201)
        .header("Content-Type", "text/event-stream")
        .body();
    if (req.url() == "/suffix")
      return http::Response::builder()
        .header("Content-Type", "text/event-streamx")
        .body("data:x\n\n");
    return http::Response::ok("data:not an event\n\n");
  });
  for (const char *path : {"/missing", "/status", "/suffix", "/plain"}) {
    auto events = subscribe(http::test::url_for(server.port(), path));
    auto error  = pull(events);
    ASSERT_FALSE(error);
    EXPECT_TRUE(error.unwrap_err().is_protocol());
    EXPECT_FALSE(pull(events).unwrap());
  }
  EXPECT_EQ(requests, 4);
  for (const char *url : {"", "invalid", "ftp://localhost/a", "file:///tmp/x"}) {
    auto events = subscribe(url);
    auto error  = pull(events);
    ASSERT_FALSE(error);
    EXPECT_TRUE(error.unwrap_err().is_invalid_url());
    EXPECT_FALSE(pull(events).unwrap());
  }
}

TEST_F(SseSubscriptionTest, DecoderErrorsStopImmediatelyAndReportOnce) {
  int                requests = 0;
  http::test::Server server([&](http::Request) {
    ++requests;
    return stream_response("data: way too big\n\ndata: ignored\n\n");
  });
  Options            options;
  options.max_event_bytes = 4;
  options.retry_ms        = 0;
  auto events             = subscribe(server.url(), options);
  auto error              = pull(events);
  ASSERT_FALSE(error);
  EXPECT_FALSE(pull(events).unwrap());
  EXPECT_EQ(requests, 1);
}

TEST_F(SseSubscriptionTest, CancelBeforeHeadersThenResumeSameLiveResponseAndShutdown) {
  Option<Sender> tx;
  int            requests = 0;
  auto           server   = http::Server::builder()
                  .bind("127.0.0.1", 0)
                  .route("/events",
                         [&](http::Request) {
                           ++requests;
                           auto pipe = channel(1);
                           tx        = std::move(pipe.sender);
                           return std::move(pipe.response);
                         })
                  .build()
                  .unwrap();
  auto    running = server.serve();
  Options options;
  options.max_reconnects = 0;
  auto events            = subscribe(http::test::url_for(server.port(), "/events"), options);
  EXPECT_FALSE(timeout(0, events.next_result()).await());
  auto started = xpp::repeat_while([&] { return after(1).then([&] { return !tx; }); });
  ASSERT_TRUE(timeout(2000, std::move(started)).await());
  Event event;
  event.data  = String::from_utf8("one\ntwo").unwrap();
  event.event = String::from_utf8("notice").unwrap();
  ASSERT_TRUE(tx.unwrap().send(event).await());
  auto next = pull(events);
  ASSERT_TRUE(next && next.unwrap());
  EXPECT_EQ(next.unwrap().unwrap().event, "notice");
  EXPECT_EQ(next.unwrap().unwrap().data, event.data);
  EXPECT_EQ(requests, 1);
  EXPECT_FALSE(timeout(0, events.next()).await());
  ASSERT_TRUE(server.shutdown());
  auto stopped = timeout(2000, std::move(running)).await();
  ASSERT_TRUE(stopped && stopped.unwrap());
  EXPECT_FALSE(pull(events).unwrap());
  EXPECT_FALSE(tx.unwrap().try_send(event));
}

TEST_F(SseSubscriptionTest, RejectedContentTypeCancelsTheUnreadLiveBody) {
  Option<Sender>     tx;
  int                requests = 0;
  http::test::Server server([&](http::Request) {
    ++requests;
    auto pair = channel(1);
    tx        = std::move(pair.sender);
    return http::Response::builder()
      .header("Content-Type", "text/plain")
      .body(pair.response.into_body());
  });
  auto               events = subscribe(server.url());
  auto               error  = pull(events);
  ASSERT_FALSE(error);
  EXPECT_TRUE(error.unwrap_err().is_protocol());
  EXPECT_FALSE(pull(events).unwrap());
  ASSERT_TRUE(tx);
  // Keep the subscription alive while the server observes the disconnect.
  auto closed = repeat_while([&] {
    return tx.unwrap().send(Event{}).then([](http::Result<void> sent) { return sent.is_ok(); });
  });
  EXPECT_TRUE(timeout(2000, std::move(closed)).await());
  EXPECT_EQ(requests, 1);
}

TEST_F(SseSubscriptionTest, DroppingSubscriptionCancelsIdleResponse) {
  Option<Sender>     tx;
  http::test::Server server([&](http::Request) {
    auto channel_pair = channel(1);
    tx                = std::move(channel_pair.sender);
    Event event;
    event.data = String::from_utf8("one").unwrap();
    EXPECT_TRUE(tx.unwrap().try_send(event).unwrap());
    return std::move(channel_pair.response);
  });
  {
    auto events = subscribe(server.url());
    ASSERT_TRUE(pull(events).unwrap());
    ASSERT_FALSE(timeout(0, events.next_result()).await());
  }
  // A send can be admitted before the server notices the disconnect.
  // Waiting for another slot also covers a producer already asleep.
  auto closed = repeat_while([&] {
    return tx.unwrap().send(Event{}).then([](http::Result<void> sent) { return sent.is_ok(); });
  });
  EXPECT_TRUE(timeout(2000, std::move(closed)).await());
}

TEST(SseLifetimeTest, DestroyingTheLoopCancelsOwnedRequests) {
  Option<Events> events;
  {
    EventLoop          loop;
    WaitScope          scope(loop);
    http::test::Server server([](http::Request) { return http::Response::no_content(); });
    events = subscribe(server.url());
    EXPECT_FALSE(timeout(0, events.unwrap().next()).await());
  }
  EXPECT_THROW(events.unwrap().next().await(), TaskCancelled);
}

} // namespace
} // namespace sse
} // namespace xpp
