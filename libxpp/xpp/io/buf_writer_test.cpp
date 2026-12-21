/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * buf_writer_test.cpp — Tests for xpp::io::BufWriter.
 */

#include <cerrno>
#include <cstring>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/io/buf_writer.h>
#include <xpp/io/repeat.h>
#include <xpp/io/take.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/promise.h>
#include <xpp/promise_combinators.h>
#include <xpp/vec.h>

namespace xpp {
namespace {

template <class Write> void with_tcp_writer(Write write) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = net::TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(listener.is_ok()) << listener.unwrap_err().message();
  auto addr = listener->local_addr();
  ASSERT_TRUE(addr.is_some());
  auto [server, client] = all(listener->accept(), net::TcpStream::connect(addr.unwrap())).await();
  ASSERT_TRUE(server.is_ok()) << server.unwrap_err().message();
  ASSERT_TRUE(client.is_ok()) << client.unwrap_err().message();

  io::BufWriter<net::TcpStream> writer(std::move(*client));
  write(writer, server->first).await();
}

TEST(BufWriterTest, Buffered) {
  with_tcp_writer([](auto &writer, net::TcpStream &server) -> Promise<void> {
    auto first = co_await writer.write("he", 2);
    EXPECT_TRUE(first && *first == 2);
    auto second = co_await writer.write("llo", 3);
    EXPECT_TRUE(second && *second == 3);
    auto flushed = co_await writer.flush();
    EXPECT_TRUE(flushed.is_ok());
    writer.inner().close();

    char bytes[5] = {};
    auto read     = co_await server.read(bytes, sizeof(bytes));
    EXPECT_TRUE(read && *read == 5);
    EXPECT_EQ(std::memcmp(bytes, "hello", 5), 0);
  });
}

TEST(BufWriterTest, LargeBypass) {
  with_tcp_writer([](auto &writer, net::TcpStream &server) -> Promise<void> {
    Vec<uint8_t> payload;
    payload.resize(10000, 'y');
    payload[8192] = 'z';
    auto written  = co_await io::write_all(writer, payload.data(), payload.len());
    EXPECT_TRUE(written.is_ok());
    auto flushed = co_await writer.flush();
    EXPECT_TRUE(flushed.is_ok());
    writer.inner().close();

    auto data = co_await io::read_all(server);
    EXPECT_TRUE(data.is_ok());
    if (data) EXPECT_EQ(data->as_span(), payload.as_span());
  });
}

TEST(BufWriterTest, AutoFlush) {
  with_tcp_writer([](auto &writer, net::TcpStream &server) -> Promise<void> {
    Vec<uint8_t> payload;
    payload.resize(8000, 'A');
    payload.resize(9000, 'B');
    auto first = co_await writer.write(payload.data(), 8000);
    EXPECT_TRUE(first && *first == 8000);
    auto second = co_await writer.write(payload.data() + 8000, 1000);
    EXPECT_TRUE(second && *second == 1000);
    auto flushed = co_await writer.flush();
    EXPECT_TRUE(flushed.is_ok());
    writer.inner().close();

    auto data = co_await io::read_all(server);
    EXPECT_TRUE(data.is_ok());
    if (data) EXPECT_EQ(data->as_span(), payload.as_span());
  });
}

struct ShortWriter {
  Promise<io::Result<size_t>> write(const void *data, size_t len) {
    if (++calls == fail_on) return resolve(io::Result<size_t>(err, io::Error::from_errno(ENOSPC)));
    const size_t count = len < 2 ? len : 2;
    auto        *src   = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < count; ++i)
      bytes.push(src[i]);
    return resolve(io::Result<size_t>(ok, count));
  }

  Vec<uint8_t> bytes;
  int          calls   = 0;
  int          fail_on = 2;
};

TEST(BufWriterTest, FlushRetriesOnlyTheUnwrittenBytesAfterNativeError) {
  io::BufWriter<ShortWriter> writer(ShortWriter{});
  auto                       written = writer.write("abcdef", 6).await();
  ASSERT_TRUE(written && *written == 6);
  auto empty = writer.write(nullptr, 0).await();
  ASSERT_TRUE(empty.is_ok());
  EXPECT_EQ(*empty, 0u);
  auto invalid = writer.write(nullptr, 1).await();
  ASSERT_TRUE(invalid.is_err());
  EXPECT_EQ(invalid.unwrap_err().kind(), io::ErrorKind::InvalidInput);
  EXPECT_EQ(writer.inner().calls, 0);

  auto failed = writer.flush().await();
  ASSERT_TRUE(failed.is_err());
  EXPECT_EQ(failed.unwrap_err(), io::Error::from_errno(ENOSPC));
  const auto &bytes = writer.inner().bytes;
  ASSERT_EQ(bytes.len(), 2u);
  EXPECT_EQ(std::memcmp(bytes.data(), "ab", 2), 0);

  ASSERT_TRUE(writer.flush().await().is_ok());
  ASSERT_TRUE(writer.flush().await().is_ok());
  EXPECT_EQ(writer.inner().calls, 4);
  ASSERT_EQ(bytes.len(), 6u);
  EXPECT_EQ(std::memcmp(bytes.data(), "abcdef", 6), 0);
}

TEST(BufWriterTest, FailedAutoFlushRetainsOffsetAndRejectsNewBytes) {
  io::BufWriter<ShortWriter> writer(ShortWriter{});
  auto                       buffered = writer.write("abcd", 4).await();
  ASSERT_TRUE(buffered && *buffered == 4);
  char payload[8190] = {};
  auto failed        = writer.write(payload, sizeof(payload)).await();
  ASSERT_TRUE(failed.is_err());
  EXPECT_EQ(failed.unwrap_err(), io::Error::from_errno(ENOSPC));
  ASSERT_TRUE(writer.flush().await().is_ok());
  const auto &bytes = writer.inner().bytes;
  ASSERT_EQ(bytes.len(), 4u);
  EXPECT_EQ(std::memcmp(bytes.data(), "abcd", 4), 0);
}

TEST(BufWriterTest, BypassPropagatesNativeFailureAndAllowsShortWrites) {
  io::BufWriter<ShortWriter> writer(ShortWriter{});
  writer.inner().fail_on = 1;
  char payload[8192]     = "abc";
  auto failed            = writer.write(payload, sizeof(payload)).await();
  ASSERT_TRUE(failed.is_err());
  EXPECT_EQ(failed.unwrap_err(), io::Error::from_errno(ENOSPC));
  auto retried = writer.write(payload, sizeof(payload)).await();
  ASSERT_TRUE(retried.is_ok());
  EXPECT_EQ(*retried, 2u);
  ASSERT_TRUE(writer.flush().await().is_ok());
  ASSERT_EQ(writer.inner().bytes.len(), 2u);
  EXPECT_EQ(std::memcmp(writer.inner().bytes.data(), "ab", 2), 0);
}

TEST(BufWriterTest, MovedFromWriteAndFlushReportBadDescriptor) {
  io::BufWriter<ShortWriter> writer(ShortWriter{});
  auto                       pending = writer.write("ab", 2).await();
  ASSERT_TRUE(pending && *pending == 2);
  auto moved = std::move(writer);
  auto write = writer.write("x", 1).await();
  ASSERT_TRUE(write.is_err());
  EXPECT_EQ(write.unwrap_err(), io::Error::from_errno(EBADF));
  auto flush = writer.flush().await();
  ASSERT_TRUE(flush.is_err());
  EXPECT_EQ(flush.unwrap_err(), io::Error::from_errno(EBADF));
  ASSERT_TRUE(moved.flush().await().is_ok());
  ASSERT_EQ(moved.inner().bytes.len(), 2u);
  EXPECT_EQ(std::memcmp(moved.inner().bytes.data(), "ab", 2), 0);
}

TEST(BufWriterTest, WriteAllAndCopyPreserveNativeWriteErrorAfterShortWrite) {
  ShortWriter output;
  auto        written = io::write_all(output, "abcd", 4).await();
  ASSERT_TRUE(written.is_err());
  EXPECT_EQ(written.unwrap_err(), io::Error::from_errno(ENOSPC));
  ASSERT_EQ(output.bytes.len(), 2u);
  EXPECT_EQ(std::memcmp(output.bytes.data(), "ab", 2), 0);

  io::Take<io::Repeat> input(io::repeat('x'), 4);
  ShortWriter          destination;
  auto                 copied = io::copy(input, destination).await();
  ASSERT_TRUE(copied.is_err());
  EXPECT_EQ(copied.unwrap_err(), io::Error::from_errno(ENOSPC));
  ASSERT_EQ(destination.bytes.len(), 2u);
  EXPECT_EQ(std::memcmp(destination.bytes.data(), "xx", 2), 0);
}

} // namespace
} // namespace xpp
