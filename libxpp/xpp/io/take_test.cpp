/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * take_test.cpp - Tests for xpp::io::Take.
 */

#include <cerrno>
#include <cstring>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/io/take.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/promise.h>
#include <xpp/promise_combinators.h>

namespace xpp {
namespace {

template <class Read> void with_tcp_limit(const char *data, Read read) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = net::TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(listener.is_ok()) << listener.unwrap_err().message();
  auto addr = listener->local_addr();
  ASSERT_TRUE(addr.is_some());
  auto [server, client] = all(listener->accept(), net::TcpStream::connect(addr.unwrap())).await();
  ASSERT_TRUE(server.is_ok()) << server.unwrap_err().message();
  ASSERT_TRUE(client.is_ok()) << client.unwrap_err().message();

  ASSERT_TRUE(io::write_all(server->first, data, std::strlen(data)).await().is_ok());
  server->first.close();
  io::Take<net::TcpStream> limit(std::move(*client), 5);
  read(limit).await();
}

TEST(TakeTest, WithinLimit) {
  with_tcp_limit("hello world", [](auto &limit) -> Promise<void> {
    auto data = co_await io::read_all(limit);
    EXPECT_TRUE(data && data->len() == 5 && std::memcmp(data->data(), "hello", 5) == 0);
    EXPECT_EQ(limit.remaining(), 0u);
  });
}

TEST(TakeTest, ReadZeroAfterLimit) {
  with_tcp_limit("hello", [](auto &limit) -> Promise<void> {
    char bytes[10] = {};
    auto first     = co_await limit.read(bytes, 5);
    EXPECT_TRUE(first && *first == 5);
    EXPECT_EQ(std::memcmp(bytes, "hello", 5), 0);
    auto eof = co_await limit.read(bytes, sizeof(bytes));
    EXPECT_TRUE(eof && *eof == 0);
    EXPECT_EQ(limit.remaining(), 0u);
  });
}

TEST(TakeTest, OnlySuccessfulBytesConsumeTheLimit) {
  struct Reader {
    Promise<io::Result<size_t>> read(void *dst, size_t len) {
      ++calls;
      EXPECT_EQ(len, calls == 1 ? 2u : 1u);
      if (!dst || !len) return resolve(io::Result<size_t>(ok, 0));
      if (calls == 2) return resolve(io::Result<size_t>(err, io::Error::from_errno(EIO)));
      *static_cast<char *>(dst) = calls == 1 ? 'a' : 'b';
      return resolve(io::Result<size_t>(ok, 1));
    }
    int &calls;
  };
  int              calls = 0;
  io::Take<Reader> limit(Reader{calls}, 2);
  char             bytes[4] = {};
  auto             empty    = limit.read(nullptr, 0).await();
  ASSERT_TRUE(empty && *empty == 0);
  auto invalid = limit.read(nullptr, 1).await();
  ASSERT_TRUE(invalid.is_err());
  EXPECT_EQ(invalid.unwrap_err().kind(), io::ErrorKind::InvalidInput);
  EXPECT_EQ(calls, 0);
  EXPECT_EQ(limit.remaining(), 2u);

  auto first = limit.read(bytes, sizeof(bytes)).await();
  ASSERT_TRUE(first && *first == 1);
  EXPECT_EQ(limit.remaining(), 1u);
  auto failed = limit.read(bytes + 1, 3).await();
  ASSERT_TRUE(failed.is_err());
  EXPECT_EQ(failed.unwrap_err(), io::Error::from_errno(EIO));
  EXPECT_EQ(limit.remaining(), 1u);

  auto moved = std::move(limit);
  auto bad   = limit.read(bytes, 1).await();
  ASSERT_TRUE(bad.is_err());
  EXPECT_EQ(bad.unwrap_err(), io::Error::from_errno(EBADF));
  auto retry = moved.read(bytes + 1, 3).await();
  ASSERT_TRUE(retry && *retry == 1);
  EXPECT_EQ(std::memcmp(bytes, "ab\0\0", 4), 0);
  EXPECT_EQ(moved.remaining(), 0u);
  auto eof = moved.read(bytes, 1).await();
  ASSERT_TRUE(eof && *eof == 0);
  EXPECT_EQ(calls, 3);
}

} // namespace
} // namespace xpp
