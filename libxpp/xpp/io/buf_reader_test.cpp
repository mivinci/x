/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * buf_reader_test.cpp — Tests for xpp::io::BufReader.
 */

#include <cerrno>
#include <cstring>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/io/buf_reader.h>
#include <xpp/io/simplex.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/promise.h>
#include <xpp/promise_combinators.h>
#include <xpp/vec.h>

namespace xpp {
namespace {

template <class Read> void with_tcp_reader(const void *data, size_t len, Read read) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = net::TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(listener.is_ok()) << listener.unwrap_err().message();
  auto addr = listener->local_addr();
  ASSERT_TRUE(addr.is_some());
  auto [server, client] = all(listener->accept(), net::TcpStream::connect(addr.unwrap())).await();
  ASSERT_TRUE(server.is_ok()) << server.unwrap_err().message();
  ASSERT_TRUE(client.is_ok()) << client.unwrap_err().message();

  ASSERT_TRUE(io::write_all(server->first, data, len).await().is_ok());
  server->first.close();
  io::BufReader<net::TcpStream> reader(std::move(*client));
  read(reader).await();
}

TEST(BufReaderTest, SmallReads) {
  with_tcp_reader("hello", 5, [](auto &reader) -> Promise<void> {
    char bytes[5] = {};
    auto first    = co_await reader.read(bytes, 2);
    EXPECT_TRUE(first && *first == 2);
    EXPECT_EQ(std::memcmp(bytes, "he", 2), 0);

    auto second = co_await reader.read(bytes + 2, 3);
    EXPECT_TRUE(second && *second == 3);
    EXPECT_EQ(std::memcmp(bytes, "hello", 5), 0);

    auto eof = co_await reader.read(bytes, 1);
    EXPECT_TRUE(eof && *eof == 0);
  });
}

TEST(BufReaderTest, LargeBypass) {
  Vec<uint8_t> payload;
  payload.resize(10000, 'x');
  payload[8192] = 'y';
  with_tcp_reader(payload.data(), payload.len(), [&](auto &reader) -> Promise<void> {
    auto data = co_await io::read_all(reader);
    EXPECT_TRUE(data.is_ok());
    if (data) EXPECT_EQ(data->as_span(), payload.as_span());
  });
}

TEST(BufReaderTest, WithReadAll) {
  with_tcp_reader("hello world", 11, [](auto &reader) -> Promise<void> {
    auto data = co_await io::read_all(reader);
    EXPECT_TRUE(data && data->len() == 11 && std::memcmp(data->data(), "hello world", 11) == 0);
  });
}

TEST(BufReaderTest, ZeroLengthSkipsRefillAndNativeErrorsReachBothReadPaths) {
  struct FailedReader {
    Promise<io::Result<size_t>> read(void *, size_t len) {
      requested = len;
      return resolve(io::Result<size_t>(err, io::Error::from_errno(EIO)));
    }
    size_t requested = 0;
  };
  io::BufReader<FailedReader> reader(FailedReader{});
  auto                        empty = reader.read(nullptr, 0).await();
  ASSERT_TRUE(empty.is_ok());
  EXPECT_EQ(*empty, 0u);
  auto invalid = reader.read(nullptr, 1).await();
  ASSERT_TRUE(invalid.is_err());
  EXPECT_EQ(invalid.unwrap_err().kind(), io::ErrorKind::InvalidInput);
  EXPECT_EQ(reader.inner().requested, 0u);

  char bytes[9000];
  auto refill = reader.read(bytes, 1).await();
  ASSERT_TRUE(refill.is_err());
  EXPECT_EQ(refill.unwrap_err(), io::Error::from_errno(EIO));
  EXPECT_EQ(reader.inner().requested, 8192u);

  auto direct = reader.read(bytes, sizeof(bytes)).await();
  ASSERT_TRUE(direct.is_err());
  EXPECT_EQ(direct.unwrap_err(), io::Error::from_errno(EIO));
  EXPECT_EQ(reader.inner().requested, sizeof(bytes));
}

TEST(BufReaderTest, MovedFromReadReportsBadDescriptorAndMovePreservesBufferedBytes) {
  auto [input, output] = io::simplex(2);
  ASSERT_TRUE(io::write_all(output, "ab", 2).await().is_ok());
  output.close();
  io::BufReader<io::SimplexReader> reader(std::move(input));
  char                             byte  = 0;
  auto                             first = reader.read(&byte, 1).await();
  ASSERT_TRUE(first && *first == 1);
  EXPECT_EQ(byte, 'a');

  auto moved  = std::move(reader);
  auto result = reader.read(&byte, 1).await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), io::Error::from_errno(EBADF));
  auto second = moved.read(&byte, 1).await();
  ASSERT_TRUE(second && *second == 1);
  EXPECT_EQ(byte, 'b');
}

TEST(BufReaderTest, CancelledRefillReleasesBothReadSlots) {
  auto [input, output] = io::simplex(2);
  io::BufReader<io::SimplexReader> reader(std::move(input));
  char                             byte = 0;
  ASSERT_FALSE(timeout(0, reader.read(&byte, 1)).await());
  ASSERT_TRUE(io::write_all(output, "ab", 2).await().is_ok());
  output.close();
  auto first = reader.read(&byte, 1).await();
  ASSERT_TRUE(first && *first == 1);
  EXPECT_EQ(byte, 'a');
  auto empty = reader.read(nullptr, 0).await();
  ASSERT_TRUE(empty && *empty == 0);
  auto second = reader.read(&byte, 1).await();
  ASSERT_TRUE(second && *second == 1);
  EXPECT_EQ(byte, 'b');
}

} // namespace
} // namespace xpp
