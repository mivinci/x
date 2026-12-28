/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cstdint>

#include <gtest/gtest.h>
#include <xpp/io/error.h>
#include <xpp/net/addr.h>
#include <xpp/net/dns.h>
#include <xpp/option.h>
#include <xpp/promise/error.h>
#include <xpp/test/simulation.h>

#include <x/base/error.h>
#include <x/net/dns.h>

namespace xpp {
namespace {

TEST(SimulationDns, LookupCapturesTheAnswerAndDeliversAtTheDeadline) {
  test::Simulation sim(42);
  auto             a = sim.node("a");
  auto             b = sim.node("b");
  sim.network().dns_delay(5);
  auto lookup = a.spawn([] { return net::lookup_host("b"); });
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_FALSE(lookup.is_finished());

  ASSERT_EQ(sim.network().dns_fail("b", xErrno_DnsTempFail), xErrno_Ok);
  auto failed = a.spawn([] { return net::lookup_host("b"); });
  ASSERT_TRUE(sim.advance(4)) << sim.message();
  EXPECT_FALSE(lookup.is_finished());
  EXPECT_FALSE(failed.is_finished());
  ASSERT_TRUE(sim.advance(1)) << sim.message();
  ASSERT_TRUE(lookup.is_finished());
  ASSERT_TRUE(failed.is_finished());

  auto answer = sim.run_until(lookup);
  ASSERT_TRUE(answer.is_ok());
  ASSERT_EQ(answer->len(), 1u);
  EXPECT_EQ((*answer)[0].ip().to_string(), b.ip());
  EXPECT_EQ((*answer)[0].port(), 0);
  auto error = sim.run_until(failed);
  ASSERT_TRUE(error.is_err());
  EXPECT_EQ(error.unwrap_err().raw_xerrno(), xErrno_DnsTempFail);
  EXPECT_EQ(error.unwrap_err().kind(), io::ErrorKind::HostNotFound);

  ASSERT_EQ(sim.network().dns_fail("b", xErrno_Ok), xErrno_Ok);
  auto retry   = a.spawn([] { return net::lookup_host("b"); });
  auto retried = sim.run_until(retry);
  ASSERT_TRUE(retried.is_ok());
  ASSERT_EQ(retried->len(), 1u);
  EXPECT_EQ((*retried)[0], (*answer)[0]);
}

TEST(SimulationDns, AbortingLookupReleasesTheRequestAndAllowsAnotherLookup) {
  test::Simulation sim(42);
  auto             a = sim.node("a");
  sim.network().dns_delay(5);
  auto pending = a.spawn([] { return net::lookup_host("localhost"); });
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_FALSE(pending.is_finished());
  pending.abort();
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_TRUE(pending.is_finished());
  auto result = pending.join().into_result().await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), AsyncError::Cancelled);

  auto missing = a.spawn([] { return net::lookup_host("missing.invalid"); });
  auto error   = sim.run_until(missing);
  ASSERT_TRUE(error.is_err());
  EXPECT_EQ(error.unwrap_err().raw_xerrno(), xErrno_DnsNotFound);
}

struct Query {
  int                     completed = 0;
  int                     cancelled = 0;
  xErrno                  error     = xErrno_Unknown;
  int                     family    = AF_UNSPEC;
  int                     socktype  = 0;
  int                     protocol  = 0;
  Option<net::SocketAddr> address;

  static void complete(xDnsResult *result, void *arg) {
    auto &query = *static_cast<Query *>(arg);
    ++query.completed;
    ASSERT_NE(result, nullptr);
    query.error = result->error;
    EXPECT_EQ(result->addrs != nullptr, result->error == xErrno_Ok);
    if (const auto *addr = result->addrs) {
      EXPECT_EQ(addr->next, nullptr);
      query.family   = addr->family;
      query.socktype = addr->socktype;
      query.protocol = addr->protocol;
      query.address  = net::SocketAddr::from_sockaddr(
        reinterpret_cast<const struct sockaddr *>(&addr->addr), addr->addrlen);
    }
    xDnsResultFree(result);
  }

  static void cancel(void *arg) {
    ++static_cast<Query *>(arg)->cancelled;
  }

  xDnsQuery submit(const char *host) {
    return xDnsResolveManaged(host, nullptr, nullptr, complete, cancel, this);
  }

  void expect_address(int expected_family, int type, int proto, uint16_t port) const {
    EXPECT_EQ(completed, 1);
    ASSERT_EQ(error, xErrno_Ok);
    EXPECT_EQ(family, expected_family);
    EXPECT_EQ(socktype, type);
    EXPECT_EQ(protocol, proto);
    ASSERT_TRUE(address.is_some());
    EXPECT_EQ(address.unwrap().port(), port);
  }
};

TEST(SimulationDns, ZeroDelayDefersCallbacksAndHonorsServiceAndHints) {
  Query            tcp, udp, bad_port, bad_host, cancelled;
  test::Simulation sim(42);
  auto             a      = sim.node("a");
  auto             submit = a.spawn([&] {
    struct addrinfo hints {};
    hints.ai_family   = AF_INET6;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags    = AI_NUMERICHOST;
    EXPECT_NE(xDnsResolve("::1", "65535", &hints, Query::complete, &udp), nullptr);
    hints.ai_family = AF_INET;
    EXPECT_NE(xDnsResolve("a", nullptr, &hints, Query::complete, &bad_host), nullptr);
    EXPECT_NE(xDnsResolve("a", "65536", nullptr, Query::complete, &bad_port), nullptr);
    EXPECT_NE(xDnsResolve("a", "00443", nullptr, Query::complete, &tcp), nullptr);
    EXPECT_EQ(tcp.completed + udp.completed + bad_port.completed + bad_host.completed, 0);
    auto query = cancelled.submit("a");
    ASSERT_NE(query, nullptr);
    xDnsCancel(query);
    EXPECT_EQ(cancelled.cancelled, 0);
  });
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_TRUE(submit.is_finished());
  tcp.expect_address(AF_INET, SOCK_STREAM, IPPROTO_TCP, 443);
  udp.expect_address(AF_INET6, SOCK_DGRAM, IPPROTO_UDP, 65535);
  EXPECT_EQ(bad_host.completed, 1);
  EXPECT_EQ(bad_host.error, xErrno_DnsNotFound);
  EXPECT_EQ(bad_port.completed, 1);
  EXPECT_EQ(bad_port.error, xErrno_DnsError);
  EXPECT_EQ(cancelled.completed, 0);
  EXPECT_EQ(cancelled.cancelled, 1);
}

TEST(SimulationDns, FiltersFamiliesAndRejectsIncompatibleHints) {
  Query            v6_only, unsupported, incompatible;
  test::Simulation sim(42);
  auto             a = sim.node("a");
  sim.network().dns_delay(2);
  auto submit = a.spawn([&] {
    struct addrinfo hints {};
    hints.ai_family = AF_INET6;
    EXPECT_NE(xDnsResolve("a", nullptr, &hints, Query::complete, &v6_only), nullptr);
    hints.ai_family = AF_UNIX;
    EXPECT_NE(xDnsResolve("a", nullptr, &hints, Query::complete, &unsupported), nullptr);
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_UDP;
    EXPECT_NE(xDnsResolve("a", nullptr, &hints, Query::complete, &incompatible), nullptr);
  });
  ASSERT_TRUE(sim.advance(1)) << sim.message();
  ASSERT_TRUE(submit.is_finished());
  EXPECT_EQ(v6_only.completed + unsupported.completed + incompatible.completed, 0);
  ASSERT_TRUE(sim.advance(1)) << sim.message();
  EXPECT_EQ(v6_only.error, xErrno_DnsNotFound);
  EXPECT_EQ(unsupported.error, xErrno_DnsError);
  EXPECT_EQ(incompatible.error, xErrno_DnsError);
}

TEST(SimulationDns, CancellationCrashAndShutdownReleaseEachSubmissionOnce) {
  Query cancelled, crashed, shutdown;
  {
    test::Simulation sim(42);
    auto             a = sim.node("a");
    sim.network().dns_delay(5);
    auto submit  = a.spawn([&] {
      EXPECT_EQ(cancelled.submit(""), nullptr);
      auto query = cancelled.submit("a");
      ASSERT_NE(query, nullptr);
      xDnsCancel(query);
      EXPECT_EQ(cancelled.cancelled, 0);
      EXPECT_NE(crashed.submit("a"), nullptr);
    });
    auto pending = a.spawn([] { return net::lookup_host("a"); });
    ASSERT_TRUE(sim.run_until_idle()) << sim.message();
    ASSERT_TRUE(submit.is_finished());
    ASSERT_FALSE(pending.is_finished());
    EXPECT_EQ(cancelled.cancelled, 1);
    EXPECT_EQ(crashed.cancelled, 0);
    ASSERT_EQ(a.crash(), xErrno_Ok);
    EXPECT_EQ(crashed.cancelled, 1);
    ASSERT_TRUE(pending.is_finished());
    auto result = pending.join().into_result().await();
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.unwrap_err(), AsyncError::Cancelled);
    ASSERT_EQ(a.restart(), xErrno_Ok);
    ASSERT_TRUE(sim.advance(5)) << sim.message();
    auto retry = a.spawn([&] { return shutdown.submit("a") != nullptr; });
    ASSERT_TRUE(sim.run_until(retry));
    EXPECT_EQ(shutdown.cancelled, 0);
  }
  EXPECT_EQ(cancelled.completed, 0);
  EXPECT_EQ(cancelled.cancelled, 1);
  EXPECT_EQ(crashed.completed, 0);
  EXPECT_EQ(crashed.cancelled, 1);
  EXPECT_EQ(shutdown.completed, 0);
  EXPECT_EQ(shutdown.cancelled, 1);
}

} // namespace
} // namespace xpp
