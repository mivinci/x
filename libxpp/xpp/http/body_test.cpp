/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * body_test.cpp — Tests for xpp::http::Body.
 *
 * Uses C++20 coroutines (co_await / co_return) and requires an EventLoop +
 * WaitScope. Each test wraps its async work in a Promise<void> helper that
 * the TEST body invokes with .await().
 */

#include <cstdint>
#include <cstring>

#include <gtest/gtest.h>
#include <xpp/http/body.h>
#include <xpp/io/sink.h>
#include <xpp/io/utils.h>
#include <xpp/promise.h>
#include <xpp/sync/mpsc.h>

namespace xpp {
namespace http {
namespace {

/* ───────────────────────────────────────────────────────────────────
 *  Empty kind
 * ─────────────────────────────────────────────────────────────────── */

Promise<void> do_empty_returns_eof_immediately() {
  Body    b = Body::empty();
  char    buf[16];
  size_t  n = (co_await b.read(buf, sizeof(buf))).unwrap();
  EXPECT_EQ(n, 0);
  // Subsequent reads also return 0.
  n = (co_await b.read(buf, sizeof(buf))).unwrap();
  EXPECT_EQ(n, 0);
  co_return;
}

TEST(BodyEmptyTest, ReturnsEofImmediately) {
  EventLoop loop;
  WaitScope scope(loop);
  do_empty_returns_eof_immediately().await();
}

TEST(BodyEmptyTest, IsEmptyAndNotChannel) {
  Body b = Body::empty();
  EXPECT_TRUE(b.is_empty());
  EXPECT_FALSE(b.is_channel());
  EXPECT_EQ(b.remaining_size().unwrap_or(SIZE_MAX), 0u);
}

/* ───────────────────────────────────────────────────────────────────
 *  Once kind
 * ─────────────────────────────────────────────────────────────────── */

Promise<void> do_once_reads_all_in_one_shot() {
  Body    b = Body::from(Bytes::from("hello world"));
  char    buf[64];
  size_t  n = (co_await b.read(buf, sizeof(buf))).unwrap();
  EXPECT_EQ(n, 11);
  buf[n] = '\0';
  EXPECT_STREQ(buf, "hello world");
  // Now drained.
  n = (co_await b.read(buf, sizeof(buf))).unwrap();
  EXPECT_EQ(n, 0);
  co_return;
}

TEST(BodyOnceTest, ReadsAllInOneShot) {
  EventLoop loop;
  WaitScope scope(loop);
  do_once_reads_all_in_one_shot().await();
}

Promise<void> do_once_slices_when_buffer_smaller() {
  Body b = Body::from(Bytes::from("0123456789abcdef")); // 16 bytes
  char buf[4];

  EXPECT_EQ(b.remaining_size().unwrap_or(SIZE_MAX), 16u);
  size_t n = (co_await b.read(buf, 4)).unwrap();
  EXPECT_EQ(n, 4);
  EXPECT_EQ(b.remaining_size().unwrap_or(SIZE_MAX), 12u);
  if (n == 4) {
    EXPECT_EQ(std::memcmp(buf, "0123", 4), 0);
  }

  n = (co_await b.read(buf, 4)).unwrap();
  EXPECT_EQ(n, 4);
  if (n == 4) {
    EXPECT_EQ(std::memcmp(buf, "4567", 4), 0);
  }

  n = (co_await b.read(buf, 4)).unwrap();
  EXPECT_EQ(n, 4);
  if (n == 4) {
    EXPECT_EQ(std::memcmp(buf, "89ab", 4), 0);
  }

  n = (co_await b.read(buf, 4)).unwrap();
  EXPECT_EQ(n, 4);
  if (n == 4) {
    EXPECT_EQ(std::memcmp(buf, "cdef", 4), 0);
  }

  n = (co_await b.read(buf, 4)).unwrap();
  EXPECT_EQ(n, 0); // EOF
  co_return;
}

TEST(BodyOnceTest, SlicesWhenBufferSmaller) {
  EventLoop loop;
  WaitScope scope(loop);
  do_once_slices_when_buffer_smaller().await();
}

Promise<void> do_once_from_string() {
  auto s  = String::from_utf8("hello").unwrap();
  Body b  = Body::from(std::move(s));
  auto rb = co_await b.bytes();
  EXPECT_TRUE(rb.is_ok());
  if (rb.is_err()) co_return;
  Bytes out = rb.unwrap();
  EXPECT_EQ(out.size(), 5u);
  auto r = out.to_string();
  EXPECT_TRUE(r.is_ok());
  if (r.is_ok()) {
    EXPECT_EQ(r.unwrap(), String::from_utf8("hello").unwrap());
  }
  co_return;
}

TEST(BodyOnceTest, FromString) {
  EventLoop loop;
  WaitScope scope(loop);
  do_once_from_string().await();
}

/* ───────────────────────────────────────────────────────────────────
 *  Channel kind
 * ─────────────────────────────────────────────────────────────────── */

Promise<void> do_channel_single_chunk() {
  auto [tx, rx] = sync::mpsc::channel<Bytes>(4);
  Body b        = Body::from_channel(std::move(rx));

  EXPECT_FALSE(b.remaining_size());
  co_await tx.send(Bytes::from("payload"));
  tx.close();
  EXPECT_FALSE(b.remaining_size());

  char    buf[64];
  size_t  n = (co_await b.read(buf, sizeof(buf))).unwrap();
  EXPECT_EQ(n, 7);
  buf[n] = '\0';
  EXPECT_STREQ(buf, "payload");

  n = (co_await b.read(buf, sizeof(buf))).unwrap();
  EXPECT_EQ(n, 0); // EOF after channel closed
  EXPECT_EQ(b.remaining_size().unwrap_or(SIZE_MAX), 0u);
  co_return;
}

TEST(BodyChannelTest, SingleChunk) {
  EventLoop loop;
  WaitScope scope(loop);
  do_channel_single_chunk().await();
}

Promise<void> do_channel_multiple_chunks() {
  auto [tx, rx] = sync::mpsc::channel<Bytes>(4);
  Body b        = Body::from_channel(std::move(rx));

  co_await tx.send(Bytes::from("AAA"));
  co_await tx.send(Bytes::from("BBB"));
  co_await tx.send(Bytes::from("CC"));
  tx.close();

  char    buf[64];
  size_t  n = (co_await b.read(buf, sizeof(buf))).unwrap();
  EXPECT_EQ(n, 3);
  if (n == 3) {
    EXPECT_EQ(std::memcmp(buf, "AAA", 3), 0);
  }

  n = (co_await b.read(buf, sizeof(buf))).unwrap();
  EXPECT_EQ(n, 3);
  if (n == 3) {
    EXPECT_EQ(std::memcmp(buf, "BBB", 3), 0);
  }

  n = (co_await b.read(buf, sizeof(buf))).unwrap();
  EXPECT_EQ(n, 2);
  if (n == 2) {
    EXPECT_EQ(std::memcmp(buf, "CC", 2), 0);
  }

  n = (co_await b.read(buf, sizeof(buf))).unwrap();
  EXPECT_EQ(n, 0); // EOF
  co_return;
}

TEST(BodyChannelTest, MultipleChunks) {
  EventLoop loop;
  WaitScope scope(loop);
  do_channel_multiple_chunks().await();
}

Promise<void> do_channel_slices_oversized_chunk() {
  // Push a 16-byte chunk, but read with a 4-byte buffer.
  auto [tx, rx] = sync::mpsc::channel<Bytes>(4);
  Body b        = Body::from_channel(std::move(rx));

  co_await tx.send(Bytes::from("0123456789abcdef")); // 16 bytes
  tx.close();

  char buf[4];
  // The first read pulls the 16-byte chunk, returns 4, keeps 12 as m_pending.
  size_t n = (co_await b.read(buf, 4)).unwrap();
  EXPECT_EQ(n, 4);
  if (n == 4) {
    EXPECT_EQ(std::memcmp(buf, "0123", 4), 0);
  }

  // Next 3 reads drain the pending slice.
  n = (co_await b.read(buf, 4)).unwrap();
  EXPECT_EQ(n, 4);
  if (n == 4) {
    EXPECT_EQ(std::memcmp(buf, "4567", 4), 0);
  }

  n = (co_await b.read(buf, 4)).unwrap();
  EXPECT_EQ(n, 4);
  if (n == 4) {
    EXPECT_EQ(std::memcmp(buf, "89ab", 4), 0);
  }

  n = (co_await b.read(buf, 4)).unwrap();
  EXPECT_EQ(n, 4);
  if (n == 4) {
    EXPECT_EQ(std::memcmp(buf, "cdef", 4), 0);
  }

  // Now pending is drained. Next read pulls from the channel, which is closed → 0.
  n = (co_await b.read(buf, 4)).unwrap();
  EXPECT_EQ(n, 0);
  co_return;
}

TEST(BodyChannelTest, SlicesOversizedChunk) {
  EventLoop loop;
  WaitScope scope(loop);
  do_channel_slices_oversized_chunk().await();
}

Promise<void> do_channel_close_before_any_recv() {
  // Close the channel immediately; reads should return 0 (EOF) without blocking.
  auto [tx, rx] = sync::mpsc::channel<Bytes>(4);
  Body b        = Body::from_channel(std::move(rx));
  tx.close();

  char    buf[16];
  size_t  n = (co_await b.read(buf, sizeof(buf))).unwrap();
  EXPECT_EQ(n, 0);
  co_return;
}

TEST(BodyChannelTest, CloseBeforeAnyRecv) {
  EventLoop loop;
  WaitScope scope(loop);
  do_channel_close_before_any_recv().await();
}

/* ───────────────────────────────────────────────────────────────────
 *  bytes() aggregator
 * ─────────────────────────────────────────────────────────────────── */

Promise<void> do_bytes_aggregates_once() {
  Body                b  = Body::from(Bytes::from("hello world"));
  http::Result<Bytes> rb = co_await b.bytes();
  EXPECT_TRUE(rb.is_ok());
  if (rb.is_err()) co_return;
  Bytes out = rb.unwrap();
  EXPECT_EQ(out.size(), 11u);
  auto r = out.to_string();
  EXPECT_TRUE(r.is_ok());
  if (r.is_ok()) {
    EXPECT_EQ(r.unwrap(), String::from_utf8("hello world").unwrap());
  }
  co_return;
}

TEST(BodyBytesTest, AggregatesOnce) {
  EventLoop loop;
  WaitScope scope(loop);
  do_bytes_aggregates_once().await();
}

Promise<void> do_bytes_aggregates_channel() {
  auto [tx, rx] = sync::mpsc::channel<Bytes>(4);
  Body b        = Body::from_channel(std::move(rx));

  co_await tx.send(Bytes::from("AAA"));  // 3 bytes
  co_await tx.send(Bytes::from("BBBB")); // 4 bytes
  co_await tx.send(Bytes::from("CC"));   // 2 bytes → total 9 bytes
  tx.close();

  http::Result<Bytes> rb = co_await b.bytes();
  EXPECT_TRUE(rb.is_ok());
  if (rb.is_err()) co_return;
  Bytes out = rb.unwrap();
  EXPECT_EQ(out.size(), 9u);
  auto r = out.to_string();
  EXPECT_TRUE(r.is_ok());
  if (r.is_ok()) {
    EXPECT_EQ(r.unwrap(), String::from_utf8("AAABBBBCC").unwrap());
  }
  co_return;
}

TEST(BodyBytesTest, AggregatesChannel) {
  EventLoop loop;
  WaitScope scope(loop);
  do_bytes_aggregates_channel().await();
}

/* ───────────────────────────────────────────────────────────────────
 *  text() aggregator
 * ─────────────────────────────────────────────────────────────────── */

Promise<void> do_text_decodes_utf8() {
  // "héllo" — 6 bytes UTF-8 (h + 0xC3 0xA9 + llo), 5 code points
  uint8_t data[] = {'h', 0xC3, 0xA9, 'l', 'l', 'o'};
  Body    b      = Body::from(Bytes::from(data, 6));
  auto    r      = co_await b.text();
  EXPECT_TRUE(r.is_ok());
  if (r.is_ok()) {
    // String::len() returns byte length; char_len() returns code points.
    EXPECT_EQ(r.unwrap().len(), 6u);      // bytes
    EXPECT_EQ(r.unwrap().char_len(), 5u); // code points
  }
  co_return;
}

TEST(BodyTextTest, DecodesUtf8) {
  EventLoop loop;
  WaitScope scope(loop);
  do_text_decodes_utf8().await();
}

Promise<void> do_text_returns_err_on_invalid_utf8() {
  // 0xFF is not valid UTF-8.
  uint8_t data[] = {0xFF, 0xFE};
  Body    b      = Body::from(Bytes::from(data, 2));
  auto    r      = co_await b.text();
  EXPECT_TRUE(r.is_err());
  co_return;
}

TEST(BodyTextTest, ReturnsErrOnInvalidUtf8) {
  EventLoop loop;
  WaitScope scope(loop);
  do_text_returns_err_on_invalid_utf8().await();
}

Promise<void> do_text_empty_body() {
  Body b = Body::empty();
  auto r = co_await b.text();
  EXPECT_TRUE(r.is_ok());
  if (r.is_ok()) {
    EXPECT_EQ(r.unwrap().len(), 0u);
  }
  co_return;
}

TEST(BodyTextTest, EmptyBody) {
  EventLoop loop;
  WaitScope scope(loop);
  do_text_empty_body().await();
}

/* ───────────────────────────────────────────────────────────────────
 *  Composes with io::copy (smoke test)
 * ─────────────────────────────────────────────────────────────────── */

TEST(BodyReadTest, InvalidBufferLeavesPayloadUntouched) {
  Body body = Body::from("abc");
  EXPECT_EQ(body.read(nullptr, 1).await().unwrap_err().kind(), io::ErrorKind::InvalidInput);
  EXPECT_EQ(body.read(nullptr, 0).await().unwrap(), 0u);
  EXPECT_EQ(body.text().await().unwrap(), "abc");
}

TEST(BodyChannelTest, TransferFailureAfterDataIsNotEof) {
  EventLoop loop;
  WaitScope scope(loop);
  for (bool aggregate : {true, false}) {
    auto channel = sync::mpsc::channel<Bytes>(2);
    auto error   = Arc<Option<Error>>::make();
    Body body    = Body::from_channel(std::move(channel.second), {}, error);
    channel.first.try_send(Bytes::from("abc")).unwrap();
    *error = some(Error(Error::Kind::Protocol, String::from_utf8("truncated").unwrap()));
    channel.first.close();
    if (aggregate) {
      auto bytes = body.bytes().await();
      ASSERT_TRUE(bytes.is_err());
      EXPECT_TRUE(bytes.unwrap_err().is_protocol());
      EXPECT_EQ(bytes.unwrap_err().message(), "truncated");
    } else {
      char c;
      ASSERT_EQ(body.read(&c, 1).await().unwrap(), 1u);
      EXPECT_EQ(c, 'a');
      auto sink = io::sink();
      EXPECT_EQ(io::copy(body, sink).await().unwrap_err().kind(), io::ErrorKind::Other);
      EXPECT_TRUE(body.bytes().await().unwrap_err().is_protocol());
    }
  }
}

TEST(BodyChannelTest, CollectAfterPartialReadPreservesSlicesAndDrainNotifications) {
  auto   channel = sync::mpsc::channel<Bytes>(128);
  size_t drained = 0;
  auto   body    = Body::from_channel(std::move(channel.second), [&] { ++drained; });
  channel.first.try_send(Bytes::from("prefix")).unwrap();
  char first[3];
  ASSERT_EQ(body.read(first, sizeof(first)).await().unwrap(), sizeof(first));
  EXPECT_EQ(std::memcmp(first, "pre", sizeof(first)), 0);
  for (uint8_t i = 0; i < 96; ++i) {
    if (i % 4 == 0) channel.first.try_send(Bytes{}).unwrap();
    channel.first.try_send(Bytes::from(&i, 1)).unwrap();
  }
  channel.first.close();

  auto pending = body.bytes();
  EXPECT_TRUE(body.is_empty());
  auto result = pending.await().unwrap();
  ASSERT_EQ(result.size(), 99u);
  EXPECT_EQ(std::memcmp(result.data(), "fix", 3), 0);
  for (uint8_t i = 0; i < 96; ++i)
    EXPECT_EQ(result.data()[3 + i], i);
  EXPECT_EQ(drained, 121u);
}

TEST(BodyChannelTest, CountedCopyPreservesTimeoutAfterPartialResponse) {
  auto channel = sync::mpsc::channel<Bytes>(1);
  auto error   = Arc<Option<Error>>::make();
  auto body    = Body::from_channel(std::move(channel.second), {}, error);
  channel.first.try_send(Bytes::from("abc")).unwrap();
  *error = some(Error(Error::Kind::Timeout, String::from_utf8("timed out").unwrap()));
  channel.first.close();
  auto     sink     = io::sink();
  uint64_t progress = 0;
  auto copied = io::copy_counted(body, sink, UINT64_MAX, [&](uint64_t n) { progress = n; }).await();
  ASSERT_TRUE(copied.is_err());
  EXPECT_EQ(copied.unwrap_err().kind(), io::ErrorKind::TimedOut);
  EXPECT_EQ(progress, 3u);
  EXPECT_TRUE(body.bytes().await().unwrap_err().is_timeout());
}

} // namespace
} // namespace http
} // namespace xpp
