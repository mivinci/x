/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <errno.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>

#include <xpp/event.h>
#include <xpp/promise/combinators.h>
#include <xpp/test.h>
#include <xpp/ws.h>

#include <x/http/ws_private.h>

namespace xpp {
namespace ws {
namespace {

// Connect the real parser, writer and loop to a transport which accepts one
// byte, then reports EAGAIN until the test allows the next writable edge.
class WsBackpressureTest : public xpp::test::Fixture {
protected:
  EventLoop         loop;
  WaitScope         scope{loop};
  int               peer     = -1;
  size_t            limit    = 1;
  size_t            written  = 0;
  uint8_t           wire[64] = {};
  Option<WebSocket> socket;

  void set_up() override {
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
    peer = pair[1];
    auto fd =
      xSocketCreateFromFd(pair[0], xEvent_Read, [](xSocket, xEventMask, void *) {}, nullptr);
    ASSERT_NE(fd, nullptr);
    xTransport transport = {};
    transport.ctx        = this;
    transport.read       = [](void *, void *, size_t) -> ssize_t {
      errno = EAGAIN;
      return -1;
    };
    transport.writev = [](void *arg, const iovec *iov, int count) -> ssize_t {
      auto &self = *static_cast<WsBackpressureTest *>(arg);
      if (self.written == self.limit) {
        errno = EAGAIN;
        return -1;
      }
      auto start = self.written;
      for (int i = 0; i < count && self.written < self.limit; ++i) {
        size_t room = self.limit - self.written;
        auto   n    = iov[i].iov_len < room ? iov[i].iov_len : room;
        std::memcpy(self.wire + self.written, iov[i].iov_base, n);
        self.written += n;
      }
      return static_cast<ssize_t>(self.written - start);
    };
    Options options;
    options.close_timeout_ms = 20;
    auto state               = Arc<_::Connection>::make(options);
    auto callbacks           = _::Connection::callbacks();
    auto conn =
      xWsConnCreate(nullptr, xEventLoopCurrent(), fd, transport, &callbacks, state.get(), 0);
    ASSERT_NE(conn, nullptr);
    callbacks.on_open(conn, state.get());
    socket = _::Connect(std::move(state)).poll(PromiseContext{}).unwrap().unwrap();
  }

  void tear_down() override {
    socket = none;
    if (peer >= 0) ::close(peer);
  }
};

TEST_F(WsBackpressureTest, CancelAfterSubmissionPreservesFrameAndSerializesNextWriter) {
  auto &ws = socket.unwrap();
  EXPECT_FALSE(timeout(0, ws.send(Message::text("one"))).await());
  ASSERT_EQ(written, 1u);
  auto           next = xpp::_::_extract_node(ws.send(Message::text("two")));
  PromiseContext context;
  EXPECT_FALSE(next->poll(context));
  auto busy = ws.send(Message::text("three")).await();
  ASSERT_FALSE(busy);
  EXPECT_EQ(busy.unwrap_err().kind, Error::Kind::Busy);
  limit       = sizeof(wire);
  auto result = timeout(1000, Promise<Result<void>>(std::move(next))).await();
  ASSERT_TRUE(result);
  EXPECT_TRUE(result.unwrap());
  ASSERT_EQ(written, 18u);
  for (size_t i = 0; i < written; i += 9) {
    EXPECT_EQ(wire[i], 0x81);
    EXPECT_EQ(wire[i + 1], 0x83);
    const char *word = i ? "two" : "one";
    for (size_t j = 0; j < 3; ++j)
      EXPECT_EQ(wire[i + 6 + j] ^ wire[i + 2 + j], word[j]);
  }
}

TEST_F(WsBackpressureTest, AbortSettlesPendingWriteAndClose) {
  auto          &ws    = socket.unwrap();
  auto           send  = xpp::_::_extract_node(ws.send(Message::text("pending")));
  auto           close = xpp::_::_extract_node(ws.close());
  PromiseContext context;
  EXPECT_FALSE(send->poll(context));
  EXPECT_FALSE(close->poll(context));
  ws.abort();
  auto sent   = send->poll(context);
  auto closed = close->poll(context);
  ASSERT_TRUE(sent);
  ASSERT_TRUE(closed);
  EXPECT_EQ(sent.unwrap().unwrap_err().code, 1006);
  EXPECT_EQ(closed.unwrap().unwrap_err().code, 1006);
}

TEST_F(WsBackpressureTest, CloseDeadlineSurvivesCancellationOfFirstWaiter) {
  auto &ws = socket.unwrap();
  ASSERT_FALSE(timeout(0, ws.close()).await());
  EXPECT_FALSE(ws.is_open());
  auto result = timeout(1000, ws.close()).await();
  ASSERT_TRUE(result);
  ASSERT_FALSE(result.unwrap());
  EXPECT_EQ(result.unwrap().unwrap_err().code, 1006);
  EXPECT_EQ(written, 1u);
}

} // namespace
} // namespace ws
} // namespace xpp
