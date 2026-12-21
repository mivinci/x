/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * evil_server_test.cpp — Tests for xpp::http::test::EvilServer (Layer 2).
 */

#include <cstring>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/http/client.h>
#include <xpp/http/test/evil_server.h>
#include <xpp/http/test/server.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/promise_combinators.h>

namespace xpp {
namespace http {
namespace {

net::TcpStream connect_peer(uint16_t port) {
  auto addr = net::SocketAddrV4::from(net::Ipv4Addr::localhost(), port);
  return net::TcpStream::connect(net::SocketAddr::from(addr)).await().unwrap();
}

TEST(EvilServerTest, DeclaredBodyTruncatedMidTransfer) {
  EventLoop loop;
  WaitScope scope(loop);

  // Declare 1MB, send only 64KB then hard-close. The client must surface
  // this as a body-read error, not a silent truncated EOF.
  test::EvilSpec spec;
  spec.body      = test::payload_of(1024 * 1024, 'z');
  spec.send_only = 64 * 1024;
  test::EvilServer evil(spec);
  EXPECT_GT(evil.port(), 0);

  auto client_r = Client::builder().build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();

  auto r = client.get(test::url_for(evil.port())).await();
  ASSERT_TRUE(r.is_ok()) << "send should succeed (headers arrived)";

  auto body = r.unwrap().bytes().await();
  ASSERT_TRUE(body.is_err()) << "truncated transfer must not look like clean EOF";
}

TEST(EvilServerTest, MovesKeepConnectionsAndReleaseThePreviousListener) {
  EventLoop      loop;
  WaitScope      scope(loop);
  test::EvilSpec spec;
  spec.body      = Bytes::from("hello");
  spec.send_only = 3;
  test::EvilServer source(spec);
  test::EvilServer target(spec);
  const auto       port     = source.port();
  auto             peer     = connect_peer(port);
  auto             old      = connect_peer(target.port());
  const char       prefix[] = "GET / HTTP/1.1\r\nHost: localhost\r\n";
  ASSERT_TRUE(io::write_all(peer, prefix, sizeof(prefix) - 1).await().is_ok());
  ASSERT_TRUE(io::write_all(old, prefix, sizeof(prefix) - 1).await().is_ok());
  char byte;
  // Drive both connections through accept with the request still incomplete.
  ASSERT_FALSE(timeout(5, peer.read(&byte, 1)).await());
  {
    test::EvilServer moved(std::move(source));
    EXPECT_EQ(source.port(), 0);
    target = std::move(moved);
    EXPECT_EQ(moved.port(), 0);
  }
  EXPECT_EQ(target.port(), port);
  auto closed = timeout(2000, old.read(&byte, 1)).await();
  ASSERT_TRUE(closed);
  EXPECT_TRUE(closed.unwrap().is_err() || *closed.unwrap() == 0);

  ASSERT_TRUE(io::write_all(peer, "\r\n", 2).await().is_ok());
  const char expected[] = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhel";
  char       received[sizeof(expected) - 1];
  auto       read = timeout(2000, io::read_exact(peer, received, sizeof(received))).await();
  ASSERT_TRUE(read && read.unwrap().is_ok());
  EXPECT_EQ(std::memcmp(received, expected, sizeof(received)), 0);
  EXPECT_EQ(peer.read(&byte, 1).await().unwrap(), 0);

  auto client = Client::builder().build().unwrap();
  auto next   = client.get(test::url_for(target.port())).await();
  ASSERT_TRUE(next.is_ok());
  EXPECT_TRUE(next.unwrap().bytes().await().is_err());
  target.close();
  target.close();
  EXPECT_EQ(target.port(), 0);
}

TEST(EvilServerTest, LoopShutdownRetiresAnIdleConnectionBeforeTheFixture) {
  test::EvilServer server;
  {
    EventLoop loop;
    WaitScope scope(loop);
    server    = test::EvilServer(test::EvilSpec{});
    auto peer = connect_peer(server.port());
    char byte;
    ASSERT_FALSE(timeout(5, peer.read(&byte, 1)).await());
  }
  EXPECT_EQ(server.port(), 0);
  server.close();
}

} // namespace
} // namespace http
} // namespace xpp
