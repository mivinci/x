/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * decode_test.cpp — Tests for Stream<http::Result<Event>> SSE decoding.
 */

#include <cstddef>
#include <cstdint>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/http/body.h>
#include <xpp/http/error.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
#include <xpp/sse/decode.h>
#include <xpp/stream.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task/spawn.h>

namespace xpp {
namespace sse {
namespace {

Bytes chunk(const char *data) {
  return Bytes::from(data);
}

http::Error transfer_error(const char *message) {
  return http::Error(http::Error::Kind::Io, String::from_utf8(message).unwrap());
}

TEST(SseDecodeTest, SameChunkDeliversMultipleEvents) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      stream = decode(http::Body::from(chunk("data: one\n\ndata: two\n\n")));

  auto first = stream.next_result().await();
  ASSERT_TRUE(first.is_ok());
  ASSERT_TRUE(first.unwrap());
  EXPECT_EQ(first.unwrap().unwrap().data, "one");

  auto second = stream.next_result().await();
  ASSERT_TRUE(second.is_ok());
  ASSERT_TRUE(second.unwrap());
  EXPECT_EQ(second.unwrap().unwrap().data, "two");

  auto end = stream.next_result().await();
  ASSERT_TRUE(end.is_ok());
  EXPECT_FALSE(end.unwrap());
}

TEST(SseDecodeTest, CancellationTwiceResumesMidChunk) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pipe   = sync::mpsc::channel<Bytes>(2);
  auto      stream = decode(http::Body::from_channel(std::move(pipe.second)));
  ASSERT_TRUE(pipe.first.try_send(chunk("data: first\n\ndata: sec")));

  auto first = stream.next_result().await();
  ASSERT_TRUE(first.is_ok());
  ASSERT_TRUE(first.unwrap());
  EXPECT_EQ(first.unwrap().unwrap().data, "first");

  EXPECT_FALSE(xpp::timeout(0, stream.next()).await());
  EXPECT_FALSE(xpp::timeout(0, stream.next()).await());

  ASSERT_TRUE(pipe.first.try_send(chunk("ond\n\n")));
  pipe.first.close();
  auto second = stream.next_result().await();
  ASSERT_TRUE(second.is_ok());
  ASSERT_TRUE(second.unwrap());
  EXPECT_EQ(second.unwrap().unwrap().data, "second");
}

TEST(SseDecodeTest, EofDiscardsIncompleteEvent) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pipe   = sync::mpsc::channel<Bytes>(1);
  auto      stream = decode(http::Body::from_channel(std::move(pipe.second)));
  ASSERT_TRUE(pipe.first.try_send(chunk("data: complete\n\ndata: partial\n")));
  pipe.first.close();

  auto first = stream.next_result().await();
  ASSERT_TRUE(first.is_ok());
  ASSERT_TRUE(first.unwrap());
  EXPECT_EQ(first.unwrap().unwrap().data, "complete");

  auto end = stream.next_result().await();
  ASSERT_TRUE(end.is_ok());
  EXPECT_FALSE(end.unwrap());
  auto again = stream.next_result().await();
  ASSERT_TRUE(again.is_ok());
  EXPECT_FALSE(again.unwrap());
}

TEST(SseDecodeTest, TransferErrorIsDeliveredOnceThenEof) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pipe   = sync::mpsc::channel<Bytes>(1);
  auto      error  = Arc<Option<http::Error>>::make();
  auto      stream = decode(http::Body::from_channel(std::move(pipe.second), {}, error));
  ASSERT_TRUE(pipe.first.try_send(chunk("data: ok\n\n")));
  *error = xpp::some(transfer_error("reset"));
  pipe.first.close();

  auto first = stream.next_result().await();
  ASSERT_TRUE(first.is_ok());
  ASSERT_TRUE(first.unwrap());
  EXPECT_EQ(first.unwrap().unwrap().data, "ok");

  auto failure = stream.next_result().await();
  ASSERT_TRUE(failure.is_err());
  EXPECT_TRUE(failure.unwrap_err().is_io());

  auto end = stream.next_result().await();
  ASSERT_TRUE(end.is_ok());
  EXPECT_FALSE(end.unwrap());
  EXPECT_FALSE(stream.next().await());
}

TEST(SseDecodeTest, ParserErrorIsDeliveredOnceThenEof) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pipe   = sync::mpsc::channel<Bytes>(1);
  auto      stream = decode(http::Body::from_channel(std::move(pipe.second)), 4);
  ASSERT_TRUE(pipe.first.try_send(chunk("data: over-limit\n\n")));
  pipe.first.close();

  auto failure = stream.next_result().await();
  ASSERT_TRUE(failure.is_err());
  EXPECT_TRUE(failure.unwrap_err().is_protocol());

  auto end = stream.next_result().await();
  ASSERT_TRUE(end.is_ok());
  EXPECT_FALSE(end.unwrap());
}

TEST(SseDecodeTest, OneByteChunksCanBeCancelledThroughBomCrLfAndUtf8) {
  EventLoop  loop;
  WaitScope  scope(loop);
  auto       pipe   = sync::mpsc::channel<Bytes>(1);
  auto       stream = decode(http::Body::from_channel(std::move(pipe.second)));
  const char data[] = "\xef\xbb\xbfid: 9\r\ndata: 世界 🌍\r\ndata: next\r\n";
  for (size_t i = 0; i < sizeof(data) - 1; ++i) {
    ASSERT_TRUE(pipe.first.try_send(Bytes::from(data + i, 1)));
    EXPECT_FALSE(timeout(0, stream.next()).await());
  }
  ASSERT_TRUE(pipe.first.try_send(chunk("\r\ndata: end\n\n")));
  pipe.first.close();
  auto first = stream.next_result().await().unwrap().unwrap();
  EXPECT_EQ(first.data, "世界 🌍\nnext");
  EXPECT_EQ(first.id.unwrap(), "9");
  EXPECT_EQ(stream.next_result().await().unwrap().unwrap().data, "end");
  EXPECT_FALSE(stream.next().await());
}

TEST(SseDecodeTest, LongCommentYieldsAndResumesAfterCancelledPull) {
  EventLoop loop;
  WaitScope scope(loop);
  // Over two turns of 64 four-KiB slices in a single HTTP chunk.
  Vec<uint8_t> body;
  body.resize(600 * 1024, 'x');
  body[0]           = ':';
  const char tail[] = "\n\ndata: end\n\n";
  for (size_t i = 0; i < sizeof(tail) - 1; ++i)
    body.push(tail[i]);
  auto stream = decode(http::Body::from(Bytes::from(std::move(body))), 3);
  EXPECT_FALSE(timeout(0, stream.next()).await());

  bool finished = false;
  auto read     = spawn_local([&] {
                return stream.next_result().then([&](http::Result<Option<Event>> item) {
                  finished = true;
                  return item;
                });
              }).join();
  auto sibling  = spawn_local([&] { return finished; }).join();
  auto last     = read.await();
  EXPECT_FALSE(sibling.await());
  ASSERT_TRUE(last && last.unwrap());
  EXPECT_EQ(last.unwrap().unwrap().data, "end");
  EXPECT_FALSE(stream.next().await());
}

} // namespace
} // namespace sse
} // namespace xpp
