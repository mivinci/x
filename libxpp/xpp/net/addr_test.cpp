/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * addr_test.cpp — Tests for xpp::net address types.
 */

#include "addr.h"

#include <gtest/gtest.h>
#include <xpp/span.h>
#include <xpp/string.h>

using xpp::net::IpAddr;
using xpp::net::Ipv4Addr;
using xpp::net::Ipv6Addr;
using xpp::net::SocketAddr;
using xpp::net::SocketAddrV4;
using xpp::net::SocketAddrV6;

TEST(AddrTest, ParsesTheEntireStringAndRejectsIncompletePorts) {
  auto v4 = xpp::String::from_utf8("255.255.255.255").unwrap();
  auto v6 = xpp::String::from_utf8("2001:db8::1").unwrap();
  EXPECT_TRUE(Ipv4Addr::parse(v4).is_ok());
  EXPECT_TRUE(Ipv6Addr::parse(v6).is_ok());
  EXPECT_TRUE(IpAddr::parse(v6).is_ok());
  EXPECT_TRUE(Ipv4Addr::parse("255.255.255.2550").is_err());
  EXPECT_TRUE(Ipv6Addr::parse(nullptr).is_err());
  EXPECT_TRUE(SocketAddr::parse(nullptr).is_err());
  auto socket = xpp::String::from_utf8("[::1]:65535").unwrap();
  EXPECT_EQ(SocketAddrV6::parse(socket).unwrap().port(), 65535);
  EXPECT_EQ(SocketAddr::parse(socket).unwrap().port(), 65535);
  auto local = xpp::String::from_utf8("127.0.0.1:0").unwrap();
  EXPECT_EQ(SocketAddrV4::parse(local).unwrap().port(), 0);
  for (auto text : {"127.0.0.1: 1", "[::1]:+2", "[::1]:", "127.0.0.1:65536"})
    EXPECT_TRUE(SocketAddr::parse(text).is_err());
  EXPECT_EQ(SocketAddr::parse("127.0.0.1:00080").unwrap().port(), 80);
  EXPECT_TRUE(SocketAddr::parse("127.0.0.1:000080").is_err());
  const char port[] = "[::1]:4\0x";
  EXPECT_TRUE(SocketAddr::parse(xpp::String::from_utf8(port, sizeof(port) - 1).unwrap()).is_err());
  const char ip[] = "127.0.0.1\0x";
  EXPECT_TRUE(IpAddr::parse(xpp::Span<const char>(ip, sizeof(ip) - 1)).is_err());
  EXPECT_TRUE(Ipv4Addr::parse(xpp::Str::from_utf8(ip, sizeof(ip) - 1).unwrap()).is_err());
}

TEST(AddrTest, ParsesBorrowedSlicesAndFormatsOwnedText) {
  auto v4 = xpp::Str::from_utf8("255.255.255.255:65535/extra").unwrap();
  auto ip = v4.substr(0, sizeof("255.255.255.255") - 1);
  EXPECT_EQ(Ipv4Addr::parse(ip).unwrap(), Ipv4Addr::broadcast());
  EXPECT_EQ(IpAddr::parse(ip).unwrap().to_string(), "255.255.255.255");
  auto socket = SocketAddrV4::parse(v4.substr(0, sizeof("255.255.255.255:65535") - 1));
  ASSERT_TRUE(socket.is_ok());
  xpp::String text = socket.unwrap().to_string();
  EXPECT_EQ(text, "255.255.255.255:65535");
  EXPECT_EQ(SocketAddr::parse(text.as_str()).unwrap().as_v4(), socket.unwrap());

  auto v6       = xpp::Str::from_utf8("[ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff]:65535/").unwrap();
  auto host     = v6.substr(1, sizeof("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff") - 1);
  auto endpoint = v6.substr(0, v6.len() - 1);
  auto parsed   = SocketAddrV6::parse(endpoint);
  ASSERT_TRUE(parsed.is_ok());
  EXPECT_EQ(Ipv6Addr::parse(host).unwrap(), parsed->ip());
  xpp::String formatted = SocketAddr::from(parsed.unwrap()).to_string();
  EXPECT_EQ(formatted.as_str(), endpoint);
}

/* ── Ipv4Addr ──────────────────────────────────────────────────────── */

TEST(AddrTest, Ipv4FromOctets) {
  auto addr = Ipv4Addr::from(127, 0, 0, 1);
  EXPECT_TRUE(addr.is_loopback());
  EXPECT_EQ(addr.to_string(), "127.0.0.1");
}

TEST(AddrTest, Ipv4Parse) {
  auto r = Ipv4Addr::parse("192.168.1.1");
  ASSERT_TRUE(r.is_ok());
  EXPECT_EQ(r.unwrap().to_string(), "192.168.1.1");
  EXPECT_TRUE(r.unwrap().is_private());
}

TEST(AddrTest, Ipv4ParseInvalid) {
  EXPECT_TRUE(Ipv4Addr::parse("256.1.1.1").is_err());
  EXPECT_TRUE(Ipv4Addr::parse("not an ip").is_err());
  EXPECT_TRUE(Ipv4Addr::parse("").is_err());
}

TEST(AddrTest, Ipv4Properties) {
  EXPECT_TRUE(Ipv4Addr::localhost().is_loopback());
  EXPECT_TRUE(Ipv4Addr::unspecified().is_unspecified());
  EXPECT_TRUE(Ipv4Addr::broadcast().is_broadcast());
  EXPECT_TRUE(Ipv4Addr::from(224, 0, 0, 1).is_multicast());
  EXPECT_TRUE(Ipv4Addr::from(169, 254, 1, 1).is_link_local());
  EXPECT_TRUE(Ipv4Addr::from(10, 0, 0, 1).is_private());
  EXPECT_TRUE(Ipv4Addr::from(172, 16, 0, 1).is_private());
  EXPECT_TRUE(Ipv4Addr::from(192, 168, 0, 1).is_private());
}

TEST(AddrTest, Ipv4Octets) {
  auto addr = Ipv4Addr::from(1, 2, 3, 4);
  auto o    = addr.octets();
  EXPECT_EQ(o.data[0], 1);
  EXPECT_EQ(o.data[1], 2);
  EXPECT_EQ(o.data[2], 3);
  EXPECT_EQ(o.data[3], 4);
  EXPECT_EQ(addr[0], 1);
  EXPECT_EQ(addr[3], 4);
}

TEST(AddrTest, Ipv4ToIpv6Mapped) {
  auto v4 = Ipv4Addr::from(192, 168, 1, 1);
  auto v6 = v4.to_ipv6_mapped();
  EXPECT_TRUE(v6.is_ipv4_mapped());
  auto back = v6.to_ipv4();
  ASSERT_TRUE(back.is_some());
  EXPECT_EQ(back.unwrap(), v4);
}

/* ── Ipv6Addr ──────────────────────────────────────────────────────── */

TEST(AddrTest, Ipv6FromSegments) {
  auto addr = Ipv6Addr::from(0x2001, 0x0db8, 0, 0, 0, 0, 0, 1);
  auto segs = addr.segments();
  EXPECT_EQ(segs.data[0], 0x2001);
  EXPECT_EQ(segs.data[1], 0x0db8);
  EXPECT_EQ(segs.data[7], 1);
}

TEST(AddrTest, Ipv6Parse) {
  auto r = Ipv6Addr::parse("::1");
  ASSERT_TRUE(r.is_ok());
  EXPECT_TRUE(r.unwrap().is_loopback());
  EXPECT_EQ(r.unwrap().to_string(), "::1");
}

TEST(AddrTest, Ipv6ParseFull) {
  auto r = Ipv6Addr::parse("2001:db8::1");
  ASSERT_TRUE(r.is_ok());
  EXPECT_EQ(r.unwrap().to_string(), "2001:db8::1");
}

TEST(AddrTest, FormatsAddressesIntoStackStorage) {
  xpp::net::_::IpText v4;
  EXPECT_STREQ(xpp::net::_::format_ip(v4, IpAddr::from(Ipv4Addr::from(192, 0, 2, 1))), "192.0.2.1");
  xpp::net::_::IpText v6;
  EXPECT_STREQ(
    xpp::net::_::format_ip(v6, IpAddr::from(Ipv6Addr::from(0x2001, 0xdb8, 0, 0, 0, 0, 0, 1))),
    "2001:db8::1");
}

TEST(AddrTest, Ipv6ParseInvalid) {
  EXPECT_TRUE(Ipv6Addr::parse("not an ip").is_err());
  EXPECT_TRUE(Ipv6Addr::parse("").is_err());
}

TEST(AddrTest, Ipv6Properties) {
  EXPECT_TRUE(Ipv6Addr::localhost().is_loopback());
  EXPECT_TRUE(Ipv6Addr::unspecified().is_unspecified());
  EXPECT_TRUE(Ipv6Addr::from(0xFF00, 0, 0, 0, 0, 0, 0, 0).is_multicast());
}

/* ── IpAddr ────────────────────────────────────────────────────────── */

TEST(AddrTest, IpAddrFromV4) {
  auto addr = IpAddr::from(Ipv4Addr::localhost());
  EXPECT_TRUE(addr.is_ipv4());
  EXPECT_FALSE(addr.is_ipv6());
  EXPECT_EQ(addr.to_string(), "127.0.0.1");
}

TEST(AddrTest, IpAddrFromV6) {
  auto addr = IpAddr::from(Ipv6Addr::localhost());
  EXPECT_TRUE(addr.is_ipv6());
  EXPECT_FALSE(addr.is_ipv4());
  EXPECT_EQ(addr.to_string(), "::1");
}

TEST(AddrTest, IpAddrParse) {
  auto v4 = IpAddr::parse("10.0.0.1");
  ASSERT_TRUE(v4.is_ok());
  EXPECT_TRUE(v4.unwrap().is_ipv4());

  auto v6 = IpAddr::parse("::1");
  ASSERT_TRUE(v6.is_ok());
  EXPECT_TRUE(v6.unwrap().is_ipv6());
}

/* ── SocketAddrV4 ──────────────────────────────────────────────────── */

TEST(AddrTest, SocketAddrV4Parse) {
  auto r = SocketAddrV4::parse("127.0.0.1:8080");
  ASSERT_TRUE(r.is_ok());
  auto sa = r.unwrap();
  EXPECT_EQ(sa.ip(), Ipv4Addr::localhost());
  EXPECT_EQ(sa.port(), 8080);
  EXPECT_EQ(sa.to_string(), "127.0.0.1:8080");
}

TEST(AddrTest, SocketAddrV4ParseInvalid) {
  EXPECT_TRUE(SocketAddrV4::parse("no port").is_err());
  EXPECT_TRUE(SocketAddrV4::parse("1.2.3.4:99999").is_err());
  EXPECT_TRUE(SocketAddrV4::parse("1.2.3.4:").is_err());
}

/* ── SocketAddrV6 ──────────────────────────────────────────────────── */

TEST(AddrTest, SocketAddrV6Parse) {
  auto r = SocketAddrV6::parse("[::1]:443");
  ASSERT_TRUE(r.is_ok());
  auto sa = r.unwrap();
  EXPECT_EQ(sa.ip(), Ipv6Addr::localhost());
  EXPECT_EQ(sa.port(), 443);
  EXPECT_EQ(sa.to_string(), "[::1]:443");
}

TEST(AddrTest, SocketAddrV6ParseInvalid) {
  EXPECT_TRUE(SocketAddrV6::parse("::1:443").is_err());
  EXPECT_TRUE(SocketAddrV6::parse("[::1").is_err());
  EXPECT_TRUE(SocketAddrV6::parse("[::1]:99999").is_err());
}

/* ── SocketAddr ────────────────────────────────────────────────────── */

TEST(AddrTest, SocketAddrParseV4) {
  auto r = SocketAddr::parse("0.0.0.0:80");
  ASSERT_TRUE(r.is_ok());
  EXPECT_TRUE(r.unwrap().is_ipv4());
  EXPECT_EQ(r.unwrap().port(), 80);
}

TEST(AddrTest, SocketAddrParseV6) {
  auto r = SocketAddr::parse("[::]:443");
  ASSERT_TRUE(r.is_ok());
  EXPECT_TRUE(r.unwrap().is_ipv6());
  EXPECT_EQ(r.unwrap().port(), 443);
}

TEST(AddrTest, SocketAddrUnspecified) {
  auto sa = SocketAddr::unspecified();
  EXPECT_TRUE(sa.is_ipv4());
  EXPECT_EQ(sa.port(), 0);
}

/* ── sockaddr interop ──────────────────────────────────────────────── */

TEST(AddrTest, SockaddrRoundtripV4) {
  auto sa = SocketAddr::from(SocketAddrV4::from(Ipv4Addr::from(1, 2, 3, 4), 5678));

  struct sockaddr_storage ss;
  socklen_t               len;
  sa.to_sockaddr(&ss, &len);
  ASSERT_EQ(len, sizeof(struct sockaddr_in));

  auto back = SocketAddr::from_sockaddr(reinterpret_cast<struct sockaddr *>(&ss), len);
  ASSERT_TRUE(back.is_some());
  EXPECT_EQ(back.unwrap(), sa);
}

TEST(AddrTest, SockaddrRoundtripV6) {
  auto sa = SocketAddr::from(
    SocketAddrV6::from(Ipv6Addr::from(0x2001, 0xdb8, 0, 0, 0, 0, 0, 1), 443, 0, 0));

  struct sockaddr_storage ss;
  socklen_t               len;
  sa.to_sockaddr(&ss, &len);
  ASSERT_EQ(len, sizeof(struct sockaddr_in6));

  auto back = SocketAddr::from_sockaddr(reinterpret_cast<struct sockaddr *>(&ss), len);
  ASSERT_TRUE(back.is_some());
  EXPECT_EQ(back.unwrap(), sa);
}
