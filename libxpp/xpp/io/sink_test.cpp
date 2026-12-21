/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * sink_coroutine_test.cpp — Tests for xpp::io::Sink.
 */
#include <gtest/gtest.h>
#include <xpp/io/sink.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/net/test_helpers.h>
#include <xpp/promise.h>
#include <xpp/promise_combinators.h>

using xpp::net::TcpListener;
using xpp::net::TcpStream;

TEST(SinkTest, WriteReturnsLen) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  xpp::io::Sink  s;
  auto           result = s.write("hello", 5).await();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(*result, 5u);
  ASSERT_TRUE(s.flush().await().is_ok());
}

TEST(SinkTest, RejectsNullBufferOnlyWhenNonempty) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           s = xpp::io::sink();
  ASSERT_TRUE(s.write(nullptr, 0).await().is_ok());
  auto result = s.write(nullptr, 1).await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);
}

xpp::Promise<void> do_copy_to_sink() {
  uint16_t port = get_free_port();
  auto     lr = co_await xpp::net::TcpListener::bind(("127.0.0.1:" + std::to_string(port)).c_str());
  TcpListener listener = std::move(lr).unwrap();

  auto server = listener.accept();
  auto client = xpp::net::TcpStream::connect(("127.0.0.1:" + std::to_string(port)).c_str());

  auto [sp, cr] = co_await xpp::all(std::move(server), std::move(client));
  EXPECT_TRUE(sp.is_ok());
  EXPECT_TRUE(cr.is_ok());
  if (!sp.is_ok() || !cr.is_ok()) co_return;
  auto      accepted = std::move(sp).unwrap();
  TcpStream cc       = std::move(cr).unwrap();

  auto wrote = co_await cc.write("hello", 5);
  EXPECT_TRUE(wrote.is_ok());
  cc.close();

  TcpStream sc     = std::move(accepted.first);
  auto      s      = xpp::io::sink();
  auto      copied = co_await xpp::io::copy(sc, s);
  EXPECT_TRUE(copied.is_ok());
  co_return;
}

TEST(SinkTest, CopyToSink) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_copy_to_sink().await();
}
