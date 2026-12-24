/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/promise/combinators.h>
#include <xpp/sse/sender.h>

namespace xpp {
namespace sse {
namespace {

Event message(const char *text) {
  Event event;
  event.data = String::from_utf8(text).unwrap();
  return event;
}

TEST(SseSenderTest, OpeningCommentDoesNotOccupyChannelCapacity) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      stream = channel(1);
  EXPECT_EQ(stream.response.header("Content-Type").unwrap(), "text/event-stream");
  EXPECT_EQ(stream.response.header("Cache-Control").unwrap(), "no-cache");
  auto chunks = stream.response.into_body().into_stream();
  auto first  = message("first");
  auto second = message("next");
  ASSERT_TRUE(stream.sender.try_send(first).unwrap());
  EXPECT_FALSE(stream.sender.try_send(second).unwrap());
  EXPECT_FALSE(timeout(0, stream.sender.send(second)).await());
  EXPECT_EQ(chunks.next_result().await().unwrap().unwrap(), Bytes::from(":\n\n"));
  EXPECT_FALSE(stream.sender.try_send(second).unwrap());
  EXPECT_EQ(chunks.next_result().await().unwrap().unwrap(), encode(first).unwrap());
  auto copy = stream.sender;
  ASSERT_TRUE(copy.send(second).await());
  stream.sender.close();
  EXPECT_TRUE(copy.send(first).await().is_err());
  EXPECT_TRUE(copy.try_send(second).is_err());
  EXPECT_EQ(chunks.next_result().await().unwrap().unwrap(), encode(second).unwrap());
  EXPECT_FALSE(chunks.next().await());
}

TEST(SseSenderTest, RejectedInputAndCancelledReservationReturnCapacity) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      stream  = channel(1, 18);
  auto      invalid = message("small");
  invalid.id        = String::from_utf8("bad\nid").unwrap();
  auto result       = stream.sender.try_send(invalid);
  ASSERT_FALSE(result);
  EXPECT_TRUE(result.unwrap_err().is_protocol());
  auto oversized = stream.sender.send(message("too large to fit in this event")).await();
  ASSERT_FALSE(oversized);
  EXPECT_TRUE(oversized.unwrap_err().is_body());
  EXPECT_TRUE(stream.sender.try_send(message("fits")).unwrap());
  EXPECT_FALSE(timeout(0, stream.sender.send(message("cancel"))).await());
  auto chunks = stream.response.into_body().into_stream();
  ASSERT_TRUE(chunks.next().await());
  ASSERT_TRUE(chunks.next().await());
  EXPECT_TRUE(stream.sender.try_send(message("again")).unwrap());
  EXPECT_THROW(channel(0), std::invalid_argument);
  EXPECT_THROW(channel(1, 0), std::invalid_argument);
}

TEST(SseSenderTest, DisconnectFailsAnAlreadyQueuedSend) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      stream = channel(1);
  ASSERT_TRUE(stream.sender.try_send(message("first")).unwrap());
  auto           pending = xpp::_::_extract_node(stream.sender.send(message("queued")));
  PromiseContext cx;
  EXPECT_FALSE(pending->poll(cx));
  stream.response = http::Response::ok();
  auto result     = pending->poll(cx);
  ASSERT_TRUE(result);
  ASSERT_FALSE(result.unwrap());
  EXPECT_TRUE(result.unwrap().unwrap_err().is_io());
}

TEST(SseSenderTest, FinalPendingSendClosesQueueAtCompletionEvenIfItsNodeIsRetained) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pipe    = channel(1);
  auto      chunks  = pipe.response.into_body().into_stream();
  auto      pending = xpp::_::_extract_node(pipe.sender.send(message("last")));
  { auto final_sender = std::move(pipe.sender); }
  PromiseContext cx;
  auto           result = pending->poll(cx);
  ASSERT_TRUE(result);
  ASSERT_TRUE(result.unwrap());
  ASSERT_TRUE(chunks.next().await());
  EXPECT_EQ(chunks.next_result().await().unwrap().unwrap(), encode(message("last")).unwrap());
  auto end = timeout(0, chunks.next()).await();
  ASSERT_TRUE(end);
  EXPECT_FALSE(end.unwrap());
}

} // namespace
} // namespace sse
} // namespace xpp
