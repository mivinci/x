/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * simplex_test.cpp — Tests for xpp::io::simplex.
 */
#include <cstring>

#include <gtest/gtest.h>
#include <xpp/io/simplex.h>
#include <xpp/io/utils.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>

xpp::Promise<void> do_write_then_read() {
  auto [reader, writer] = xpp::io::simplex(256);

  auto wrote = co_await writer.write("hello", 5);
  EXPECT_TRUE(wrote.is_ok());
  writer.close();

  char buf[16] = {};
  auto read    = co_await reader.read(buf, sizeof(buf));
  EXPECT_TRUE(read.is_ok());
  if (!read.is_ok()) co_return;
  EXPECT_EQ(*read, 5u);
  EXPECT_EQ(std::memcmp(buf, "hello", 5), 0);

  auto eof = co_await reader.read(buf, sizeof(buf));
  EXPECT_TRUE(eof.is_ok());
  if (!eof.is_ok()) co_return;
  EXPECT_EQ(*eof, 0u);
  co_return;
}

TEST(SimplexTest, WriteThenRead) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_write_then_read().await();
}

xpp::Promise<void> do_buffer_full() {
  auto [reader, writer] = xpp::io::simplex(64);

  char chunk[64];
  std::memset(chunk, 'A', sizeof(chunk));
  auto filled = co_await writer.write(chunk, sizeof(chunk));
  EXPECT_TRUE(filled.is_ok());
  if (!filled) co_return;
  EXPECT_EQ(*filled, sizeof(chunk));

  auto wp = writer.write("B", 1);
  char c  = 0;
  auto rp = reader.read(&c, 1);

  auto [w, r] = co_await xpp::all(std::move(wp), std::move(rp));
  EXPECT_TRUE(w.is_ok());
  EXPECT_TRUE(r.is_ok());
  if (!w.is_ok() || !r.is_ok()) co_return;
  EXPECT_EQ(*w, 1u);
  EXPECT_EQ(*r, 1u);
  EXPECT_EQ(c, 'A');
  co_return;
}

TEST(SimplexTest, BufferFull) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_buffer_full().await();
}

xpp::Promise<void> do_read_all_roundtrip() {
  auto [reader, writer] = xpp::io::simplex(4096);

  auto wrote = co_await writer.write("hello world", 11);
  EXPECT_TRUE(wrote.is_ok());
  writer.close();

  auto result = co_await xpp::io::read_all(reader);
  EXPECT_TRUE(result.is_ok());
  if (!result.is_ok()) co_return;
  auto &data = result.unwrap();
  EXPECT_EQ(data.len(), 11u);
  if (data.len() != 11) co_return;
  EXPECT_EQ(std::memcmp(data.data(), "hello world", 11), 0);
  co_return;
}

TEST(SimplexTest, ReadAllRoundtrip) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_read_all_roundtrip().await();
}

TEST(SimplexTest, RejectsInvalidBuffersAndWritesAfterClose) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto [reader, writer] = xpp::io::simplex(32);

  auto invalid_read = reader.read(nullptr, 1).await();
  ASSERT_TRUE(invalid_read.is_err());
  EXPECT_EQ(invalid_read.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);

  auto invalid_write = writer.write(nullptr, 1).await();
  ASSERT_TRUE(invalid_write.is_err());
  EXPECT_EQ(invalid_write.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);

  ASSERT_TRUE(reader.read(nullptr, 0).await().is_ok());
  ASSERT_TRUE(writer.write(nullptr, 0).await().is_ok());
  ASSERT_TRUE(writer.flush().await().is_ok());

  writer.close();
  auto closed = writer.write("x", 1).await();
  ASSERT_TRUE(closed.is_err());
  EXPECT_EQ(closed.unwrap_err().kind(), xpp::io::ErrorKind::BrokenPipe);
}
