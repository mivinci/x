/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tcp_test.cpp — Tests for xpp::net::TcpStream and TcpListener.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/net/addr.h>
#include <xpp/net/tcp.h>
#include <xpp/net/test_helpers.h>
#include <xpp/promise.h>
#include <xpp/promise_combinators.h>

#include <x/base/event.h>

using xpp::net::Ipv4Addr;
using xpp::net::Ipv6Addr;
using xpp::net::SocketAddr;
using xpp::net::SocketAddrV4;
using xpp::net::SocketAddrV6;
using xpp::net::TcpListener;
using xpp::net::TcpStream;

using Accepted = std::pair<TcpStream, SocketAddr>;

/* ── TcpStream ──────────────────────────────────────────────────────── */

TEST(TcpConnTest, ConnectFailure) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  // Port 1 on loopback: ECONNREFUSED (no listener, port < 1024 needs root)
  auto result = TcpStream::connect("127.0.0.1:1").await();
  ASSERT_TRUE(result.is_err());
  EXPECT_NE(result.unwrap_err().kind(), xpp::io::ErrorKind::TimedOut);
}

TEST(TcpConnTest, InvalidTlsContextRejectsBeforeOpeningAPlainConnection) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           bound = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(bound.is_ok());
  auto                       listener = std::move(bound).unwrap();
  auto                       addr     = listener.local_addr().unwrap();
  const xpp::net::TlsContext invalid;

  auto by_addr = TcpStream::connect(addr, invalid).await();
  ASSERT_TRUE(by_addr.is_err());
  EXPECT_EQ(by_addr.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);

  char hostname[32];
  std::snprintf(hostname, sizeof(hostname), "localhost:%u", static_cast<unsigned>(addr.port()));
  auto by_name = TcpStream::connect(hostname, invalid).await();
  ASSERT_TRUE(by_name.is_err());
  EXPECT_EQ(by_name.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);
}

TEST(TcpConnTest, ConnectAndSendRecv) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto listener_r = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(listener_r.is_ok());
  TcpListener listener = std::move(listener_r).unwrap();
  ASSERT_TRUE(listener.is_open());

  auto peers =
    xpp::all(listener.accept(), TcpStream::connect(listener.local_addr().unwrap())).await();
  ASSERT_TRUE(std::get<1>(peers).is_ok());
  auto server_conn = std::move(std::get<0>(peers).first);
  auto client_conn = std::move(std::get<1>(peers)).unwrap();
  ASSERT_TRUE(server_conn.is_open());
  ASSERT_TRUE(client_conn.is_open());

  char        client_buf[64];
  char        server_buf[64];
  const char *msg = "hello";

  // Client send
  ssize_t sent = client_conn.write(msg, 5).await();
  EXPECT_EQ(sent, 5);

  // Server recv
  ssize_t recvd = server_conn.read(server_buf, sizeof(server_buf)).await();
  ASSERT_EQ(recvd, 5);
  EXPECT_EQ(std::memcmp(server_buf, msg, 5), 0);

  // Server echo back
  ssize_t echoed = server_conn.write(server_buf, static_cast<size_t>(recvd)).await();
  EXPECT_EQ(echoed, 5);

  // Client recv echo
  ssize_t echoed_recvd = client_conn.read(client_buf, sizeof(client_buf)).await();
  ASSERT_EQ(echoed_recvd, 5);
  EXPECT_EQ(std::memcmp(client_buf, msg, 5), 0);
}

TEST(TcpConnTest, PendingReadUsesTheConnectedSocketRegistration) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           bound = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(bound.is_ok());
  auto listener  = std::move(bound).unwrap();
  auto accepted  = listener.accept();
  auto connected = TcpStream::connect(listener.local_addr().unwrap()).await();
  ASSERT_TRUE(connected.is_ok());
  auto client  = std::move(connected).unwrap();
  auto server  = accepted.await();
  char byte    = 0;
  auto pending = server.first.read(&byte, 1);
  EXPECT_EQ(client.write("a", 1).await(), 1);
  ASSERT_EQ(pending.await(), 1);
  EXPECT_EQ(byte, 'a');
  auto reply = client.read(&byte, 1);
  EXPECT_EQ(server.first.write("b", 1).await(), 1);
  ASSERT_EQ(reply.await(), 1);
  EXPECT_EQ(byte, 'b');
}

TEST(TcpConnTest, MovedConnectionKeepsPendingPeekAndCancelsReadOnLoopShutdown) {
  TcpStream             server;
  TcpStream             client;
  xpp::Promise<ssize_t> pending;
  char                  byte = 0;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto           listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
    auto           accepted = listener.accept();
    client                  = TcpStream::connect(listener.local_addr().unwrap()).await().unwrap();
    auto peer               = accepted.await();
    auto peek               = peer.first.peek(&byte, 1);
    server                  = std::move(peer.first);
    EXPECT_FALSE(peer.first.is_open());
    ASSERT_EQ(client.try_write("p", 1), 1);
    ASSERT_EQ(peek.await(), 1);
    EXPECT_EQ(byte, 'p');
    ASSERT_EQ(server.try_read(&byte, 1), 1);
    pending = server.read(&byte, 1);
  }
  EXPECT_FALSE(server.is_open());
  EXPECT_FALSE(client.is_open());
  EXPECT_THROW(pending.await(), xpp::TaskCancelled);
  EXPECT_EQ(server.try_read(&byte, 1), -1);
  EXPECT_EQ(client.write("z", 1).await(), -1);
}

TEST(TcpConnTest, PeerAndLocalAddr) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto listener_r = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(listener_r.is_ok());
  TcpListener listener = std::move(listener_r).unwrap();
  ASSERT_TRUE(listener.is_open());

  xpp::Option<SocketAddr> server_peer;
  auto accept_p = listener.accept().then([&server_peer](Accepted p) { server_peer = p.second; });

  TcpStream client;
  auto      connect_p = TcpStream::connect(listener.local_addr().unwrap())
                     .then([&client](xpp::io::Result<TcpStream> r) {
                       ASSERT_TRUE(r.is_ok());
                       client = std::move(r).unwrap();
                     });

  connect_p.await();
  accept_p.await();

  ASSERT_TRUE(client.is_open());
  auto client_local = client.local_addr();
  auto client_peer  = client.peer_addr();
  ASSERT_TRUE(client_local.is_some());
  ASSERT_TRUE(client_peer.is_some());
  ASSERT_TRUE(server_peer.is_some());

  EXPECT_EQ(client_peer.unwrap().port(), listener.local_addr().unwrap().port());
  EXPECT_EQ(server_peer.unwrap().port(), client_local.unwrap().port());
}

TEST(TcpConnTest, ConnectsIpv6SocketAddrOverLoopback) {
  int fd = ::socket(AF_INET6, SOCK_STREAM, 0);
  if (fd < 0) GTEST_SKIP() << "IPv6 is unavailable";
  struct sockaddr_in6 addr = {};
  addr.sin6_family         = AF_INET6;
  addr.sin6_addr           = in6addr_loopback;
  addr.sin6_port           = 0;
  if (::bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0 ||
      ::listen(fd, 1) < 0) {
    ::close(fd);
    GTEST_SKIP() << "IPv6 loopback is unavailable";
  }
  socklen_t len = sizeof(addr);
  ASSERT_EQ(::getsockname(fd, reinterpret_cast<struct sockaddr *>(&addr), &len), 0);

  uint16_t       port = ntohs(addr.sin6_port);
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           target = SocketAddr::from(SocketAddrV6::from(Ipv6Addr::localhost(), port, 0, 0));
  auto           connected = TcpStream::connect(target).await();
  ASSERT_TRUE(connected.is_ok());
  int peer = ::accept(fd, nullptr, nullptr);
  ASSERT_GE(peer, 0);
  auto client = std::move(connected).unwrap();
  ASSERT_EQ(client.write("ipv6", 4).await(), 4);
  char buf[4] = {};
  ASSERT_EQ(::recv(peer, buf, sizeof(buf), 0), 4);
  EXPECT_EQ(std::memcmp(buf, "ipv6", 4), 0);
  ::close(peer);
  ::close(fd);
}

/* ── TcpListener ──────────────────────────────────────────────────── */

TEST(TcpListenerTest, BindAndAccept) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto listener_r = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(listener_r.is_ok());
  TcpListener listener = std::move(listener_r).unwrap();
  ASSERT_TRUE(listener.is_open());

  bool accepted = false;
  auto accept_p = listener.accept().then([&accepted](Accepted p) { accepted = p.first.is_open(); });

  auto connect_p = TcpStream::connect(listener.local_addr().unwrap()).discard();

  connect_p.await();
  accept_p.await();
  EXPECT_TRUE(accepted);
}

TEST(TcpListenerTest, BindSocketAddrUsesNumericText) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           target = SocketAddr::from(SocketAddrV4::from(Ipv4Addr::from(127, 0, 0, 1), 0));
  auto           bound  = TcpListener::bind(target).await();
  ASSERT_TRUE(bound.is_ok());
  auto listener = std::move(bound).unwrap();
  ASSERT_TRUE(listener.is_open());
  auto local_ip = listener.local_addr().unwrap().ip();
  EXPECT_TRUE(local_ip.is_ipv4());
  EXPECT_EQ(local_ip.as_ipv4(), Ipv4Addr::localhost());

  auto accepted  = listener.accept();
  auto connected = TcpStream::connect(listener.local_addr().unwrap()).await();
  ASSERT_TRUE(connected.is_ok());
  auto peer = accepted.await();
  ASSERT_TRUE(peer.first.is_open());
  ASSERT_EQ(connected.unwrap().write("v4-addr", 7).await(), 7);
  char buf[7] = {};
  ASSERT_EQ(peer.first.read(buf, sizeof(buf)).await(), 7);
  EXPECT_EQ(std::memcmp(buf, "v4-addr", 7), 0);
}

TEST(TcpListenerTest, BindSocketAddrRejectsIpv6) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           target = SocketAddr::from(SocketAddrV6::from(Ipv6Addr::localhost(), 0, 0, 0));
  auto           result = TcpListener::bind(target).await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);
}

TEST(TcpListenerTest, SequentialAccept) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto listener_r = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(listener_r.is_ok());
  TcpListener listener = std::move(listener_r).unwrap();
  ASSERT_TRUE(listener.is_open());

  int accept_count = 0;

  // First accept + connect
  auto p1 = listener.accept().then([&accept_count](Accepted) { accept_count++; });
  auto c1 = TcpStream::connect(listener.local_addr().unwrap());
  c1.discard().await();
  p1.await();
  ASSERT_EQ(accept_count, 1);

  // Second accept + connect
  auto p2 = listener.accept().then([&accept_count](Accepted) { accept_count++; });
  auto c2 = TcpStream::connect(listener.local_addr().unwrap());
  c2.discard().await();
  p2.await();
  EXPECT_EQ(accept_count, 2);
}

TEST(TcpConnTest, SubmissionWithoutLoopReturnsAnError) {
  ASSERT_EQ(xEventLoopCurrent(), nullptr);
  auto result = TcpStream::connect("127.0.0.1:1").await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().raw_xerrno(), xErrno_InvalidContext);

  auto invalid = TcpStream::connect("").await();
  ASSERT_TRUE(invalid.is_err());
  EXPECT_EQ(invalid.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);
}

TEST(TcpListenerTest, MovesKeepTheFirstAcceptAndPreserveTheHostnamePort) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           port = get_free_port();
  ASSERT_GT(port, 0);
  char address[32];
  std::snprintf(address, sizeof(address), "localhost:%u", static_cast<unsigned>(port));
  auto bound = TcpListener::bind(address).await();
  ASSERT_TRUE(bound.is_ok());
  auto listener = std::move(bound).unwrap();
  EXPECT_EQ(listener.local_addr().unwrap().port(), port);

  auto        first = listener.accept();
  TcpListener moved(std::move(listener));
  EXPECT_FALSE(listener.is_open());
  EXPECT_THROW(moved.accept().await(), std::logic_error);
  auto client = TcpStream::connect(address).await();
  ASSERT_TRUE(client.is_ok());
  EXPECT_TRUE(first.await().first.is_open());
}

TEST(TcpListenerTest, ConcurrentAcceptRejectsSecondWithoutReplacingFirst) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           bound = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(bound.is_ok());
  auto listener = std::move(bound).unwrap();

  auto first  = listener.accept();
  auto second = listener.accept();
  EXPECT_THROW(second.await(), std::logic_error);

  auto client = TcpStream::connect(listener.local_addr().unwrap()).await();
  ASSERT_TRUE(client.is_ok());
  auto accepted = first.await();
  EXPECT_TRUE(accepted.first.is_open());
}

TEST(TcpListenerTest, DroppedAcceptCanBeReplacedAndDestructionCancelsTheReplacement) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           bound = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(bound.is_ok());
  auto listener  = std::move(bound).unwrap();
  auto old       = listener.accept();
  old            = {};
  auto waiting   = listener.accept();
  auto connected = TcpStream::connect(listener.local_addr().unwrap()).await();
  ASSERT_TRUE(connected.is_ok());
  auto accepted = waiting.await();
  EXPECT_TRUE(accepted.first.is_open());

  auto cancelled = listener.accept();
  listener       = TcpListener();
  EXPECT_THROW(cancelled.await(), xpp::TaskCancelled);
}

TEST(TcpListenerTest, DroppingAcceptLeavesTheNextConnectionInTheBacklog) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           listener  = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto           cancelled = listener.accept();
  cancelled                = {};
  auto client              = TcpStream::connect(listener.local_addr().unwrap()).await().unwrap();
  loop.run(xpp::RunMode::NoWait);
  auto accepted = xpp::race(listener.accept(), xpp::after(2000).then([] {
                    return std::make_pair(TcpStream(), SocketAddr::unspecified());
                  }))
                    .await();
  ASSERT_TRUE(accepted.first.is_open());
  EXPECT_EQ(accepted.second.port(), client.local_addr().unwrap().port());
}

TEST(TcpConnTest, LoopShutdownCancelsPendingConnectAndAccept) {
  TcpListener                              listener;
  xpp::Promise<Accepted>                   accepted;
  xpp::Promise<xpp::io::Result<TcpStream>> connected;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto           bound = TcpListener::bind("127.0.0.1:0").await();
    ASSERT_TRUE(bound.is_ok());
    listener  = std::move(bound).unwrap();
    accepted  = listener.accept();
    connected = TcpStream::connect(listener.local_addr().unwrap());
  }
  EXPECT_FALSE(listener.is_open());
  EXPECT_THROW(accepted.await(), xpp::TaskCancelled);
  EXPECT_THROW(connected.await(), xpp::TaskCancelled);
}
