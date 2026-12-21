/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * udp_test.cpp — Tests for xpp::net::UdpSocket.
 */

#include <cstdio>
#include <cstring>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/net/addr.h>
#include <xpp/net/udp.h>
#include <xpp/promise.h>

#include <x/base/event.h>

using xpp::net::UdpSocket;

TEST(UdpSocketTest, BindRequiresAnEventLoop) {
  ASSERT_EQ(xEventLoopCurrent(), nullptr);
  auto result = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().raw_xerrno(), xErrno_InvalidContext);
}

TEST(UdpSocketTest, BindAndIsOpen) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto sock_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(sock_r.is_ok());
  UdpSocket sock = std::move(sock_r).unwrap();
  EXPECT_TRUE(sock.is_open());
  EXPECT_GE(sock.fd(), 0);
}

TEST(UdpSocketTest, BindHostnamePreservesPort) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto probe_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(probe_r.is_ok());
  UdpSocket probe         = std::move(probe_r).unwrap();
  uint16_t  expected_port = probe.local_addr().unwrap().port();
  ASSERT_GT(expected_port, 0);
  probe.close();

  char address[32];
  std::snprintf(address, sizeof(address), "localhost:%u", static_cast<unsigned>(expected_port));
  auto sock_r = UdpSocket::bind(address).await();
  ASSERT_TRUE(sock_r.is_ok());
  UdpSocket sock = std::move(sock_r).unwrap();
  ASSERT_TRUE(sock.is_open());

  auto addr = sock.local_addr();
  ASSERT_TRUE(addr.is_some());
  EXPECT_EQ(addr.unwrap().port(), expected_port);
}

TEST(UdpSocketTest, LoopbackSendRecv) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto server_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(server_r.is_ok());
  UdpSocket server = std::move(server_r).unwrap();
  ASSERT_TRUE(server.is_open());

  auto client_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(client_r.is_ok());
  UdpSocket client = std::move(client_r).unwrap();
  ASSERT_TRUE(client.is_open());

  auto server_addr = server.local_addr();
  auto client_addr = client.local_addr();
  ASSERT_TRUE(server_addr.is_some());
  ASSERT_TRUE(client_addr.is_some());

  char server_buf[64];

  // Server: recv_from
  auto recv_p = server.recv_from(server_buf, sizeof(server_buf));

  // Client: send_to server
  const char *msg    = "udp-hello";
  auto        send_p = client.send_to(msg, 9, server_addr.unwrap());

  auto recv_result = recv_p.await();
  send_p.await();

  ASSERT_EQ(recv_result.first, 9);
  EXPECT_EQ(std::memcmp(server_buf, "udp-hello", 9), 0);
}

TEST(UdpSocketTest, RecvFromReturnsPeerAddr) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto server_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(server_r.is_ok());
  UdpSocket server = std::move(server_r).unwrap();
  ASSERT_TRUE(server.is_open());

  auto client_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(client_r.is_ok());
  UdpSocket client = std::move(client_r).unwrap();
  ASSERT_TRUE(client.is_open());

  auto server_addr = server.local_addr().unwrap();
  auto client_addr = client.local_addr().unwrap();

  char server_buf[64];

  auto recv_p = server.recv_from(server_buf, sizeof(server_buf));
  auto send_p = client.send_to("ping", 4, server_addr);

  auto recv_result = recv_p.await();
  send_p.await();

  ASSERT_EQ(recv_result.first, 4);
  EXPECT_EQ(recv_result.second, client_addr);
}

/* ── Connected mode ────────────────────────────────────────────────── */

TEST(UdpSocketTest, ConnectAndRecvSend) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto server_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(server_r.is_ok());
  UdpSocket server = std::move(server_r).unwrap();
  ASSERT_TRUE(server.is_open());

  auto client_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(client_r.is_ok());
  UdpSocket client = std::move(client_r).unwrap();
  ASSERT_TRUE(client.is_open());

  client.connect(server.local_addr().unwrap());
  EXPECT_TRUE(client.peer_addr().is_some());

  // Send from client (connected) to server
  auto send_p = client.send("hello", 5);

  char server_buf[64];
  auto recv_p = server.recv_from(server_buf, sizeof(server_buf));

  auto recv_result = recv_p.await();
  send_p.await();

  ASSERT_EQ(recv_result.first, 5);
  EXPECT_EQ(std::memcmp(server_buf, "hello", 5), 0);
}

TEST(UdpSocketTest, MovePreservesConnectedPeer) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto server_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(server_r.is_ok());
  UdpSocket server      = std::move(server_r).unwrap();
  auto      server_addr = server.local_addr().unwrap();

  auto client_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(client_r.is_ok());
  UdpSocket client = std::move(client_r).unwrap();
  ASSERT_EQ(client.connect(server_addr), xErrno_Ok);

  UdpSocket moved(std::move(client));
  EXPECT_FALSE(client.is_open());
  EXPECT_TRUE(client.peer_addr().is_none());
  ASSERT_TRUE(moved.peer_addr().is_some());
  EXPECT_EQ(moved.peer_addr().unwrap(), server_addr);

  auto send_p = moved.send("moved", 5);
  char buf[32];
  auto recv_p      = server.recv_from(buf, sizeof(buf));
  auto recv_result = recv_p.await();
  send_p.await();
  ASSERT_EQ(recv_result.first, 5);
  EXPECT_EQ(std::memcmp(buf, "moved", 5), 0);
}

TEST(UdpSocketTest, PendingReadSurvivesMove) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto sock_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(sock_r.is_ok());
  UdpSocket sock = std::move(sock_r).unwrap();
  auto      addr = sock.local_addr().unwrap();

  auto client_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(client_r.is_ok());
  UdpSocket client = std::move(client_r).unwrap();

  char buf[16];
  auto pending = sock.recv_from(buf, sizeof(buf));

  UdpSocket moved(std::move(sock));
  auto      send_result = client.send_to("alive", 5, addr).await();
  ASSERT_EQ(send_result, 5);

  auto result = pending.await();
  ASSERT_EQ(result.first, 5);
  EXPECT_EQ(std::memcmp(buf, "alive", 5), 0);
}

TEST(UdpSocketTest, PendingReadSettlesOnClose) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto sock_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(sock_r.is_ok());
  UdpSocket sock = std::move(sock_r).unwrap();

  char buf[16];
  auto pending = sock.recv_from(buf, sizeof(buf));

  UdpSocket moved(std::move(sock));
  moved.close();

  auto result = pending.await();
  EXPECT_EQ(result.first, -1);
  EXPECT_EQ(result.second, xpp::net::SocketAddr::unspecified());
}

TEST(UdpSocketTest, PendingPeekSurvivesMoveAndLeavesTheDatagramQueued) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           socket  = UdpSocket::bind("127.0.0.1:0").await().unwrap();
  auto           peer    = UdpSocket::bind("127.0.0.1:0").await().unwrap();
  char           byte    = 0;
  auto           pending = socket.peek_from(&byte, 1);
  UdpSocket      moved(std::move(socket));
  EXPECT_THROW(moved.recv_from(&byte, 1).await(), std::logic_error);
  ASSERT_EQ(peer.send_to("a", 1, moved.local_addr().unwrap()).await(), 1);
  auto peeked = pending.await();
  ASSERT_EQ(peeked.first, 1);
  EXPECT_EQ(peeked.second, peer.local_addr().unwrap());
  EXPECT_EQ(byte, 'a');
  byte             = 0;
  auto recv_result = moved.recv_from(&byte, 1).await();
  ASSERT_EQ(recv_result.first, 1);
  EXPECT_EQ(byte, 'a');
}

TEST(UdpSocketTest, ReplacingSocketCannotRedirectItsPendingRead) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           socket  = UdpSocket::bind("127.0.0.1:0").await().unwrap();
  char           byte    = 0;
  auto           pending = socket.recv(&byte, 1);
  socket.close();
  socket = UdpSocket::bind("127.0.0.1:0").await().unwrap();
  ASSERT_EQ(socket.try_send_to("x", 1, socket.local_addr().unwrap()), 1);
  EXPECT_EQ(pending.await(), -1);
  EXPECT_EQ(byte, 0);
  ASSERT_EQ(socket.recv(&byte, 1).await(), 1);
  EXPECT_EQ(byte, 'x');
}

TEST(UdpSocketTest, ShutdownCancelsReadEvenAfterReadinessWasDelivered) {
  UdpSocket             socket;
  xpp::Promise<ssize_t> pending;
  char                  byte = 0;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    socket = UdpSocket::bind("127.0.0.1:0").await().unwrap();
    ASSERT_EQ(socket.connect(socket.local_addr().unwrap()), xErrno_Ok);
    pending = socket.peek(&byte, 1);
    ASSERT_EQ(socket.try_send("x", 1), 1);
    loop.run(xpp::RunMode::NoWait);
  }
  EXPECT_FALSE(socket.is_open());
  EXPECT_TRUE(socket.peer_addr().is_none());
  EXPECT_THROW(pending.await(), xpp::TaskCancelled);
  EXPECT_EQ(byte, 0);
}

/* ── try_* methods ─────────────────────────────────────────────────── */

TEST(UdpSocketTest, TryRecvFromNoData) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto sock_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(sock_r.is_ok());
  UdpSocket sock = std::move(sock_r).unwrap();

  char buf[16];
  auto result = sock.try_recv_from(buf, sizeof(buf));
  EXPECT_LT(result.first, 0); // no data available
  EXPECT_TRUE(result.second.is_none());
}

TEST(UdpSocketTest, TrySendTo) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto sock_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(sock_r.is_ok());
  UdpSocket sock = std::move(sock_r).unwrap();

  auto    addr = sock.local_addr().unwrap();
  ssize_t n    = sock.try_send_to("hi", 2, addr);
  EXPECT_GT(n, 0);
}

/* ── Socket options ────────────────────────────────────────────────── */

TEST(UdpSocketTest, Broadcast) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto sock_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(sock_r.is_ok());
  UdpSocket sock = std::move(sock_r).unwrap();

  auto r = sock.set_broadcast(true);
  EXPECT_TRUE(r.is_ok());

  auto b = sock.broadcast();
  EXPECT_TRUE(b.is_ok());
  EXPECT_TRUE(b.unwrap());
}

TEST(UdpSocketTest, Ttl) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto sock_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(sock_r.is_ok());
  UdpSocket sock = std::move(sock_r).unwrap();

  auto r = sock.set_ttl(64);
  EXPECT_TRUE(r.is_ok());

  auto t = sock.ttl();
  EXPECT_TRUE(t.is_ok());
  EXPECT_EQ(t.unwrap(), 64u);
}

TEST(UdpSocketTest, TakeError) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto sock_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(sock_r.is_ok());
  UdpSocket sock = std::move(sock_r).unwrap();

  int err = sock.take_error();
  EXPECT_EQ(err, 0);
}

/* ── Readiness ─────────────────────────────────────────────────────── */

TEST(UdpSocketTest, ReadableWritable) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto sock_r = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(sock_r.is_ok());
  UdpSocket sock = std::move(sock_r).unwrap();

  // Writable should be immediately ready for a fresh socket
  sock.writable().await();
  SUCCEED();
}
