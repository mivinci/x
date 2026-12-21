/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * duplex_test.cpp — Tests for xpp::io::duplex.
 */
#include <cstring>

#include <gtest/gtest.h>
#include <xpp/io/duplex.h>
#include <xpp/io/utils.h>
#include <xpp/promise.h>
#include <xpp/promise_combinators.h>

/* ── Write a→b, read b ─────────────────────────────────────────────── */

xpp::Promise<void> do_write_then_read() {
  auto [a, b] = xpp::io::duplex(256);

  auto wrote = co_await a.write("hello", 5);
  EXPECT_TRUE(wrote.is_ok());
  a.close(); // signal EOF on b

  char buf[16] = {};
  auto read    = co_await b.read(buf, sizeof(buf));
  EXPECT_TRUE(read.is_ok());
  if (!read.is_ok()) co_return;
  EXPECT_EQ(*read, 5u);
  EXPECT_EQ(std::memcmp(buf, "hello", 5), 0);

  auto eof = co_await b.read(buf, sizeof(buf));
  EXPECT_TRUE(eof.is_ok());
  if (!eof.is_ok()) co_return;
  EXPECT_EQ(*eof, 0u);
  co_return;
}

TEST(DuplexTest, WriteThenRead) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_write_then_read().await();
}

/* ── Bidirectional ─────────────────────────────────────────────────── */

xpp::Promise<void> do_bidirectional() {
  auto [a, b] = xpp::io::duplex(256);

  // a→b
  auto w1      = a.write("ping", 4);
  char buf1[8] = {};
  auto r1      = b.read(buf1, sizeof(buf1));

  // b→a
  auto w2      = b.write("pong", 4);
  char buf2[8] = {};
  auto r2      = a.read(buf2, sizeof(buf2));

  auto [v1, v2, v3, v4] =
    co_await xpp::all(std::move(w1), std::move(r1), std::move(w2), std::move(r2));
  EXPECT_TRUE(v1.is_ok());
  EXPECT_TRUE(v2.is_ok());
  EXPECT_TRUE(v3.is_ok());
  EXPECT_TRUE(v4.is_ok());
  if (!v1.is_ok() || !v2.is_ok() || !v3.is_ok() || !v4.is_ok()) co_return;
  EXPECT_EQ(*v1, 4u);
  EXPECT_EQ(*v2, 4u);
  EXPECT_EQ(std::memcmp(buf1, "ping", 4), 0);

  EXPECT_EQ(*v3, 4u);
  EXPECT_EQ(*v4, 4u);
  EXPECT_EQ(std::memcmp(buf2, "pong", 4), 0);
  co_return;
}

TEST(DuplexTest, Bidirectional) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_bidirectional().await();
}

/* ── Buffer full → writer blocks, reader unblocks ──────────────────── */

xpp::Promise<void> do_buffer_full() {
  auto [a, b] = xpp::io::duplex(64);

  // Fill b's read buffer completely by writing from a
  char chunk[64];
  std::memset(chunk, 'A', sizeof(chunk));
  auto filled = co_await a.write(chunk, sizeof(chunk));
  EXPECT_TRUE(filled.is_ok());
  if (!filled) co_return;
  EXPECT_EQ(*filled, sizeof(chunk));

  // Now write 1 more byte — should block until b reads
  auto wp = a.write("B", 1);

  // b reads 1 byte → unblocks a's write
  char c  = 0;
  auto rp = b.read(&c, 1);

  auto [w, r] = co_await xpp::all(std::move(wp), std::move(rp));
  EXPECT_TRUE(w.is_ok());
  EXPECT_TRUE(r.is_ok());
  if (!w.is_ok() || !r.is_ok()) co_return;
  EXPECT_EQ(*w, 1u);
  EXPECT_EQ(*r, 1u);
  EXPECT_EQ(c, 'A');
  co_return;
}

TEST(DuplexTest, BufferFull) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_buffer_full().await();
}

/* ── read_all round-trip ───────────────────────────────────────────── */

xpp::Promise<void> do_read_all_roundtrip() {
  auto [a, b] = xpp::io::duplex(4096);

  auto wrote = co_await a.write("hello world", 11);
  EXPECT_TRUE(wrote.is_ok());
  a.close();

  auto result = co_await xpp::io::read_all(b);
  EXPECT_TRUE(result.is_ok());
  if (!result.is_ok()) co_return;
  auto &data = result.unwrap();
  EXPECT_EQ(data.len(), 11u);
  if (data.len() != 11) co_return;
  EXPECT_EQ(std::memcmp(data.data(), "hello world", 11), 0);
  co_return;
}

TEST(DuplexTest, ReadAllRoundtrip) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_read_all_roundtrip().await();
}

TEST(DuplexTest, RejectsInvalidBuffersAndReportsBrokenPipe) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto [a, b] = xpp::io::duplex(32);

  auto invalid_read = a.read(nullptr, 1).await();
  ASSERT_TRUE(invalid_read.is_err());
  EXPECT_EQ(invalid_read.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);

  auto invalid_write = a.write(nullptr, 1).await();
  ASSERT_TRUE(invalid_write.is_err());
  EXPECT_EQ(invalid_write.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);

  ASSERT_TRUE(a.flush().await().is_ok());
  ASSERT_TRUE(b.read(nullptr, 0).await().is_ok());

  a.close();
  auto closed = a.write("x", 1).await();
  ASSERT_TRUE(closed.is_err());
  EXPECT_EQ(closed.unwrap_err().kind(), xpp::io::ErrorKind::BrokenPipe);
}
