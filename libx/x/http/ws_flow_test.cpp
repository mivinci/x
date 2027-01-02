/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "ws_private.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <xpp/test.h>

#include <x/base/test_helper.h>

// Read through a real socket. Limit each write and stop at a chosen byte
// so the next writable edge resumes a partially transmitted, masked frame.
class WsFlowTest : public xpp::test::Fixture {
protected:
  xEventLoop loop         = nullptr;
  xWsConn    conn         = nullptr;
  int        fd           = -1;
  int        peer         = -1;
  size_t     chunk        = 3;
  size_t     blocked_at   = SIZE_MAX;
  bool       write_error  = false;
  bool       read_error   = false;
  uint8_t    wire[512]    = {};
  size_t     written      = 0;
  unsigned   messages     = 0;
  unsigned   closes       = 0;
  unsigned   drains       = 0;
  unsigned   destroyed    = 0;
  unsigned   pauses       = 0;
  uint16_t   close_code   = 0;
  char       payload[128] = {};
  enum Drain {
    Idle,
    Abort,
    Close
  } drain = Idle;

  static ssize_t read_some(void *arg, void *buf, size_t len) {
    auto &self = *static_cast<WsFlowTest *>(arg);
    if (self.read_error) {
      errno = EIO;
      return -1;
    }
    return recv(self.fd, buf, len < self.chunk ? len : self.chunk, 0);
  }

  static ssize_t write_some(void *arg, const struct iovec *iov, int count) {
    auto &self = *static_cast<WsFlowTest *>(arg);
    if (self.write_error || self.written == self.blocked_at) {
      errno = self.write_error ? EIO : EAGAIN;
      return -1;
    }
    size_t limit = self.blocked_at - self.written;
    if (limit > self.chunk) limit = self.chunk;
    size_t copied = 0;
    for (int i = 0; i < count && copied < limit; ++i) {
      size_t n = iov[i].iov_len;
      if (n > limit - copied) n = limit - copied;
      if (n > sizeof(self.wire) - self.written) {
        errno = ENOBUFS;
        return -1;
      }
      memcpy(self.wire + self.written, iov[i].iov_base, n);
      self.written += n;
      copied += n;
    }
    return static_cast<ssize_t>(copied);
  }

  void set_up() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    fd          = fds[0];
    peer        = fds[1];
    auto socket = xSocketCreateFromFd(fd, xEvent_Read, [](xSocket, xEventMask, void *) {}, nullptr);
    ASSERT_NE(socket, nullptr);
    xTransport transport = {};
    transport.ctx        = this;
    transport.read       = read_some;
    transport.writev     = write_some;
    transport.destroy    = [](void *arg) { ++static_cast<WsFlowTest *>(arg)->destroyed; };
    xWsCallbacks cbs     = {};
    cbs.on_message       = [](xWsConn handle, xWsOpcode, const void *data, size_t len, void *arg) {
      auto &self = *static_cast<WsFlowTest *>(arg);
      ++self.messages;
      ASSERT_LT(len, sizeof(self.payload));
      if (len) memcpy(self.payload, data, len);
      self.payload[len] = 0;
      if (self.pauses) {
        --self.pauses;
        EXPECT_EQ(xWsPause(handle), xErrno_Ok);
      }
    };
    cbs.on_close = [](xWsConn, uint16_t code, const char *, size_t, void *arg) {
      auto &self = *static_cast<WsFlowTest *>(arg);
      ++self.closes;
      self.conn       = nullptr;
      self.close_code = code;
    };
    conn = xWsConnCreate(nullptr, loop, socket, transport, &cbs, this, 0);
    ASSERT_NE(conn, nullptr);
    xWsFlowControl flow    = {};
    flow.max_message_bytes = 8;
    flow.max_write_bytes   = 136;
    flow.close_timeout_ms  = 1000;
    flow.on_drain          = [](xWsConn handle, void *arg) {
      auto &self = *static_cast<WsFlowTest *>(arg);
      ++self.drains;
      if (self.drain == Abort) xWsAbort(handle);
      if (self.drain == Close) EXPECT_EQ(xWsClose(handle, 1000), xErrno_Ok);
    };
    ASSERT_EQ(xWsSetFlowControl(conn, &flow), xErrno_Ok);
  }

  void tear_down() override {
    if (conn) xWsAbort(conn);
    if (peer >= 0) close(peer);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
  }

  template <size_t N> void input(const char (&bytes)[N]) {
    ASSERT_EQ(send(peer, bytes, N - 1, 0), static_cast<ssize_t>(N - 1));
    run_for(loop, 5);
  }

  void resume_write() {
    blocked_at = SIZE_MAX;
    run_for(loop, 5);
  }
};

TEST_F(WsFlowTest, ResumeReplaysBufferedFramesWithoutANewReadinessEdge) {
  chunk  = 64;
  pauses = 2;
  input("\x82\x05"
        "first"
        "\x82\x06"
        "second"
        "\x82\x00");
  ASSERT_EQ(messages, 1u);
  EXPECT_STREQ(payload, "first");
  ASSERT_EQ(xWsResume(conn), xErrno_Ok);
  ASSERT_EQ(messages, 2u);
  EXPECT_STREQ(payload, "second");
  ASSERT_EQ(xWsResume(conn), xErrno_Ok);
  EXPECT_EQ(messages, 3u);
  EXPECT_STREQ(payload, "");
}

TEST_F(WsFlowTest, PauseBeforeFreshReadPreservesShortReads) {
  ASSERT_EQ(xWsPause(conn), xErrno_Ok);
  input("\x82\x05"
        "first"
        "\x82\x06"
        "second");
  ASSERT_EQ(messages, 0u);
  ASSERT_EQ(xWsResume(conn), xErrno_Ok);
  EXPECT_EQ(messages, 2u);
  EXPECT_STREQ(payload, "second");
}

TEST_F(WsFlowTest, WriteLimitIncludesHeaderAndMaskAndRejectsWithoutAppending) {
  char data[129];
  memset(data, 'a', sizeof(data));
  blocked_at = 0;
  ASSERT_EQ(xWsSend(conn, xWsOpcode_Binary, data, 128), xErrno_Ok);
  ASSERT_EQ(xWsBufferedAmount(conn), 136u);
  EXPECT_EQ(xWsSend(conn, xWsOpcode_Binary, data, 129), xErrno_InvalidArg);
  EXPECT_EQ(xWsSend(conn, xWsOpcode_Binary, data, 1), xErrno_Again);
  EXPECT_EQ(xWsBufferedAmount(conn), 136u);
  resume_write();
  ASSERT_EQ(written, 136u);
  EXPECT_EQ(wire[0], 0x82);
  EXPECT_EQ(wire[1], 0xfe);
  EXPECT_EQ(wire[2], 0);
  EXPECT_EQ(wire[3], 128);
  for (size_t i = 0; i < 128; ++i)
    EXPECT_EQ(wire[8 + i] ^ wire[4 + i % 4], data[i]);
  EXPECT_EQ(drains, 1u);
  EXPECT_EQ(xWsBufferedAmount(conn), 0u);
}

TEST_F(WsFlowTest, DrainFiresOnceAfterShortWritesAndCanAbort) {
  blocked_at = 5;
  drain      = Abort;
  ASSERT_EQ(xWsSend(conn, xWsOpcode_Text, "pending", 7), xErrno_Ok);
  ASSERT_EQ(xWsBufferedAmount(conn), 8u);
  resume_write();
  EXPECT_EQ(drains, 1u);
  EXPECT_EQ(closes, 1u);
  EXPECT_EQ(close_code, 1006);
  EXPECT_EQ(destroyed, 1u);
}

TEST_F(WsFlowTest, WritesMakeProgressWhilePausedAndDrainCanClose) {
  blocked_at = 2;
  drain      = Close;
  ASSERT_EQ(xWsPause(conn), xErrno_Ok);
  ASSERT_EQ(xWsSend(conn, xWsOpcode_Text, "pending", 7), xErrno_Ok);
  resume_write();
  ASSERT_EQ(drains, 1u);
  ASSERT_EQ(closes, 0u);
  input("\x88\x02\x03\xe8");
  EXPECT_EQ(closes, 1u);
  EXPECT_EQ(close_code, 1000);
}

TEST_F(WsFlowTest, ReadErrorClosesOnce) {
  read_error = true;
  input("\x82\x00");
  EXPECT_EQ(closes, 1u);
  EXPECT_EQ(close_code, 1006);
  EXPECT_EQ(destroyed, 1u);
}

TEST_F(WsFlowTest, SimultaneousCloseFinishesThePartiallyWrittenFrameOnce) {
  blocked_at = 1;
  ASSERT_EQ(xWsClose(conn, 1000), xErrno_Ok);
  ASSERT_EQ(written, 1u);
  input("\x88\x05\x03\xe9"
        "bye");
  ASSERT_EQ(closes, 0u);
  // Our writev stub returned EAGAIN on a physically writable socket.
  // Re-arm the edge consumed while dispatching the peer's Close.
  auto sock = static_cast<xWsConn_ *>(conn)->sock;
  ASSERT_EQ(xSocketSetMask(sock, 0), xErrno_Ok);
  ASSERT_EQ(xSocketSetMask(sock, xEvent_Write), xErrno_Ok);
  resume_write();
  ASSERT_EQ(written, 8u);
  EXPECT_EQ(wire[0], 0x88);
  EXPECT_EQ(wire[1], 0x82);
  EXPECT_EQ(wire[6] ^ wire[2], 3);
  EXPECT_EQ(wire[7] ^ wire[3], 232);
  EXPECT_EQ(closes, 1u);
  EXPECT_EQ(close_code, 1001);
  EXPECT_EQ(destroyed, 1u);
}

TEST_F(WsFlowTest, PendingWriteErrorClosesWithoutDrain) {
  blocked_at = 0;
  ASSERT_EQ(xWsSend(conn, xWsOpcode_Text, "pending", 7), xErrno_Ok);
  write_error = true;
  resume_write();
  EXPECT_EQ(drains, 0u);
  EXPECT_EQ(closes, 1u);
  EXPECT_EQ(close_code, 1006);
}

TEST_F(WsFlowTest, NegotiatedDeflateDoesNotRelaxPlainMessageLimit) {
  auto *ws               = static_cast<xWsConn_ *>(conn);
  ws->parser.allow_rsv1  = 1;
  xWsFlowControl flow    = ws->flow;
  flow.max_message_bytes = 300;
  ASSERT_EQ(xWsSetFlowControl(conn, &flow), xErrno_Ok);
  input("\x82\x7e\x01\x2d"); // 301 bytes declared, no payload.
  EXPECT_EQ(close_code, 1009);
  EXPECT_EQ(messages, 0u);
}

TEST_F(WsFlowTest, FullFragmentBudgetStillAllowsPingAndEmptyFinalFragment) {
  input("\x02\x08"
        "12345678"
        "\x89\x09"
        "123456789"
        "\x80\x00");
  ASSERT_EQ(closes, 0u);
  EXPECT_EQ(messages, 1u);
  EXPECT_STREQ(payload, "12345678");
  input("\x82\x08"
        "abcdefgh");
  EXPECT_EQ(messages, 2u);
}

TEST_F(WsFlowTest, CumulativeFragmentLimitCloses1009) {
  input("\x02\x04"
        "four"
        "\x00\x04"
        "four");
  ASSERT_EQ(closes, 0u);
  input("\x80\x01"); // Reject a ninth byte before it arrives.
  EXPECT_EQ(close_code, 1009);
  EXPECT_EQ(messages, 0u);
}

TEST_F(WsFlowTest, Utf8IsCheckedAfterReassembly) {
  input("\x01\x01\xe2\x80\x02\x82\xac");
  ASSERT_EQ(messages, 1u);
  EXPECT_STREQ(payload, "\xe2\x82\xac");
  input("\x81\x03\xed\xa0\x80");
  EXPECT_EQ(close_code, 1007);
  EXPECT_EQ(messages, 1u);
}

TEST_F(WsFlowTest, RejectsMalformedCloseAndReservedOutboundCode) {
  EXPECT_EQ(xWsClose(conn, 1006), xErrno_InvalidArg);
  input("\x88\x01x");
  EXPECT_EQ(close_code, 1002);
}
