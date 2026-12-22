/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdio>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/http/test/server.h>
#include <xpp/own.h>
#include <xpp/promise_combinators.h>
#include <xpp/ws.h>

namespace xpp {
namespace ws {
namespace {

Promise<void> exchange(const char *url) {
  auto connected = co_await connect(url);
  if (!connected) throw std::runtime_error("connect failed");
  auto socket   = std::move(connected).unwrap();
  auto messages = socket.messages();
  EXPECT_TRUE(co_await socket.send(Message::text("hello")));
  auto reply = co_await messages.next_result();
  if (!reply || !reply.unwrap()) throw std::runtime_error("missing response");
  EXPECT_EQ(reply.unwrap().unwrap().data(), Bytes::from("hello!"));
  EXPECT_FALSE(co_await messages.next());
  EXPECT_EQ(socket.close_code(), 1000);
}

TEST(WsCoroutineTest, MoveOnlyHandlerLivesAcrossSuspensionAndClosesOnReturn) {
  EventLoop          loop;
  WaitScope          scope(loop);
  http::test::Server server([](http::Request) {
    return upgrade([suffix = Own<char>(new char('!'))](WebSocket socket) -> Promise<Result<void>> {
      auto messages = socket.messages();
      auto input    = co_await messages.next_result();
      if (!input || !input.unwrap()) co_return Result<void>(err, Error(Error::Kind::Closed));
      auto text = input.unwrap().unwrap().data().to_string().unwrap();
      co_await after(1);
      text.push(*suffix);
      co_return co_await socket.send(Message::text(std::move(text)));
    });
  });
  char               url[64];
  std::snprintf(url, sizeof(url), "ws://127.0.0.1:%u/", static_cast<unsigned>(server.port()));
  EXPECT_TRUE(timeout(3000, exchange(url)).await());
}

} // namespace
} // namespace ws
} // namespace xpp
