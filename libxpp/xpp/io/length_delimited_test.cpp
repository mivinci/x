/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * length_delimited_test.cpp — Tests for length-delimited TCP streams.
 */

#include <poll.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/io/length_delimited.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>

namespace {

using Frame = xpp::io::Result<xpp::Bytes>;

struct Connection {
  explicit Connection(xpp::net::TcpListener &listener, size_t max = 5)
      : client(xpp::net::TcpStream::connect(listener.local_addr().unwrap()).await().unwrap()),
        frames(
          xpp::io::length_delimited(std::move(listener.accept().await().unwrap().first), max)) {}

  void put(const uint8_t *data, size_t size) {
    ASSERT_TRUE(xpp::io::write_all(client, data, size).await().is_ok());
  }

  xpp::net::TcpStream client;
  xpp::Stream<Frame>  frames;
};

void expect_eof(xpp::Stream<Frame> &frames) {
  auto end = frames.next_result().await();
  ASSERT_TRUE(end.is_ok()) << end.unwrap_err().message();
  EXPECT_FALSE(end.unwrap());
  EXPECT_FALSE(frames.next().await());
}

void expect_frame(xpp::Stream<Frame> &frames, const uint8_t *data, size_t size) {
  auto item = frames.next_result().await();
  ASSERT_TRUE(item.is_ok()) << item.unwrap_err().message();
  ASSERT_TRUE(item.unwrap());
  EXPECT_EQ(item.unwrap().unwrap(), xpp::Bytes::from(data, size));
}

void expect_error(xpp::Stream<Frame> &frames, xpp::io::ErrorKind kind) {
  auto item = frames.next_result().await();
  ASSERT_TRUE(item.is_err());
  EXPECT_EQ(item.unwrap_err().kind(), kind);
  expect_eof(frames);
}

} // namespace

TEST(LengthDelimitedTest, ResumesAfterCancellationAtEveryFrameByte) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           listener = xpp::net::TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto   client = xpp::net::TcpStream::connect(listener.local_addr().unwrap()).await().unwrap();
  auto   reader = std::move(listener.accept().await().unwrap().first);
  pollfd socket{reader.fd(), POLLIN, 0};
  auto   frames         = xpp::io::length_delimited(std::move(reader), 5);
  const uint8_t bytes[] = {0, 0, 0, 5, 'a', 'b', 0, 'c', 'd', 0, 0, 0, 0, 0, 0, 0, 1, 'z'};
  const size_t  partial = 8;
  for (size_t i = 0; i < partial; ++i) {
    SCOPED_TRACE(i);
    ASSERT_TRUE(xpp::io::write_all(client, bytes + i, 1).await());
    // Ensure the decoder has actually consumed this byte before cancelling.
    ASSERT_EQ(::poll(&socket, 1, 3000), 1);
    ASSERT_FALSE(xpp::timeout(0, frames.next_result()).await());
    uint8_t byte;
    ASSERT_EQ(::recv(socket.fd, &byte, 1, MSG_PEEK), -1);
    ASSERT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
  }

  ASSERT_TRUE(xpp::io::write_all(client, bytes + partial, sizeof(bytes) - partial).await());
  client.close();
  expect_frame(frames, bytes + 4, 5);
  expect_frame(frames, bytes + 13, 0);
  expect_frame(frames, bytes + 17, 1);
  expect_eof(frames);
}

TEST(LengthDelimitedTest, DecodesSplitEmptyBinaryAndAdjacentFrames) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           listener = xpp::net::TcpListener::bind("127.0.0.1:0").await().unwrap();
  Connection     connection(listener, 32);
  const uint8_t  bytes[] = {0, 0, 0, 5, 'a', 'b', 0, 'c', 'd', 0, 0, 0,
                            0, 0, 0, 0, 1,   'z', 0, 0,   0,   2, 0, 255};
  for (size_t i = 0; i < sizeof(bytes); ++i)
    connection.put(bytes + i, 1);
  connection.client.close();

  expect_frame(connection.frames, bytes + 4, 5);
  expect_frame(connection.frames, bytes + 13, 0);
  expect_frame(connection.frames, bytes + 17, 1);
  expect_frame(connection.frames, bytes + 22, 2);
  expect_eof(connection.frames);
}

TEST(LengthDelimitedTest, CleanEofAndEveryTruncationAreDistinguished) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           listener = xpp::net::TcpListener::bind("127.0.0.1:0").await().unwrap();
  const uint8_t  bytes[]  = {0, 0, 0, 5, 'a', 'b', 'c', 'd', 'e'};

  for (size_t prefix = 0; prefix < sizeof(bytes); ++prefix) {
    Connection connection(listener);
    if (prefix) connection.put(bytes, prefix);
    connection.client.close();
    auto item = connection.frames.next_result().await();
    if (prefix == 0) {
      ASSERT_TRUE(item.is_ok());
      EXPECT_FALSE(item.unwrap());
    } else {
      ASSERT_TRUE(item.is_err());
      EXPECT_EQ(item.unwrap_err().kind(), xpp::io::ErrorKind::UnexpectedEof);
    }
    expect_eof(connection.frames);
  }
}

TEST(LengthDelimitedTest, FrameAboveLimitTerminatesBeforeReadingPayload) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           listener = xpp::net::TcpListener::bind("127.0.0.1:0").await().unwrap();
  Connection     connection(listener, 5);
  const uint8_t  bytes[] = {0xff, 0xff, 0xff, 0xff};
  connection.put(bytes, sizeof(bytes));

  expect_error(connection.frames, xpp::io::ErrorKind::LimitExceeded);
}

TEST(LengthDelimitedTest, ZeroLimitRejectsANonemptyFrame) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           listener = xpp::net::TcpListener::bind("127.0.0.1:0").await().unwrap();
  Connection     connection(listener, 0);
  const uint8_t  bytes[] = {0, 0, 0, 0, 0, 0, 0, 1, 'x'};
  connection.put(bytes, sizeof(bytes));
  expect_frame(connection.frames, bytes, 0);
  expect_error(connection.frames, xpp::io::ErrorKind::LimitExceeded);
}

TEST(LengthDelimitedTest, ReadErrorIsDeliveredOnceThenEof) {
  xpp::net::TcpStream socket;
  auto                frames  = xpp::io::length_delimited(std::move(socket), 5);
  auto                failure = frames.next_result().await();
  ASSERT_TRUE(failure.is_err());
  EXPECT_EQ(failure.unwrap_err().raw_os_error(), EBADF);
  expect_eof(frames);

  auto moved   = xpp::io::length_delimited(std::move(socket), 5);
  auto invalid = moved.next_result().await();
  ASSERT_TRUE(invalid.is_err());
  EXPECT_EQ(invalid.unwrap_err().raw_os_error(), EBADF);
  expect_eof(moved);
}

TEST(LengthDelimitedTest, TransferRequiresIdleReaderAndPollCanRetryOnItsLoop) {
  xpp::EventLoop home, other;
  xpp::WaitScope scope(home);
  auto           listener = xpp::net::TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto client = xpp::net::TcpStream::connect(listener.local_addr().unwrap()).await().unwrap();
  auto reader = std::move(listener.accept().await().unwrap().first);
  {
    auto ready = reader.readable();
    EXPECT_THROW(xpp::io::length_delimited(std::move(reader), 5), std::logic_error);
    ASSERT_TRUE(reader.is_open());
  }
  {
    xpp::WaitScope foreign(other);
    EXPECT_THROW(xpp::io::length_delimited(std::move(reader), 5), std::logic_error);
    ASSERT_TRUE(reader.is_open());
  }
  auto frames = xpp::io::length_delimited(std::move(reader), 5);
  auto next   = frames.next_result();
  {
    xpp::WaitScope foreign(other);
    EXPECT_THROW(next.await(), xpp::BlockingAwaitError);
  }
  const uint8_t wire[] = {0, 0, 0, 1, 'a'};
  ASSERT_TRUE(xpp::io::write_all(client, wire, sizeof(wire)).await());
  EXPECT_EQ(next.await().unwrap().unwrap(), xpp::Bytes::from("a"));
}

TEST(LengthDelimitedTest, ShutdownCancelsAnIncompleteRead) {
  xpp::Promise<xpp::Option<Frame>> request;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto           listener = xpp::net::TcpListener::bind("127.0.0.1:0").await().unwrap();
    Connection     connection(listener);
    auto           pending = xpp::_::_extract_node(connection.frames.next());
    ASSERT_FALSE(pending->poll(xpp::PromiseContext{}));
    request = xpp::Promise<xpp::Option<Frame>>(std::move(pending));
  }
  EXPECT_THROW(request.await(), xpp::TaskCancelled);
}
