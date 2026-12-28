/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#if X_SIMULATION

#include <cstdint>
#include <cstdio>
#include <cstring>

#include <gtest/gtest.h>

#include <x/base/event.h>
#include <x/dns/dns.h>
#include <x/sim/network.h>
#include <x/sim/simulation.h>

namespace {

TEST(DnsSimulation, CacheExpiryDuringPacketLoss) {
  static const uint8_t ip[] = {192, 0, 2, 7};
  xSim                 sim  = xSimCreate(42);
  ASSERT_NE(sim, nullptr);
  xSimNode ns  = xSimAddNode(sim, "ns", 1);
  xSimNode app = xSimAddNode(sim, "app", 1);
  if (!ns || !app) {
    xSimDestroy(sim);
    FAIL() << "Could not create DNS simulation nodes";
  }

  xEventLoopEnter(xSimNodeLoop(ns, 0));
  xDnsZone   zone   = xDnsZoneCreate();
  xDnsServer server = xDnsServerCreate(nullptr);
  EXPECT_EQ(xDnsZoneAdd(zone, "localhost", xDnsType_A, ip, sizeof(ip), 1), xErrno_Ok);
  EXPECT_EQ(xDnsServerAddZone(server, zone), xErrno_Ok);
  EXPECT_EQ(xDnsServerListen(server, nullptr, 0), xErrno_Ok);
  EXPECT_GT(xDnsServerPort(server), 0);
  xEventLoopLeave();

  char address[32];
  std::snprintf(address, sizeof(address), "%s:%u", xSimNodeIp(ns), xDnsServerPort(server));
  xDnsClientConf conf = {};
  conf.nameservers[0] = address;
  conf.nameservers[1] = "::1"; // An IPv6 alternative must leave the IPv4 route usable.
  conf.enable_hosts   = 1;
  conf.enable_cache   = 1;
  conf.timeout_ms     = 20;
  xEventLoopEnter(xSimNodeLoop(app, 0));
  xDnsClient unconfigured = xDnsClientCreate(nullptr);
  EXPECT_EQ(unconfigured, nullptr);
  xDnsClientDestroy(unconfigured);
  xDnsClient client = xDnsClientCreate(&conf);
  EXPECT_NE(client, nullptr);
  xDnsClientReloadHosts(client);
  xEventLoopLeave();

  int  calls  = 0;
  auto answer = [](xErrno err, const xDnsRecord *record, void *arg) {
    ++*static_cast<int *>(arg);
    EXPECT_EQ(err, xErrno_Ok);
    ASSERT_NE(record, nullptr);
    EXPECT_EQ(record->ttl, 1u);
    ASSERT_NE(record->rdata, nullptr);
    ASSERT_EQ(record->rdlength, sizeof(ip));
    EXPECT_EQ(std::memcmp(record->rdata, ip, sizeof(ip)), 0);
  };
  auto query = [&](xDnsCallback cb) {
    xEventLoopEnter(xSimNodeLoop(app, 0));
    EXPECT_EQ(xDnsClientDo(client, "localhost", xDnsType_A, cb, &calls), xErrno_Ok);
    xEventLoopLeave();
  };
  auto advance_to = [sim](uint64_t ms) {
    while (xSimStep(sim, ms * 1000000)) {}
    EXPECT_EQ(xSimStatus(sim), xErrno_Ok) << xSimMessage(sim);
  };

  query(answer);
  advance_to(0);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(xSimNetworkGetStats(sim).delivered, 2u);

  xSimLink link = {};
  link.loss     = 1;
  EXPECT_EQ(xSimSetLink(app, ns, &link), xErrno_Ok);
  advance_to(999);
  query(answer);
  advance_to(1000);
  EXPECT_EQ(calls, 2);
  EXPECT_EQ(xSimNetworkGetStats(sim).dropped, 0u);

  query([](xErrno err, const xDnsRecord *record, void *arg) {
    ++*static_cast<int *>(arg);
    EXPECT_EQ(err, xErrno_Timeout);
    EXPECT_EQ(record, nullptr);
  });
  EXPECT_EQ(xSimNetworkGetStats(sim).dropped, 1u);
  const uint64_t deadline = 1000 + conf.timeout_ms;
  advance_to(deadline - 1);
  EXPECT_EQ(calls, 2);
  advance_to(deadline);
  EXPECT_EQ(calls, 3);

  xEventLoopEnter(xSimNodeLoop(app, 0));
  xDnsClientDestroy(client);
  xEventLoopLeave();
  xEventLoopEnter(xSimNodeLoop(ns, 0));
  xDnsServerDestroy(server);
  xDnsZoneDestroy(zone);
  xEventLoopLeave();
  const auto stats = xSimNetworkGetStats(sim);
  EXPECT_EQ(stats.sockets, 0u);
  EXPECT_EQ(stats.pending, 0u);
  EXPECT_EQ(stats.buffered, 0u);
  EXPECT_FALSE(xSimStep(sim, UINT64_MAX));
  EXPECT_EQ(xSimFinish(sim), xErrno_Ok);
  xSimDestroy(sim);
}

} // namespace

#endif
