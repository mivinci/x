/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * dns_test.cpp — Tests for xpp::net::lookup_host.
 */

#include "dns.h"

#include <cstdio>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/c_string.h>
#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/io/error.h>
#include <xpp/net/addr.h>
#include <xpp/net/tcp.h>
#include <xpp/net/udp.h>
#include <xpp/promise.h>
#include <xpp/promise/error.h>
#include <xpp/vec.h>

#include <x/base/event.h>

using xpp::net::lookup_host;
using Lookup = xpp::io::Result<xpp::Vec<xpp::net::SocketAddr>>;

TEST(DnsResolveTest, InvalidSubmissionSettlesImmediately) {
  ASSERT_EQ(xEventLoopCurrent(), nullptr);
  auto missing_loop = lookup_host("localhost").await();
  ASSERT_TRUE(missing_loop.is_err());
  EXPECT_EQ(missing_loop.unwrap_err().raw_xerrno(), xErrno_InvalidContext);
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  EXPECT_EQ(lookup_host(nullptr).await().unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);
  EXPECT_EQ(lookup_host("").await().unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);
}

TEST(DnsResolveTest, LoopShutdownCancelsOutstandingLookup) {
  xpp::Promise<Lookup> pending;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    pending = lookup_host("127.0.0.1");
  }
  xpp::EventLoop other;
  xpp::WaitScope scope(other);
#if XPP_HAS_EXCEPTIONS
  EXPECT_THROW(pending.await(), xpp::TaskCancelled);
#else
  auto result = std::move(pending).into_result().await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), xpp::AsyncError::Cancelled);
#endif
}

TEST(DnsResolveTest, DropOnAnotherLoopBeforeDispatch) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           pending = lookup_host("127.0.0.1");
  std::thread    drop(
    [](xpp::Promise<Lookup> p) {
      xpp::EventLoop other;
      xpp::WaitScope binding(other);
      p = {};
    },
    std::move(pending));
  drop.join();
  loop.run();
  auto result = lookup_host("127.0.0.1").await();
  ASSERT_TRUE(result.is_ok());
  EXPECT_FALSE(result.unwrap().empty());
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

TEST(DnsResolveTest, HostPortOwnsTheOriginalHostnameBytes) {
  char address[] = "raw\xff:80";
  auto parsed    = xpp::net::parse_host_port(address);
  ASSERT_TRUE(parsed.is_ok());
  address[0] = 'x';

  const xpp::CString &host = parsed->first;
  EXPECT_STREQ(host.c_str(), "raw\xff");
  EXPECT_EQ(host.len(), 4u);
  EXPECT_FALSE(host.to_str());
  EXPECT_EQ(parsed->second, 80);
}

TEST(DnsResolveTest, LookupCopiesTheHostnameBeforeTheOwnerIsDropped) {
  xpp::EventLoop       loop;
  xpp::WaitScope       scope(loop);
  xpp::Promise<Lookup> pending;
  {
    auto parsed = xpp::net::parse_host_port("127.0.0.1:80");
    ASSERT_TRUE(parsed.is_ok());
    pending = lookup_host(parsed->first.c_str());
  }
  auto result = pending.await();
  ASSERT_TRUE(result.is_ok());
  ASSERT_FALSE(result->empty());
  EXPECT_EQ((*result)[0].ip().to_string(), "127.0.0.1");
}

TEST(DnsResolveTest, ResolveLocalhost) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto result = lookup_host("localhost").await();
  ASSERT_TRUE(result.is_ok());
  ASSERT_FALSE(result.unwrap().empty());
  for (const auto &addr : result.unwrap())
    EXPECT_EQ(addr.port(), 0);
}

TEST(DnsResolveTest, ResolveInvalidPreservesResolverError) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  // Keep the resolver error deterministic even with a wildcard DNS service.
  constexpr char name[] = "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
                          "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx.invalid";
  auto           result = lookup_host(name).await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), xpp::io::ErrorKind::HostNotFound);
  EXPECT_NE(result.unwrap_err().raw_xerrno(), xErrno_Ok);
  EXPECT_EQ(result.unwrap_err().raw_os_error(), 0);

  char address[sizeof(name) + 2];
  std::snprintf(address, sizeof(address), "%s:0", name);
  auto tcp = xpp::net::TcpListener::bind(address).await();
  auto udp = xpp::net::UdpSocket::bind(address).await();
  ASSERT_TRUE(tcp.is_err());
  ASSERT_TRUE(udp.is_err());
  EXPECT_EQ(tcp.unwrap_err(), result.unwrap_err());
  EXPECT_EQ(udp.unwrap_err(), result.unwrap_err());
}
