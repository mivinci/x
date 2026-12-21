/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * body_stream_test.cpp — Tests for Body::into_stream().
 */

#include <cstdint>
#include <cstring>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/http/body.h>
#include <xpp/promise.h>
#include <xpp/stream/core.h>
#include <xpp/sync/mpsc.h>

namespace xpp {
namespace http {
namespace {

using Item = Result<Bytes>;

void expect_bytes(const Bytes &actual, const char *expected, size_t len) {
  EXPECT_EQ(actual.size(), len);
  if (actual.size() == len && len != 0) EXPECT_EQ(std::memcmp(actual.data(), expected, len), 0);
}

Error protocol_error(const char *message) {
  return Error(Error::Kind::Protocol, String::from_utf8(message).unwrap());
}

Bytes expect_ok(const Option<Item> &item) {
  EXPECT_TRUE(item.is_some());
  if (item.is_none()) return Bytes();
  const Item &result = item.unwrap();
  EXPECT_TRUE(result.is_ok());
  if (result.is_err()) return Bytes();
  return result.unwrap();
}

TEST(BodyStreamTest, EmptyIsPermanentEof) {
  EventLoop    loop;
  WaitScope    scope(loop);
  Stream<Item> stream = Body::empty().into_stream();
  auto         first  = stream.next().await();
  EXPECT_TRUE(first.is_none());
  EXPECT_TRUE(stream.next().await().is_none());
}

TEST(BodyStreamTest, OnceDeliversRemainderAfterPartialRead) {
  EventLoop loop;
  WaitScope scope(loop);
  Body      body = Body::from(Bytes::from("abcdef"));
  char      first[2];
  ASSERT_EQ(body.read(first, sizeof(first)).await().unwrap(), 2u);
  EXPECT_EQ(std::memcmp(first, "ab", 2), 0);
  EXPECT_EQ(body.remaining_size().unwrap_or(SIZE_MAX), 4u);

  Stream<Item> stream = std::move(body).into_stream();
  auto         item   = stream.next().await();
  Bytes        chunk  = expect_ok(item);
  expect_bytes(chunk, "cdef", 4);
  EXPECT_TRUE(stream.next().await().is_none());
  EXPECT_TRUE(stream.next().await().is_none());
}

TEST(BodyStreamTest, OnceEmptyBufferDoesNotConsume) {
  EventLoop loop;
  WaitScope scope(loop);
  Body      body  = Body::from("xyz");
  char      empty = '\0';
  EXPECT_EQ(body.read(&empty, 0).await().unwrap(), 0u);

  Stream<Item> stream = std::move(body).into_stream();
  auto         item   = stream.next().await();
  Bytes        chunk  = expect_ok(item);
  expect_bytes(chunk, "xyz", 3);
  EXPECT_TRUE(stream.next().await().is_none());
}

TEST(BodyStreamTest, ChannelPreservesPendingSliceAndDrainBackpressure) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel = sync::mpsc::channel<Bytes>(2);
  int       drained = 0;
  Body      body    = Body::from_channel(std::move(channel.second), [&drained] { ++drained; });
  channel.first.try_send(Bytes::from("abcdef")).unwrap();

  char prefix[2];
  ASSERT_EQ(body.read(prefix, sizeof(prefix)).await().unwrap(), 2u);
  EXPECT_EQ(std::memcmp(prefix, "ab", 2), 0);
  EXPECT_EQ(drained, 1);

  Stream<Item> stream    = std::move(body).into_stream();
  auto         rest      = stream.next().await();
  Bytes        remainder = expect_ok(rest);
  expect_bytes(remainder, "cdef", 4);
  EXPECT_EQ(drained, 1);

  EXPECT_TRUE(channel.first.try_send(Bytes::from("end")).is_ok());
  channel.first.close();
  auto  tail = stream.next().await();
  Bytes last = expect_ok(tail);
  expect_bytes(last, "end", 3);
  EXPECT_EQ(drained, 2);
  EXPECT_TRUE(stream.next().await().is_none());
  EXPECT_TRUE(stream.next().await().is_none());
}

TEST(BodyStreamTest, ChannelEmptyChunksInvokeDrainAndAreSkipped) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel = sync::mpsc::channel<Bytes>(4);
  int       drained = 0;
  Body      body    = Body::from_channel(std::move(channel.second), [&drained] { ++drained; });
  channel.first.try_send(Bytes()).unwrap();
  channel.first.try_send(Bytes()).unwrap();
  channel.first.try_send(Bytes::from("payload")).unwrap();
  channel.first.close();

  Stream<Item> stream  = std::move(body).into_stream();
  auto         item    = stream.next().await();
  Bytes        payload = expect_ok(item);
  expect_bytes(payload, "payload", 7);
  EXPECT_EQ(drained, 3);
  EXPECT_TRUE(stream.next().await().is_none());
  EXPECT_EQ(drained, 3);
}

TEST(BodyStreamTest, ChannelEarlyCloseBeforeReadIsEof) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel = sync::mpsc::channel<Bytes>(1);
  channel.first.close();

  Stream<Item> stream = Body::from_channel(std::move(channel.second)).into_stream();
  EXPECT_TRUE(stream.next().await().is_none());
  EXPECT_TRUE(stream.next().await().is_none());
}

TEST(BodyStreamTest, TransferErrorIsDeliveredOnceAfterBufferedData) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel = sync::mpsc::channel<Bytes>(2);
  auto      error   = Arc<Option<Error>>::make();
  int       drained = 0;
  Body      body = Body::from_channel(std::move(channel.second), [&drained] { ++drained; }, error);
  channel.first.try_send(Bytes::from("head")).unwrap();
  *error = some(protocol_error("truncated"));
  channel.first.close();

  Stream<Item> stream = std::move(body).into_stream();
  auto         data   = stream.next().await();
  Bytes        chunk  = expect_ok(data);
  expect_bytes(chunk, "head", 4);
  EXPECT_EQ(drained, 1);

  auto failure = stream.next().await();
  ASSERT_TRUE(failure.is_some());
  auto result = std::move(failure).unwrap();
  ASSERT_TRUE(result.is_err());
  EXPECT_TRUE(result.unwrap_err().is_protocol());
  EXPECT_EQ(result.unwrap_err().message(), "truncated");
  EXPECT_TRUE(stream.next().await().is_none());
  EXPECT_TRUE(stream.next().await().is_none());
}

TEST(BodyStreamTest, FinalInlineChunkPrecedesTheOriginalTransferError) {
  _::IncomingBody incoming;
  ASSERT_TRUE(incoming.push(Bytes::from("data")));
  *incoming.error = some(protocol_error("incomplete"));
  incoming.finish();
  auto body = incoming.take_body();
  char byte;
  ASSERT_EQ(body.read(&byte, 1).await().unwrap(), 1u);
  EXPECT_EQ(byte, 'd');
  auto stream = std::move(body).into_stream();
  auto suffix = stream.next_result().await();
  ASSERT_TRUE(suffix && suffix.unwrap());
  EXPECT_EQ(suffix.unwrap().unwrap(), Bytes::from("ata"));
  auto error = stream.next_result().await();
  ASSERT_TRUE(error.is_err());
  EXPECT_TRUE(error.unwrap_err().is_protocol());
  EXPECT_EQ(error.unwrap_err().message(), "incomplete");
  EXPECT_FALSE(stream.next_result().await().unwrap());
}

TEST(BodyStreamTest, EmptyChunksShareTheBudgetAndReleaseDrainHookOnError) {
  auto channel = sync::mpsc::channel<Bytes>(65);
  auto error   = Arc<Option<Error>>::make();
  auto count   = Arc<int>::make(0);
  auto body    = Body::from_channel(std::move(channel.second), [count] { ++*count; }, error);
  for (int i = 0; i < 65; ++i)
    ASSERT_TRUE(channel.first.try_send(Bytes()));
  *error = some(protocol_error("closed"));
  channel.first.close();

  auto stream = std::move(body).into_stream();
  EXPECT_FALSE(timeout(0, stream.next()).await());
  EXPECT_EQ(*count, 64);
  auto hook = Arc<int>::downgrade(count);
  count     = Arc<int>::make(0);
  EXPECT_FALSE(hook.is_expired());
  EXPECT_TRUE(stream.next_result().await().is_err());
  EXPECT_TRUE(hook.is_expired());
  EXPECT_FALSE(stream.next().await());
}

TEST(BodyStreamTest, TimeoutCancellationResumesPendingRead) {
  EventLoop    loop;
  WaitScope    scope(loop);
  auto         channel = sync::mpsc::channel<Bytes>(1);
  int          drained = 0;
  Body         body    = Body::from_channel(std::move(channel.second), [&drained] { ++drained; });
  Stream<Item> stream  = std::move(body).into_stream();

  auto cancelled = timeout(0, stream.next()).await();
  EXPECT_TRUE(cancelled.is_none());
  EXPECT_EQ(drained, 0);

  channel.first.try_send(Bytes::from("after")).unwrap();
  auto  resumed = stream.next().await();
  Bytes chunk   = expect_ok(resumed);
  expect_bytes(chunk, "after", 5);
  EXPECT_EQ(drained, 1);

  channel.first.close();
  EXPECT_TRUE(stream.next().await().is_none());
}

TEST(BodyStreamTest, DroppingStreamWithoutPollingClosesTheReceiver) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel = sync::mpsc::channel<Bytes>(1);
  {
    auto stream = Body::from_channel(std::move(channel.second)).into_stream();
    ASSERT_TRUE(channel.first.try_send(Bytes::from("queued")));
  }
  // Dropping the sole receiver closes the channel.
  auto second = channel.first.try_send(Bytes::from("late"));
  ASSERT_TRUE(second.is_err());
  EXPECT_EQ(second.unwrap_err().kind, sync::mpsc::TrySendError<Bytes>::Closed);
}

TEST(BodyStreamTest, BodyMoveLeavesSourceMovedFrom) {
  EventLoop    loop;
  WaitScope    scope(loop);
  Body         body   = Body::from("moved");
  Stream<Item> stream = std::move(body).into_stream();
  EXPECT_TRUE(body.is_empty());
  EXPECT_FALSE(body.is_channel());

  auto  item  = stream.next().await();
  Bytes chunk = expect_ok(item);
  expect_bytes(chunk, "moved", 5);
  EXPECT_TRUE(stream.next().await().is_none());
}

TEST(BodyStreamTest, RepeatedNextDeliversEachChunkOnce) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel = sync::mpsc::channel<Bytes>(4);
  channel.first.try_send(Bytes::from("one")).unwrap();
  channel.first.try_send(Bytes::from("two")).unwrap();
  channel.first.close();

  Stream<Item> stream = Body::from_channel(std::move(channel.second)).into_stream();
  auto         first  = stream.next().await();
  Bytes        one    = expect_ok(first);
  expect_bytes(one, "one", 3);

  auto  second = stream.next().await();
  Bytes two    = expect_ok(second);
  expect_bytes(two, "two", 3);

  EXPECT_TRUE(stream.next().await().is_none());
  EXPECT_TRUE(stream.next_result().await().unwrap().is_none());
}

} // namespace
} // namespace http
} // namespace xpp
