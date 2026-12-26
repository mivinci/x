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

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/net/addr.h>
#include <xpp/net/tcp.h>
#include <xpp/net/test_helpers.h>
#include <xpp/pair.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
#include <xpp/tuple.h>

#include <x/base/event.h>

using xpp::net::Ipv4Addr;
using xpp::net::Ipv6Addr;
using xpp::net::SocketAddr;
using xpp::net::SocketAddrV4;
using xpp::net::SocketAddrV6;
using xpp::net::TcpListener;
using xpp::net::TcpStream;

using Accepted = xpp::io::Result<xpp::Pair<TcpStream, SocketAddr>>;

/* ── TcpStream ──────────────────────────────────────────────────────── */

TEST(TcpConnTest, ConnectFailure) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  // A bound but idle socket can time out on macOS. Close a listener first.
  auto listener = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(listener.is_ok());
  auto addr   = listener->local_addr().unwrap();
  *listener   = TcpListener{};
  auto result = TcpStream::connect(addr).await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), xpp::io::ErrorKind::ConnectionRefused);
  EXPECT_EQ(result.unwrap_err().raw_os_error(), ECONNREFUSED);
}

TEST(TcpListenerTest, DuplicateBindPreservesOsError) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           first = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(first.is_ok());
  auto second = TcpListener::bind(first->local_addr().unwrap()).await();
  ASSERT_TRUE(second.is_err());
  EXPECT_EQ(second.unwrap_err().kind(), xpp::io::ErrorKind::AddrInUse);
  EXPECT_EQ(second.unwrap_err().raw_os_error(), EADDRINUSE);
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
  ASSERT_TRUE(xpp::get<0>(peers).is_ok());
  ASSERT_TRUE(xpp::get<1>(peers).is_ok());
  auto server_conn = std::move(xpp::get<0>(peers).unwrap().first);
  auto client_conn = std::move(xpp::get<1>(peers)).unwrap();
  ASSERT_TRUE(server_conn.is_open());
  ASSERT_TRUE(client_conn.is_open());

  char        client_buf[64];
  char        server_buf[64];
  const char *msg = "hello";

  // Client send
  auto sent = client_conn.write(msg, 5).await();
  ASSERT_TRUE(sent.is_ok());
  EXPECT_EQ(sent.unwrap(), 5u);

  // Server recv
  auto recvd = server_conn.read(server_buf, sizeof(server_buf)).await();
  ASSERT_TRUE(recvd.is_ok());
  ASSERT_EQ(recvd.unwrap(), 5u);
  EXPECT_EQ(std::memcmp(server_buf, msg, 5), 0);

  // Server echo back
  auto echoed = server_conn.write(server_buf, recvd.unwrap()).await();
  ASSERT_TRUE(echoed.is_ok());
  EXPECT_EQ(echoed.unwrap(), 5u);

  // Client recv echo
  auto echoed_recvd = client_conn.read(client_buf, sizeof(client_buf)).await();
  ASSERT_TRUE(echoed_recvd.is_ok());
  ASSERT_EQ(echoed_recvd.unwrap(), 5u);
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
  auto server  = accepted.await().unwrap();
  char byte    = 0;
  auto pending = server.first.read(&byte, 1);
  EXPECT_EQ(client.write("a", 1).await().unwrap(), 1u);
  ASSERT_EQ(pending.await().unwrap(), 1u);
  EXPECT_EQ(byte, 'a');
  auto reply = client.read(&byte, 1);
  EXPECT_EQ(server.first.write("b", 1).await().unwrap(), 1u);
  ASSERT_EQ(reply.await().unwrap(), 1u);
  EXPECT_EQ(byte, 'b');
}

TEST(TcpConnTest, MovedConnectionKeepsPendingPeekAndCancelsReadOnLoopShutdown) {
  TcpStream                             server;
  TcpStream                             client;
  xpp::Promise<xpp::io::Result<size_t>> pending;
  char                                  byte = 0;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto           listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
    auto           accepted = listener.accept();
    client                  = TcpStream::connect(listener.local_addr().unwrap()).await().unwrap();
    auto peer               = accepted.await().unwrap();
    auto peek               = peer.first.peek(&byte, 1);
    server                  = std::move(peer.first);
    EXPECT_FALSE(peer.first.is_open());
    ASSERT_EQ(client.try_write("p", 1), 1);
    ASSERT_EQ(peek.await().unwrap(), 1u);
    EXPECT_EQ(byte, 'p');
    ASSERT_EQ(server.try_read(&byte, 1), 1);
    pending = server.read(&byte, 1);
  }
  EXPECT_FALSE(server.is_open());
  EXPECT_FALSE(client.is_open());
  EXPECT_THROW(pending.await(), xpp::TaskCancelled);
  errno      = EAGAIN;
  auto count = server.try_read(&byte, 1);
  EXPECT_EQ(errno, EBADF);
  EXPECT_EQ(count, -1);
  EXPECT_EQ(client.write("z", 1).await().unwrap_err().raw_os_error(), EBADF);
}

TEST(TcpConnTest, CloseAfterReadinessFailsTheTransferWithoutRetrying) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto           incoming = listener.accept();
  auto           client   = TcpStream::connect(listener.local_addr().unwrap()).await().unwrap();
  auto           server   = incoming.await().unwrap().first;
  char           byte     = 0;
  auto           pending  = server.read(&byte, 1);
  ASSERT_EQ(client.try_write("x", 1), 1);
  loop.run(xpp::RunMode::NoWait);
  server.close();
  EXPECT_EQ(pending.await().unwrap_err().raw_os_error(), EBADF);
  EXPECT_EQ(byte, 0);
  EXPECT_EQ(server.peek(&byte, 1).await().unwrap_err().raw_os_error(), EBADF);
  EXPECT_TRUE(server.readable().await().is_ok());
  EXPECT_TRUE(server.writable().await().is_ok());
}

TEST(TcpConnTest, PeerAndLocalAddr) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto listener_r = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(listener_r.is_ok());
  TcpListener listener = std::move(listener_r).unwrap();
  ASSERT_TRUE(listener.is_open());

  xpp::Option<SocketAddr> server_peer;
  auto                    accept_p = listener.accept().then([&server_peer](Accepted result) {
    ASSERT_TRUE(result.is_ok());
    server_peer = result.unwrap().second;
  });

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
  ASSERT_EQ(client.write("ipv6", 4).await().unwrap(), 4u);
  char buf[4] = {};
  ASSERT_EQ(::recv(peer, buf, sizeof(buf), 0), 4);
  EXPECT_EQ(std::memcmp(buf, "ipv6", 4), 0);
  ::close(peer);
  ::close(fd);
}

/* ── TcpListener ──────────────────────────────────────────────────── */

TEST(TcpListenerTest, ClosedAcceptReturnsBadDescriptorAndWrongLoopIsALogicError) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           original = TcpListener::bind("127.0.0.1:0").await().unwrap();
  TcpListener    listener(std::move(original));
  auto           closed = original.accept().await();
  ASSERT_TRUE(closed.is_err());
  EXPECT_EQ(closed.unwrap_err().raw_os_error(), EBADF);
  xpp::EventLoop other;
  xpp::WaitScope nested(other);
  EXPECT_THROW(listener.accept().await(), std::logic_error);
}

TEST(TcpListenerTest, BindAndAccept) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto listener_r = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(listener_r.is_ok());
  TcpListener listener = std::move(listener_r).unwrap();
  ASSERT_TRUE(listener.is_open());

  bool accepted = false;
  auto accept_p = listener.accept().then([&accepted](Accepted result) {
    ASSERT_TRUE(result.is_ok());
    accepted = result.unwrap().first.is_open();
  });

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
  auto peer = accepted.await().unwrap();
  ASSERT_TRUE(peer.first.is_open());
  ASSERT_EQ(connected.unwrap().write("v4-addr", 7).await().unwrap(), 7u);
  char buf[7] = {};
  ASSERT_EQ(peer.first.read(buf, sizeof(buf)).await().unwrap(), 7u);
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
  auto count_accept = [&accept_count](Accepted result) {
    ASSERT_TRUE(result.is_ok());
    ++accept_count;
  };
  auto p1 = listener.accept().then(count_accept);
  auto c1 = TcpStream::connect(listener.local_addr().unwrap());
  c1.discard().await();
  p1.await();
  ASSERT_EQ(accept_count, 1);

  // Second accept + connect
  auto p2 = listener.accept().then(count_accept);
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
  EXPECT_TRUE(first.await().unwrap().first.is_open());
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
  ASSERT_TRUE(accepted.is_ok());
  EXPECT_TRUE(accepted.unwrap().first.is_open());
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
  ASSERT_TRUE(accepted.is_ok());
  EXPECT_TRUE(accepted.unwrap().first.is_open());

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
                    return Accepted(xpp::err, xpp::io::Error(xpp::io::ErrorKind::TimedOut));
                  }))
                    .await();
  ASSERT_TRUE(accepted.is_ok());
  ASSERT_TRUE(accepted.unwrap().first.is_open());
  EXPECT_EQ(accepted.unwrap().second.port(), client.local_addr().unwrap().port());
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
