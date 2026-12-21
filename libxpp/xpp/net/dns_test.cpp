/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * dns_test.cpp — Tests for xpp::net::lookup_host.
 */

#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/net/dns.h>
#include <xpp/promise.h>

#include <x/base/event.h>

using xpp::net::lookup_host;

TEST(DnsResolveTest, InvalidSubmissionSettlesImmediately) {
  EXPECT_TRUE(lookup_host("localhost").await().empty());
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  EXPECT_TRUE(lookup_host(nullptr).await().empty());
  EXPECT_TRUE(lookup_host("").await().empty());
}

TEST(DnsResolveTest, LoopShutdownSettlesOutstandingLookup) {
  xpp::Promise<xpp::Vec<xpp::net::SocketAddr>> pending;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    pending = lookup_host("127.0.0.1");
  }
  xpp::EventLoop other;
  xpp::WaitScope scope(other);
  EXPECT_TRUE(pending.await().empty());
}

TEST(DnsResolveTest, DropOnAnotherLoopBeforeDispatch) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           pending = lookup_host("127.0.0.1");
  std::thread    drop(
    [](xpp::Promise<xpp::Vec<xpp::net::SocketAddr>> p) {
      xpp::EventLoop other;
      xpp::WaitScope binding(other);
      p = {};
    },
    std::move(pending));
  drop.join();
  loop.run();
  EXPECT_FALSE(lookup_host("127.0.0.1").await().empty());
}

TEST(DnsResolveTest, RequiresHostAndDecimalPort) {
  for (auto *addr : {":80", "localhost:", "localhost: 2", "localhost:+1", "host:65536"})
    EXPECT_TRUE(xpp::net::parse_host_port(addr).is_err());
  EXPECT_EQ(xpp::net::parse_host_port("host:00080").unwrap().second, 80);
  EXPECT_EQ(xpp::net::parse_host_port("host:00000080").unwrap().second, 80);
  EXPECT_EQ(xpp::net::parse_host_port("host:00000").unwrap().second, 0);
  EXPECT_TRUE(xpp::net::parse_host_port("host:0000065536").is_err());
  EXPECT_EQ(xpp::net::parse_host_port("host:65535").unwrap().second, 65535);
  EXPECT_EQ(xpp::net::parse_host_port("host:0").unwrap().second, 0);
}

TEST(DnsResolveTest, ResolveLocalhost) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto addrs = lookup_host("localhost").await();
  EXPECT_FALSE(addrs.empty());
}

TEST(DnsResolveTest, ResolveInvalidReturnsEmpty) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  // Keep the resolver error deterministic even with a wildcard DNS service.
  constexpr char name[] = "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
                          "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx.invalid";
  auto           addrs  = lookup_host(name).await();
  EXPECT_TRUE(addrs.empty());
}
