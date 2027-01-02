/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "test_host_private.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <utility>
#include <vector>

#include <xpp/test.h>

#include <x/rtc/ice.h>

namespace {
using rtc_test::Datagram;
using rtc_test::Nat;

constexpr uint64_t kMs = 1000000;

static_assert(sizeof(xRtcIceBirthday) <= sizeof(xRtcIceCandidate),
              "Birthday signaling must fit the existing candidate storage");

xRtcAddress address(uint16_t port) {
  xRtcAddress result = {};
  result.family      = 4;
  result.ip[0]       = 192;
  result.ip[1]       = 0;
  result.ip[2]       = 2;
  result.ip[3]       = 1;
  result.port        = port;
  return result;
}

struct Peer {
  xRtcIceTransport           ice        = nullptr;
  uint64_t                   generation = 0;
  xRtcAddress                local;
  xRtcAddress                mapped;
  Nat                       *nat = nullptr;
  std::vector<xRtcIceSignal> signals;
  std::vector<xRtcIceEvent>  events;
  unsigned                   releases      = 0;
  uint32_t                   next_endpoint = 1;
  uint32_t                   extra_limit   = UINT32_MAX;
  size_t                     handled       = 0;

  explicit Peer(uint16_t port) : local(address(port)), mapped(local) {}
  ~Peer() {
    xRtcIceDestroy(ice);
  }
  Peer(const Peer &)            = delete;
  Peer &operator=(const Peer &) = delete;

  void configure(const xRtcIcePortStrategy &ports, const xRtcIceConfig *config = nullptr) {
    ASSERT_EQ(nullptr, ice);
    ASSERT_EQ(xErrno_Ok, xRtcIceCreate(config, &ice));
    ASSERT_EQ(xErrno_Ok, xRtcIceSetPortStrategy(ice, &ports));
  }

  void start(uint64_t now, xRtcIceRole role, const xRtcIceConfig *config = nullptr) {
    if (!ice) ASSERT_EQ(xErrno_Ok, xRtcIceCreate(config, &ice));
    std::array<uint8_t, XRTC_ICE_SEED_SIZE> seed = {};
    seed[0]                                      = static_cast<uint8_t>(local.port);
    seed[1]                                      = static_cast<uint8_t>(generation);
    ASSERT_EQ(xErrno_Ok, xRtcIceStart(ice, now, role, seed.data()));
    ++generation;
    collect();
  }

  void collect() {
    xRtcIceEvent event;
    xErrno       result;
    while ((result = xRtcIcePollEvent(ice, &event)) == xErrno_Ok) {
      if (event.kind == xRtcIceEventKind_Signal) signals.push_back(event.signal);
      if (event.kind == xRtcIceEventKind_Release) ++releases;
      events.push_back(event);
    }
    ASSERT_EQ(xErrno_Again, result);
  }

  void bind_extra(uint64_t now, uint64_t round) {
    auto bound = local;
    bound.port += ++next_endpoint;
    xRtcIceInput input = {xRtcIceInputKind_BirthdayEndpoint, round, next_endpoint, bound};
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleEvent(ice, now, &input));
  }

  void bind_birthday(uint64_t now) {
    collect();
    for (; handled < events.size(); ++handled) {
      const auto &event = events[handled];
      if (event.kind != xRtcIceEventKind_BindBirthday) continue;
      EXPECT_EQ(1u, event.endpoint);
      ASSERT_GT(event.bind_count, 0u);
      ASSERT_LE(event.bind_count, 4u);
      for (uint32_t i = 0; i < event.bind_count && next_endpoint - 1 < extra_limit; ++i)
        ASSERT_NO_FATAL_FAILURE(bind_extra(now, event.generation));
    }
  }

  void input(uint64_t now, xRtcIceInputKind kind, const xRtcAddress &addr = {}) {
    xRtcIceInput event = {kind, generation, 1, addr};
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleEvent(ice, now, &event));
  }

  void gather(uint64_t now, bool stun) {
    input(now, xRtcIceInputKind_Endpoint, local);
    if (stun) input(now, xRtcIceInputKind_StunServer, address(3478));
    input(now, xRtcIceInputKind_GatherDone);
    collect();
  }

  void gather_mappings(uint64_t now, const std::vector<uint16_t> &ports) {
    input(now, xRtcIceInputKind_Endpoint, local);
    for (size_t i = 0; i < ports.size(); ++i)
      input(now, xRtcIceInputKind_StunServer, address(static_cast<uint16_t>(3478 + i)));
    input(now, xRtcIceInputKind_GatherDone);
    std::deque<Datagram> replies;
    for (auto port : ports) {
      xRtcIceWrite write;
      ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, now, &write));
      ASSERT_GE(write.size, 20u);
      auto response = rtc_test::binding_reply(write, address(port));
      replies.push_front({write.destination, local, {response.begin(), response.end()}});
      ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, now, write.id, xErrno_Ok));
    }
    // Reply order is intentionally the reverse of the mapping allocation order.
    for (const auto &reply : replies)
      ASSERT_EQ(xErrno_Ok, xRtcIceHandleRead(ice, now, generation, 1, &reply.source,
                                             reply.bytes.data(), reply.bytes.size()));
    collect();
    ASSERT_FALSE(signals.empty());
    ASSERT_EQ(xRtcIceSignalKind_End, signals.back().kind);
  }

  void signalTo(Peer &other, uint64_t now) {
    collect();
    for (const auto &s : signals)
      ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(other.ice, now, &s));
    signals.clear();
  }

  std::vector<uint16_t> ports(xRtcIceCandidateType type) const {
    std::vector<uint16_t> result;
    for (const auto &signal : signals) {
      if (signal.kind == xRtcIceSignalKind_Candidate && signal.candidate.type == type)
        result.push_back(signal.candidate.address.port);
    }
    return result;
  }

  xRtcIceStats stats() {
    xRtcIceStats value;
    EXPECT_EQ(xErrno_Ok, xRtcIceGetStats(ice, &value));
    return value;
  }
  bool selected() {
    xRtcIcePath path;
    return xRtcIceGetSelectedPath(ice, &path) == xErrno_Ok && path.generation == generation;
  }

  void read(const std::vector<uint8_t> &expected) {
    xRtcIceDatagram data;
    ASSERT_EQ(xErrno_Ok, xRtcIcePollRead(ice, &data));
    EXPECT_EQ(expected, std::vector<uint8_t>(data.data, data.data + data.size));
    xRtcIceDatagramRelease(&data);
    EXPECT_EQ(nullptr, data.data);
  }
};

// No sockets, sleeps or loop. Forward only routed packets. A successful
// submit owns a copy and may be delivered later or lost by the wire.
class IceLink : public xpp::test::Fixture {
protected:
  Peer                 a{5000};
  Peer                 b{5001};
  uint64_t             now           = 0;
  unsigned             stun_requests = 0;
  bool                 lose_next     = false;
  std::deque<Datagram> queue;

  void start(bool stun = true, xRtcIceRole b_role = xRtcIceRole_Controlled,
             const xRtcIceConfig *config = nullptr) {
    a.start(now, xRtcIceRole_Controlling, config);
    b.start(now, b_role, config);
    a.gather(now, stun);
    b.gather(now, stun);
  }

  void exchange() {
    a.signalTo(b, now);
    b.signalTo(a, now);
  }

  void submit(Peer &peer, uint16_t expected_port) {
    xRtcIceWrite write;
    ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(peer.ice, now, &write));
    EXPECT_EQ(expected_port, write.destination.port);
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(peer.ice, now, write.id, xErrno_Ok));
  }

  void pump(Peer &peer) {
    if (peer.nat) peer.bind_birthday(now);
    for (unsigned n = 0; n < 256; ++n) {
      xRtcIceWrite packet;
      xErrno       rc = xRtcIcePollWrite(peer.ice, now, &packet);
      if (rc == xErrno_Again) return;
      ASSERT_EQ(xErrno_Ok, rc);
      ASSERT_LE(packet.endpoint, peer.next_endpoint);
      if (peer.nat) {
        Datagram routed;
        if (peer.nat->send(packet, routed)) queue.push_back(std::move(routed));
      } else if (packet.destination.port == 3478)
        ++stun_requests;
      else if (lose_next)
        lose_next = false;
      else
        queue.push_back(
          {peer.mapped, packet.destination, {packet.data, packet.data + packet.size}});
      ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(peer.ice, now, packet.id, xErrno_Ok));
    }
    FAIL() << "unbounded output at one timestamp";
  }

  void drive(uint64_t until) {
    for (;;) {
      ASSERT_NO_FATAL_FAILURE(pump(a));
      ASSERT_NO_FATAL_FAILURE(pump(b));
      if (!queue.empty()) {
        auto packet = std::move(queue.front());
        queue.pop_front();
        for (Peer *p : {&a, &b}) {
          uint32_t endpoint = p->nat ? p->nat->destination(packet)
                                     : (p->mapped.port == packet.destination.port ? 1 : 0);
          if (!endpoint) continue;
          ASSERT_EQ(xErrno_Ok,
                    xRtcIceHandleRead(p->ice, now, p->generation, endpoint, &packet.source,
                                      packet.bytes.data(), packet.bytes.size()));
        }
        continue;
      }
      if ((a.selected() && b.selected()) || now >= until) return;
      uint64_t next = until;
      for (Peer *p : {&a, &b}) {
        uint64_t at;
        if (xRtcIcePollTimeout(p->ice, &at) == xErrno_Ok) next = std::min(next, at);
      }
      ASSERT_GT(next, now);
      now = next;
      ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, now));
      ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(b.ice, now));
    }
  }

  void connect() {
    exchange();
    drive(now + 2000 * kMs);
    ASSERT_TRUE(a.selected());
    ASSERT_TRUE(b.selected());
  }
};

class FilteredIceLink : public IceLink {
protected:
  Nat left{1, 41000, Nat::Mapping::PerDestination};
  Nat right{2, 42000, Nat::Mapping::Independent};

  void gather_filtered(xRtcIcePortStrategy first, xRtcIcePortStrategy second,
                       uint32_t left_limit = 0, uint32_t right_limit = 0, uint32_t pairs = 0,
                       uint32_t timeout = 1500) {
    xRtcIceConfig config    = {};
    config.check_timeout_ms = timeout;
    config.max_pairs        = pairs;
    a.configure(first, &config);
    b.configure(second, &config);
    ASSERT_EQ(xErrno_Ok, xRtcIceSetBirthdayLimit(a.ice, left_limit));
    ASSERT_EQ(xErrno_Ok, xRtcIceSetBirthdayLimit(b.ice, right_limit));
    a.nat = &left;
    b.nat = &right;
    gather_round();
  }

  void gather_round() {
    a.next_endpoint = b.next_endpoint = 1;
    a.start(now, xRtcIceRole_Controlling);
    b.start(now, xRtcIceRole_Controlled);
    for (Peer *p : {&a, &b}) {
      p->input(now, xRtcIceInputKind_Endpoint, p->local);
      p->input(now, xRtcIceInputKind_StunServer, Nat::server(1));
      p->input(now, xRtcIceInputKind_StunServer, Nat::server(2));
      p->input(now, xRtcIceInputKind_GatherDone);
    }
    ASSERT_NO_FATAL_FAILURE(drive(now));
    a.collect();
    b.collect();
  }

  void negotiate(xRtcIcePortStrategy first, xRtcIcePortStrategy second) {
    ASSERT_NO_FATAL_FAILURE(gather_filtered(first, second));
    EXPECT_EQ(xRtcIceMapping_Varies, a.stats().mapping);
    EXPECT_EQ(xRtcIceMapping_Consistent, b.stats().mapping);
    exchange();
    ASSERT_NO_FATAL_FAILURE(drive(1500 * kMs));
  }
};

TEST_F(FilteredIceLink, BirthdayFindsAnIntersectionWithAnIndependentPortAllocator) {
  // The gateway allocates consecutive ports from a different block on each
  // attempt. It has no access to the ICE seed or the proposed port list.
  constexpr unsigned limit   = XRTC_ICE_BIRTHDAY_INLINE_MAX;
  constexpr unsigned timeout = 5000;
  for (unsigned round = 0; round < 512; ++round) {
    auto first = static_cast<uint16_t>(1024 + round * 125);
    left       = Nat(1, first, Nat::Mapping::PerDestination);
    right      = Nat(2, 42000, Nat::Mapping::Independent);
    if (round == 0)
      ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, limit, limit, 0, timeout));
    else
      ASSERT_NO_FATAL_FAILURE(gather_round());
    ASSERT_EQ(6u, a.signals.size());
    ASSERT_EQ(xRtcIceSignalKind_Birthday, a.signals[4].kind);
    auto offer = a.signals[4].birthday;
    // Two STUN flows precede the ordinary peer flow. An overlap anywhere in
    // the resulting block must work whichever side transmitted first.
    bool overlap = false;
    for (unsigned i = 0; i < offer.count; ++i)
      if (offer.ports[i] >= first + 2 && offer.ports[i] <= first + 2 + offer.count) overlap = true;
    exchange();
    ASSERT_NO_FATAL_FAILURE(drive(now + timeout * kMs));
    ASSERT_EQ(overlap, a.selected()) << round;
    ASSERT_EQ(overlap, b.selected()) << round;
    if (!overlap) continue;
    xRtcIcePath path;
    ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(a.ice, &path));
    if (path.endpoint != 1) {
      EXPECT_GT(path.local.address.port, first + 2);
      return;
    }
    // An ordinary socket can itself overlap. The separate forced-collision
    // test checks exactly which additional socket carries the application.
    EXPECT_EQ(first + 2, path.local.address.port);
    return;
  }
  FAIL() << "No overlap in the deterministic port blocks";
}

TEST_F(FilteredIceLink, BirthdayNegotiatesTheSmallerBudgetAndNominatesTheMatchingSocket) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 5, 3));
  ASSERT_EQ(6u, a.signals.size());
  ASSERT_EQ(5u, b.signals.size());
  const auto &offer  = a.signals[4];
  const auto &answer = b.signals[3];
  ASSERT_EQ(xRtcIceSignalKind_Birthday, offer.kind);
  ASSERT_EQ(xRtcIceSignalKind_Birthday, answer.kind);
  EXPECT_TRUE(offer.birthday.varies);
  EXPECT_FALSE(answer.birthday.varies);
  EXPECT_EQ(5u, offer.birthday.count);
  EXPECT_EQ(3u, answer.birthday.count);
  // The second new socket overlaps only the third proposal. Neither the
  // first socket nor the initial srflx address can deliver a packet.
  auto port = offer.birthday.ports[2];
  left.assign(3, port);
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(1000 * kMs));
  ASSERT_TRUE(a.selected() && b.selected());
  EXPECT_EQ(4u, a.next_endpoint);
  EXPECT_EQ(1u, b.next_endpoint);
  EXPECT_EQ(3u, a.stats().local_candidates);
  EXPECT_EQ(2u, a.stats().mappings);
  EXPECT_EQ(5u, a.stats().pairs);
  EXPECT_EQ(6u, b.stats().pairs);
  xRtcIcePath path;
  ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(a.ice, &path));
  EXPECT_EQ(3u, path.endpoint);
  EXPECT_EQ(port, path.local.address.port);
  EXPECT_EQ(42000u, path.remote.address.port);
  EXPECT_EQ(xRtcIceCandidateType_ServerReflexive, path.remote.type);
  ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(b.ice, &path));
  EXPECT_EQ(1u, path.endpoint);
  EXPECT_EQ(port, path.remote.address.port);
  EXPECT_EQ(xRtcIceCandidateType_PeerReflexive, path.remote.type);
  now += 3001 * kMs;
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, now));
  a.collect();
  EXPECT_EQ(3u, a.releases);
  std::vector<uint8_t> data{0x80, 1, 2, 3};
  for (Peer *p : {&a, &b})
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWrite(p->ice, now, data.data(), data.size()));
  ASSERT_NO_FATAL_FAILURE(drive(now));
  a.read(data);
  b.read(data);
  ASSERT_EQ(xErrno_Ok, xRtcIceClose(a.ice));
  a.collect();
  EXPECT_EQ(4u, a.releases);
}

TEST_F(FilteredIceLink, PredictionWinsBeforeAnyBirthdayAllocation) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({10, 0}, {10, 0}, 512, 512, 0, 0));
  auto predicted = a.ports(xRtcIceCandidateType_PredictedPort);
  ASSERT_EQ(10u, predicted.size());
  ASSERT_NO_FATAL_FAILURE(connect());
  EXPECT_EQ(1u, a.next_endpoint);
  EXPECT_EQ(1u, b.next_endpoint);
  EXPECT_EQ(2u, a.stats().pairs);
  EXPECT_EQ(3u + predicted.size(), b.stats().pairs);
  auto targets = right.destinations(left);
  ASSERT_EQ(3u, targets.size());
  EXPECT_EQ(predicted.front(), targets.back());
  now += 3001 * kMs;
  ASSERT_NO_FATAL_FAILURE(drive(now));
  EXPECT_EQ(1u, a.next_endpoint);
  EXPECT_EQ(0u, a.releases);
}

TEST_F(FilteredIceLink, LastPredictionCanWinBeforeBindingExtraSockets) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({10, 0}, {10, 0}, 512, 512, 0, 0));
  auto predicted = a.ports(xRtcIceCandidateType_PredictedPort);
  ASSERT_EQ(10u, predicted.size());
  left.assign(1, predicted.back());
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(4000 * kMs));
  ASSERT_TRUE(a.selected() && b.selected());
  EXPECT_EQ(1u, a.next_endpoint);
  EXPECT_EQ(1u, b.next_endpoint);
  auto targets = right.destinations(left);
  ASSERT_EQ(2u + predicted.size(), targets.size());
  EXPECT_TRUE(std::equal(predicted.begin(), predicted.end(), targets.begin() + 2));
}

TEST_F(FilteredIceLink, BirthdayReusesAnEarlierPredictionAcrossBatches) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({4, 0}, {4, 0}, 512, 512, 0, 0));
  auto predicted = a.ports(xRtcIceCandidateType_PredictedPort);
  ASSERT_EQ(4u, predicted.size());
  // The original peer flow misses. The sixth additional socket gets the
  // first prediction after the stable peer has moved to birthday checks.
  left = Nat(1, 1, Nat::Mapping::PerDestination);
  left.assign(7, predicted.front());
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(3000 * kMs));
  ASSERT_TRUE(a.selected() && b.selected());
  xRtcIcePath path;
  ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(a.ice, &path));
  EXPECT_EQ(7u, path.endpoint);
  EXPECT_EQ(predicted.front(), path.local.address.port);
  EXPECT_EQ(9u, a.next_endpoint);
  EXPECT_EQ(1u, b.next_endpoint);
  auto targets = right.destinations(left);
  ASSERT_GT(targets.size(), 2u + predicted.size());
  EXPECT_TRUE(std::equal(predicted.begin(), predicted.end(), targets.begin() + 2));
  // One private host check and one authenticated triggered check on the
  // matched flow are additional to the distinct public destinations.
  EXPECT_EQ(targets.size() + 2, b.stats().checks_sent - b.stats().retransmissions);
}

TEST_F(FilteredIceLink, BirthdayGrantsFollowSubmissionsAndRespectBackpressure) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 9, 9, 0, 0));
  b.signalTo(a, now);
  auto tick = [&](unsigned ms) {
    now = ms * kMs;
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, now));
    ASSERT_NO_FATAL_FAILURE(a.bind_birthday(now));
  };
  // Advancing time without submitting ordinary checks cannot open sockets.
  ASSERT_NO_FATAL_FAILURE(tick(1000));
  ASSERT_EQ(1u, a.next_endpoint);
  ASSERT_NO_FATAL_FAILURE(submit(a, b.local.port));
  ASSERT_NO_FATAL_FAILURE(tick(1050));
  ASSERT_EQ(1u, a.next_endpoint);
  ASSERT_NO_FATAL_FAILURE(submit(a, 42000));
  ASSERT_NO_FATAL_FAILURE(tick(1100));
  ASSERT_EQ(5u, a.next_endpoint);
  xRtcIceWrite write;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
  ASSERT_EQ(2u, write.endpoint);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Again));
  for (unsigned ms : {1100u, 1150u, 1200u}) {
    ASSERT_NO_FATAL_FAILURE(tick(ms));
    ASSERT_NO_FATAL_FAILURE(submit(a, 42000));
  }
  ASSERT_NO_FATAL_FAILURE(tick(1300));
  EXPECT_EQ(5u, a.next_endpoint);
  uint64_t deadline;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollTimeout(a.ice, &deadline));
  EXPECT_EQ(1500 * kMs, deadline);
  xRtcIceInput ready = {xRtcIceInputKind_Writable, a.generation, 2, {}};
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleEvent(a.ice, now, &ready));
  ASSERT_NO_FATAL_FAILURE(submit(a, 42000));
  ASSERT_NO_FATAL_FAILURE(tick(1349));
  EXPECT_EQ(5u, a.next_endpoint);
  ASSERT_NO_FATAL_FAILURE(tick(1350));
  EXPECT_EQ(9u, a.next_endpoint);
  ASSERT_NO_FATAL_FAILURE(tick(1350));
  EXPECT_EQ(9u, a.next_endpoint);
}

TEST_F(FilteredIceLink, DelayedBirthdayGrantWaitsForTheBaseSocketToBecomeWritable) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 8, 8));
  b.signalTo(a, now);
  ASSERT_NO_FATAL_FAILURE(submit(a, b.local.port));
  now = 50 * kMs;
  ASSERT_NO_FATAL_FAILURE(submit(a, 42000));
  // The host polls writes before events. A retry blocks the base socket
  // after the first batch became due, but before the host saw the grant.
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, 100 * kMs));
  now = 500 * kMs;
  xRtcIceWrite write;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
  ASSERT_EQ(1u, write.endpoint);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Again));
  xRtcIceEvent event;
  EXPECT_EQ(xErrno_Again, xRtcIcePollEvent(a.ice, &event));
  uint64_t deadline;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollTimeout(a.ice, &deadline));
  EXPECT_GT(deadline, now);
  a.input(now, xRtcIceInputKind_Writable);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, now));
  ASSERT_EQ(xErrno_Ok, xRtcIcePollEvent(a.ice, &event));
  EXPECT_EQ(xRtcIceEventKind_BindBirthday, event.kind);
  EXPECT_EQ(4u, event.bind_count);
}

TEST_F(FilteredIceLink, FailedWritesCannotSpendTheBirthdayBudgetInOneTurn) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 512, 512, 0, 0));
  b.signalTo(a, now);
  ASSERT_NO_FATAL_FAILURE(submit(a, b.local.port));
  now = 50 * kMs;
  ASSERT_NO_FATAL_FAILURE(submit(a, 42000));
  now = 100 * kMs;
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, now));
  ASSERT_NO_FATAL_FAILURE(a.bind_birthday(now));
  ASSERT_EQ(5u, a.next_endpoint);
  for (uint32_t id = 2; id <= 5; ++id) {
    xRtcIceWrite write;
    ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
    ASSERT_EQ(id, write.endpoint);
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_SysError));
  }
  ASSERT_NO_FATAL_FAILURE(a.bind_birthday(now));
  EXPECT_EQ(5u, a.next_endpoint);
  EXPECT_EQ(2u, a.stats().checks_sent);
  uint64_t deadline;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollTimeout(a.ice, &deadline));
  EXPECT_EQ(300 * kMs, deadline);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, deadline));
  ASSERT_NO_FATAL_FAILURE(a.bind_birthday(deadline));
  EXPECT_EQ(9u, a.next_endpoint);
}

TEST_F(FilteredIceLink, PartialBirthdayBatchDoesNotRequestMoreBindingsOrSpin) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 512, 512));
  a.extra_limit = 2;
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(1500 * kMs));
  EXPECT_EQ(3u, a.next_endpoint);
  EXPECT_EQ(4u, a.stats().checks_sent - a.stats().retransmissions);
  EXPECT_EQ(3u, a.releases);
  EXPECT_EQ(1, std::count_if(a.events.begin(), a.events.end(), [](const xRtcIceEvent &event) {
              return event.kind == xRtcIceEventKind_BindBirthday;
            }));
  EXPECT_EQ(xRtcIceState_Failed, a.stats().state);
}

TEST_F(FilteredIceLink, BirthdayCapsTheLastBatchAtTheConnectionDeadline) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 512, 512, 0, 200));
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(200 * kMs));
  // At 0 and 50 ms the varying peer checks its two ordinary pairs. Only
  // the slots at 100 and 150 ms can still start birthday checks.
  EXPECT_EQ(3u, a.next_endpoint);
  EXPECT_EQ(4u, a.stats().checks_sent);
  EXPECT_EQ(4u, b.stats().checks_sent);
  EXPECT_EQ(4u, b.stats().pairs);
  EXPECT_EQ(xRtcIceState_Failed, a.stats().state);
  EXPECT_EQ(xRtcIceState_Failed, b.stats().state);
}

TEST_F(FilteredIceLink, LastBirthdaySocketMatchesOnlyTheLastOf512Targets) {
  constexpr uint32_t limit = 512;
  ASSERT_NO_FATAL_FAILURE(gather_filtered({10, 0}, {10, 0}, limit, limit, 0, 0));
  const auto predicted = a.ports(xRtcIceCandidateType_PredictedPort);
  ASSERT_EQ(10u, predicted.size());
  ASSERT_EQ(6u + predicted.size(), a.signals.size());
  ASSERT_EQ(5u, b.signals.size());
  for (Peer *peer : {&a, &b})
    ASSERT_EQ(xRtcIceSignalKind_Birthday, peer->signals[peer->signals.size() - 2].kind);
  const auto offer = a.signals[a.signals.size() - 2].birthday;
  ASSERT_EQ(XRTC_ICE_BIRTHDAY_INLINE_MAX, offer.count);
  ASSERT_EQ(limit, offer.extended_limit);
  ASSERT_EQ(limit, b.signals[b.signals.size() - 2].birthday.extended_limit);
  // Use a disjoint port pool for peer traffic. All mappings before the
  // scripted last one are below 1024, outside both optional strategies.
  left = Nat(1, 1, Nat::Mapping::PerDestination);
  exchange();

  // Hold back one binding until the stable side has sent its entire budget.
  a.extra_limit = limit - 1;
  ASSERT_NO_FATAL_FAILURE(drive(30000 * kMs));
  ASSERT_EQ(limit, a.next_endpoint);
  ASSERT_FALSE(a.selected() || b.selected());
  EXPECT_EQ(limit + 1, a.stats().pairs);
  const auto targets = 2 + predicted.size() + limit;
  EXPECT_EQ(targets + 1, b.stats().pairs);
  EXPECT_EQ(targets + 1, b.stats().checks_sent - b.stats().retransmissions);
  auto ports = right.destinations(left);
  ASSERT_EQ(targets, ports.size());
  EXPECT_TRUE(std::equal(predicted.begin(), predicted.end(), ports.begin() + 2));
  auto first = ports.begin() + 2 + predicted.size();
  EXPECT_TRUE(std::equal(offer.ports, offer.ports + offer.count, first));
  // Check both sources independently using the fixture's fixed seed.
  auto extra = first + offer.count;
  EXPECT_LT(*std::min_element(first, extra), 49152u);
  EXPECT_LT(*std::min_element(extra, ports.end()), 49152u);
  EXPECT_GE(*std::max_element(extra, ports.end()), 49152u);
  auto last = ports.back();
  std::sort(ports.begin(), ports.end());
  EXPECT_GE(ports.front(), 1024u);
  EXPECT_EQ(ports.end(), std::adjacent_find(ports.begin(), ports.end()));

  left.assign(limit + 1, last);
  ASSERT_NO_FATAL_FAILURE(a.bind_extra(now, a.generation));
  ASSERT_NO_FATAL_FAILURE(drive(32000 * kMs));
  ASSERT_TRUE(a.selected() && b.selected());
  xRtcIcePath path;
  ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(a.ice, &path));
  EXPECT_EQ(limit + 1, path.endpoint);
  EXPECT_EQ(last, path.local.address.port);
  ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(b.ice, &path));
  EXPECT_EQ(1u, path.endpoint);
  EXPECT_EQ(last, path.remote.address.port);
  EXPECT_EQ(xRtcIceCandidateType_PeerReflexive, path.remote.type);

  uint64_t retire;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollTimeout(b.ice, &retire));
  EXPECT_LE(retire, now + 3000 * kMs);
  now += 3001 * kMs;
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, now));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(b.ice, now));
  a.collect();
  b.collect();
  EXPECT_EQ(limit, a.releases);
  EXPECT_EQ(0u, b.releases);
  const std::vector<uint8_t> data{0x80, 5, 1, 2};
  for (Peer *p : {&a, &b})
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWrite(p->ice, now, data.data(), data.size()));
  ASSERT_NO_FATAL_FAILURE(drive(now));
  a.read(data);
  b.read(data);
  now += 3000 * kMs;
  ASSERT_NO_FATAL_FAILURE(drive(now));
  EXPECT_EQ(1u, a.stats().consent_responses);
  EXPECT_EQ(1u, b.stats().consent_responses);
  ASSERT_EQ(xErrno_Ok, xRtcIceClose(a.ice));
  a.collect();
  EXPECT_EQ(limit + 1, a.releases);
}

TEST_F(FilteredIceLink, BirthdayExtendedBudgetIsBoundedByThePeerAndTheExplicitChecklist) {
  left = Nat(1, 1, Nat::Mapping::PerDestination);
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 512, 256, 100, 7000));
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(1500 * kMs));
  EXPECT_LT(a.stats().pairs, 100u);
  EXPECT_LT(b.stats().pairs, 100u);
  ASSERT_NO_FATAL_FAILURE(drive(7000 * kMs));
  EXPECT_EQ(100u, a.stats().pairs);
  EXPECT_EQ(100u, b.stats().pairs);
  EXPECT_EQ(99u, a.next_endpoint);
  a.collect();
  EXPECT_EQ(a.next_endpoint, a.releases);
}

TEST_F(FilteredIceLink, BirthdayFallsBackToTheInlineBudgetWithAnOlderPeer) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 512, 32, 0, 0));
  ASSERT_EQ(6u, a.signals.size());
  ASSERT_EQ(5u, b.signals.size());
  EXPECT_EQ(512u, xRtcIceBirthdayLimit(&a.signals[4].birthday));
  EXPECT_EQ(32u, xRtcIceBirthdayLimit(&b.signals[3].birthday));
  a.signals[4].birthday.extended_limit = 0;
  for (uint16_t i = 0; i < a.signals[4].birthday.count; ++i)
    a.signals[4].birthday.ports[i] = 50000 + i;
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(3000 * kMs));
  EXPECT_EQ(33u, a.next_endpoint);
  EXPECT_EQ(34u, a.stats().pairs);
  EXPECT_EQ(35u, b.stats().pairs);
  EXPECT_EQ(34u, right.destinations(left).size());
}

TEST_F(FilteredIceLink, CloseReleasesBothBirthdayGenerationsDuringProgressiveRestart) {
  constexpr uint32_t limit = 512;
  left                     = Nat(1, 1, Nat::Mapping::PerDestination);
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, limit, limit, 0, 0));
  ASSERT_EQ(6u, a.signals.size());
  // Force the first generation to spend its full budget. The mapping
  // matches a target the stable socket checked in its very first batch.
  left.assign(limit + 1, a.signals[4].birthday.ports[0]);
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(30000 * kMs));
  ASSERT_TRUE(a.selected() && b.selected());
  ASSERT_EQ(limit + 1, a.next_endpoint);
  ASSERT_EQ(0u, a.releases);

  left  = Nat(1, 41000, Nat::Mapping::PerDestination);
  right = Nat(2, 42000, Nat::Mapping::Independent);
  ASSERT_NO_FATAL_FAILURE(gather_round());
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(now + 1000 * kMs));
  uint32_t second = a.next_endpoint;
  ASSERT_GT(second, 1u);
  ASSERT_LT(second, limit + 1);
  ASSERT_EQ(0u, a.releases);
  ASSERT_EQ(xErrno_Ok, xRtcIceClose(a.ice));
  a.collect();
  ASSERT_EQ(limit + 1 + second, a.releases);
  bool released[2][limit + 1] = {};
  for (const auto &event : a.events) {
    if (event.kind != xRtcIceEventKind_Release) continue;
    ASSERT_TRUE(event.generation == 1 || event.generation == 2);
    ASSERT_GT(event.endpoint, 0u);
    ASSERT_LE(event.endpoint, event.generation == 1 ? limit + 1 : second);
    auto &seen = released[event.generation - 1][event.endpoint - 1];
    EXPECT_FALSE(seen);
    seen = true;
  }
  EXPECT_EQ(xRtcIceState_Closed, a.events.back().state);
}

TEST_F(FilteredIceLink, BirthdayMissUsesSpareSlotsOnceAndReleasesEveryEndpoint) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 10, 10, 4));
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(1500 * kMs));
  EXPECT_EQ(xRtcIceState_Failed, a.stats().state);
  EXPECT_EQ(xRtcIceState_Failed, b.stats().state);
  EXPECT_EQ(4u, a.stats().pairs);
  EXPECT_EQ(4u, b.stats().pairs);
  EXPECT_EQ(3u, a.next_endpoint);
  EXPECT_EQ(1u, b.next_endpoint);
  EXPECT_EQ(4u, a.stats().checks_sent - a.stats().retransmissions);
  EXPECT_EQ(4u, b.stats().checks_sent - b.stats().retransmissions);
  a.collect();
  b.collect();
  EXPECT_EQ(3u, a.releases);
  EXPECT_EQ(1u, b.releases);
}

TEST_F(FilteredIceLink, BirthdayRequiresBothPeersToOptIn) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 512, 0));
  ASSERT_EQ(4u, b.signals.size());
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(1500 * kMs));
  EXPECT_EQ(1u, a.next_endpoint);
  EXPECT_EQ(1u, b.next_endpoint);
  EXPECT_EQ(2u, a.stats().pairs);
  EXPECT_EQ(3u, b.stats().pairs);
}

TEST_F(FilteredIceLink, TwoVaryingMappingsDoNotStartBirthdayChecks) {
  right = Nat(2, 42000, Nat::Mapping::PerDestination);
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 512, 512));
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(1500 * kMs));
  EXPECT_EQ(1u, a.next_endpoint);
  EXPECT_EQ(1u, b.next_endpoint);
  EXPECT_EQ(3u, a.stats().pairs);
  EXPECT_EQ(3u, b.stats().pairs);
}

TEST_F(FilteredIceLink, StablePeersKeepTheOriginalSockets) {
  left = Nat(1, 41000, Nat::Mapping::Independent);
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 4, 4));
  ASSERT_NO_FATAL_FAILURE(connect());
  EXPECT_EQ(1u, a.next_endpoint);
  EXPECT_EQ(1u, b.next_endpoint);
  EXPECT_EQ(2u, a.stats().pairs);
  EXPECT_EQ(2u, b.stats().pairs);
}

TEST_F(FilteredIceLink, BirthdayDoesNotRunWithUnrelatedOrMalformedProposals) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 4, 4));
  ASSERT_EQ(6u, a.signals.size());
  auto offer = a.signals[4];
  ASSERT_EQ(xRtcIceSignalKind_Birthday, offer.kind);
  auto apply = [&](const xRtcIceSignal &signal) {
    return xRtcIceApplyRemoteSignal(b.ice, now, &signal);
  };
  ASSERT_EQ(xErrno_Ok, apply(a.signals.front()));
  auto bad     = offer;
  bad.ufrag[0] = bad.ufrag[0] == 'a' ? 'b' : 'a';
  EXPECT_EQ(xErrno_NotFound, apply(bad));
  bad                = offer;
  bad.birthday.count = XRTC_ICE_BIRTHDAY_INLINE_MAX + 1;
  EXPECT_EQ(xErrno_InvalidArg, apply(bad));
  bad                         = offer;
  bad.birthday.extended_limit = 512;
  EXPECT_EQ(xErrno_InvalidArg, apply(bad));
  bad                   = offer;
  bad.birthday.ports[0] = 0;
  EXPECT_EQ(xErrno_InvalidArg, apply(bad));
  bad.birthday.ports[0] = 1023;
  EXPECT_EQ(xErrno_InvalidArg, apply(bad));
  bad                   = offer;
  bad.birthday.ports[0] = bad.birthday.ports[1];
  EXPECT_EQ(xErrno_InvalidArg, apply(bad));
  bad                 = offer;
  bad.birthday.varies = false;
  EXPECT_EQ(xErrno_InvalidArg, apply(bad));
  auto orphan = offer;
  ++orphan.birthday.address.ip[3];
  ASSERT_EQ(xErrno_Ok, apply(orphan));
  ASSERT_EQ(xErrno_Ok, apply(orphan));
  EXPECT_EQ(xErrno_InvalidArg, apply(offer));
  for (size_t i = 1; i < 4; ++i)
    ASSERT_EQ(xErrno_Ok, apply(a.signals[i]));
  ASSERT_EQ(xErrno_Ok, apply(a.signals.back()));
  ASSERT_EQ(xErrno_Ok, apply(offer));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(b.ice, 100 * kMs));
  EXPECT_EQ(3u, b.stats().pairs);
}

TEST_F(FilteredIceLink, BirthdayBindingIsGenerationScopedAndRollbackDropsOutstandingRequests) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 4, 2));
  auto end    = b.signals.back();
  auto stable = b.signals[b.signals.size() - 2];
  b.signalTo(a, now);
  xRtcIceInput input = {xRtcIceInputKind_BirthdayEndpoint, a.generation, 2, address(5002)};
  auto         bind  = [&] { return xRtcIceHandleEvent(a.ice, now, &input); };
  EXPECT_EQ(xErrno_InvalidState, bind());
  ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(a.ice, now, &end));
  ASSERT_NO_FATAL_FAILURE(submit(a, b.local.port));
  now += 50 * kMs;
  ASSERT_NO_FATAL_FAILURE(submit(a, 42000));
  now += 50 * kMs;
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, now));
  xRtcIceEvent request;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollEvent(a.ice, &request));
  ASSERT_EQ(xRtcIceEventKind_BindBirthday, request.kind);
  EXPECT_EQ(2u, request.bind_count);
  EXPECT_EQ(1u, request.endpoint);
  ++input.address.ip[3];
  EXPECT_EQ(xErrno_InvalidArg, bind());
  input.address = a.local;
  EXPECT_EQ(xErrno_AlreadyExists, bind());
  input.address = address(5002);
  EXPECT_EQ(xErrno_Ok, bind());
  EXPECT_EQ(xErrno_AlreadyExists, bind());
  ASSERT_EQ(xErrno_Ok, xRtcIceRollback(a.ice, now, a.generation));
  a.collect();
  EXPECT_EQ(2u, a.releases);
  for (const auto &event : a.events)
    EXPECT_NE(xRtcIceEventKind_BindBirthday, event.kind);
  ASSERT_EQ(xErrno_Ok, xRtcIceRollback(b.ice, now, b.generation));
  a.start(now, xRtcIceRole_Controlling);
  b.start(now, xRtcIceRole_Controlled);
  ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(a.ice, now, &b.signals.front()));
  EXPECT_EQ(xErrno_NotFound, xRtcIceApplyRemoteSignal(a.ice, now, &stable));
  EXPECT_EQ(xErrno_NotFound, bind());
  EXPECT_EQ(0u, a.stats().pairs);
}

TEST_F(FilteredIceLink, BirthdaySocketsRespectBackpressureAndDoNotRetryAfterSubmission) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 1, 1));
  b.signalTo(a, now);
  ASSERT_NO_FATAL_FAILURE(submit(a, b.local.port));
  now += 50 * kMs;
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, now));
  ASSERT_NO_FATAL_FAILURE(submit(a, 42000));
  now += 50 * kMs;
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, now));
  a.bind_birthday(now);
  xRtcIceWrite write;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
  EXPECT_EQ(2u, write.endpoint);
  EXPECT_EQ(42000u, write.destination.port);
  const std::vector<uint8_t> bytes(write.data, write.data + write.size);
  EXPECT_EQ(xErrno_Busy, xRtcIceSetBirthdayLimit(a.ice, 0));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Again));
  EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(a.ice, now, &write));
  xRtcIceInput ready = {xRtcIceInputKind_Writable, a.generation, 2, {}};
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleEvent(a.ice, now, &ready));
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
  EXPECT_EQ(bytes, std::vector<uint8_t>(write.data, write.data + write.size));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Ok));
  EXPECT_EQ(3u, a.stats().checks_sent);
  now = 500 * kMs;
  ASSERT_NO_FATAL_FAILURE(submit(a, b.local.port));
  now += 50 * kMs;
  ASSERT_NO_FATAL_FAILURE(submit(a, 42000));
  now += 50 * kMs;
  EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(a.ice, now, &write));
  ready.kind = xRtcIceInputKind_EndpointClosed;
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleEvent(a.ice, now, &ready));
  EXPECT_EQ(xErrno_NotFound, xRtcIceHandleEvent(a.ice, now, &ready));
  EXPECT_EQ(2u, a.stats().in_progress);
  ASSERT_EQ(xErrno_Ok, xRtcIceClose(a.ice));
  a.collect();
  EXPECT_EQ(2u, a.releases);
}

TEST_F(FilteredIceLink, PredictionAllowsTheReturnPathThroughBothFilters) {
  ASSERT_NO_FATAL_FAILURE(negotiate({1, 0}, {1, 0}));
  ASSERT_TRUE(a.selected() && b.selected());
  xRtcIcePath path;
  ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(b.ice, &path));
  EXPECT_EQ(41002u, path.remote.address.port);
  EXPECT_EQ(xRtcIceCandidateType_PeerReflexive, path.remote.type);
  EXPECT_EQ(42000u, path.local.address.port);
  std::vector<uint8_t> data{0x80, 1, 2, 3};
  for (Peer *p : {&a, &b})
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWrite(p->ice, now, data.data(), data.size()));
  ASSERT_NO_FATAL_FAILURE(drive(now));
  a.read(data);
  b.read(data);
}

TEST_F(FilteredIceLink, OrdinaryChecksAloneCannotOpenTheSameReturnPath) {
  ASSERT_NO_FATAL_FAILURE(negotiate({}, {}));
  EXPECT_EQ(xRtcIceState_Failed, a.stats().state);
  EXPECT_EQ(xRtcIceState_Failed, b.stats().state);
}

TEST_F(FilteredIceLink, OneSidedPredictionCannotOpenTheSameReturnPath) {
  ASSERT_NO_FATAL_FAILURE(negotiate({1, 0}, {}));
  EXPECT_EQ(xRtcIceState_Failed, a.stats().state);
  EXPECT_EQ(xRtcIceState_Failed, b.stats().state);
}

TEST_F(FilteredIceLink, PredictionMissesDoNotExtendTheDeadline) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({2, 0}, {2, 0}));
  left.assign(1, 45000);
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(1500 * kMs));
  EXPECT_EQ(xRtcIceState_Failed, a.stats().state);
  EXPECT_EQ(xRtcIceState_Failed, b.stats().state);
  EXPECT_EQ(1500 * kMs, now);
}

TEST_F(FilteredIceLink, BirthdayChecksReachBothEndsOfTheUnprivilegedRange) {
  ASSERT_NO_FATAL_FAILURE(gather_filtered({}, {}, 2, 2));
  ASSERT_EQ(6u, a.signals.size());
  ASSERT_EQ(xRtcIceSignalKind_Birthday, a.signals[4].kind);
  auto &offer = a.signals[4].birthday;
  ASSERT_EQ(2u, offer.count);
  offer.ports[0] = 65535;
  offer.ports[1] = 1024;
  left.assign(2, 1024);
  exchange();
  ASSERT_NO_FATAL_FAILURE(drive(1500 * kMs));
  ASSERT_TRUE(a.selected() && b.selected());
  EXPECT_EQ(3u, a.next_endpoint);
  EXPECT_EQ(1u, b.next_endpoint);
  auto targets = right.destinations(left);
  ASSERT_EQ(4u, targets.size());
  EXPECT_EQ(65535u, targets[2]);
  EXPECT_EQ(1024u, targets[3]);
  xRtcIcePath path;
  ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(b.ice, &path));
  EXPECT_EQ(1024u, path.remote.address.port);
  EXPECT_EQ(xRtcIceCandidateType_PeerReflexive, path.remote.type);
  EXPECT_EQ(42000u, path.local.address.port);
}

TEST(IceLifecycle, IdleAndClose) {
  xRtcIceTransport ice = nullptr;
  ASSERT_EQ(xErrno_Ok, xRtcIceCreate(nullptr, &ice));
  uint64_t        deadline;
  xRtcIceEvent    event;
  xRtcIceWrite    write;
  xRtcIceDatagram data;
  EXPECT_EQ(xErrno_Again, xRtcIcePollTimeout(ice, &deadline));
  EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(ice, 0, &write));
  EXPECT_EQ(xErrno_Again, xRtcIcePollRead(ice, &data));
  EXPECT_EQ(xErrno_Again, xRtcIcePollEvent(ice, &event));
  EXPECT_EQ(xErrno_Ok, xRtcIceClose(ice));
  EXPECT_EQ(xErrno_Ok, xRtcIceClose(ice));
  ASSERT_EQ(xErrno_Ok, xRtcIcePollEvent(ice, &event));
  EXPECT_EQ(xRtcIceState_Closed, event.state);
  EXPECT_EQ(xErrno_Again, xRtcIcePollEvent(ice, &event));
  xRtcIceDestroy(ice);
}

TEST(IceLifecycle, PortStrategyIsBoundedAndFixedAtFirstStart) {
  const xRtcIcePortStrategy off                  = {};
  const xRtcIcePortStrategy maximum              = {XRTC_ICE_PREDICTED_PORTS_MAX, 0};
  const xRtcIcePortStrategy too_many_predictions = {XRTC_ICE_PREDICTED_PORTS_MAX + 1, 0};
  Peer                      peer(5000);
  peer.configure(maximum);
  EXPECT_EQ(xErrno_InvalidArg, xRtcIceSetBirthdayLimit(nullptr, 0));
  EXPECT_EQ(xErrno_Ok, xRtcIceSetBirthdayLimit(peer.ice, XRTC_ICE_BIRTHDAY_MAX));
  EXPECT_EQ(xErrno_InvalidArg, xRtcIceSetBirthdayLimit(peer.ice, XRTC_ICE_BIRTHDAY_MAX + 1));
  EXPECT_EQ(xErrno_Ok, xRtcIceSetBirthdayLimit(peer.ice, 0));
  EXPECT_EQ(xErrno_InvalidArg, xRtcIceSetPortStrategy(nullptr, &off));
  EXPECT_EQ(xErrno_InvalidArg, xRtcIceSetPortStrategy(peer.ice, nullptr));
  EXPECT_EQ(xErrno_InvalidArg, xRtcIceSetPortStrategy(peer.ice, &too_many_predictions));
  EXPECT_EQ(xErrno_Ok, xRtcIceSetPortStrategy(peer.ice, &off));
  peer.start(0, xRtcIceRole_Controlling);
  EXPECT_EQ(xErrno_InvalidState, xRtcIceSetBirthdayLimit(peer.ice, 1));
  EXPECT_EQ(xErrno_InvalidState, xRtcIceSetPortStrategy(peer.ice, &maximum));
  ASSERT_EQ(xErrno_Ok, xRtcIceRollback(peer.ice, 0, peer.generation));
  EXPECT_EQ(xErrno_InvalidState, xRtcIceSetBirthdayLimit(peer.ice, 1));
  EXPECT_EQ(xErrno_InvalidState, xRtcIceSetPortStrategy(peer.ice, &maximum));
  ASSERT_EQ(xErrno_Ok, xRtcIceClose(peer.ice));
  EXPECT_EQ(xErrno_InvalidState, xRtcIceSetPortStrategy(peer.ice, &off));

  xRtcIceConfig relay = {};
  relay.policy        = xRtcIcePolicy_RelayOnly;
  Peer other(5001);
  other.configure(off, &relay);
  EXPECT_EQ(xErrno_Ok, xRtcIceSetBirthdayLimit(other.ice, 0));
  EXPECT_EQ(xErrno_InvalidArg, xRtcIceSetBirthdayLimit(other.ice, 1));
  EXPECT_EQ(xErrno_InvalidArg, xRtcIceSetPortStrategy(other.ice, &maximum));
}

TEST_F(IceLink, BirthdayNeedsObservationsFromDistinctServerAddresses) {
  a.configure({});
  ASSERT_EQ(xErrno_Ok, xRtcIceSetBirthdayLimit(a.ice, 4));
  a.start(now, xRtcIceRole_Controlling);
  a.gather_mappings(now, {41000, 42000});
  EXPECT_EQ(5u, a.signals.size());
  for (const auto &s : a.signals)
    EXPECT_NE(xRtcIceSignalKind_Birthday, s.kind);
}

TEST_F(IceLink, PredictionsAreOptInPerPeer) {
  a.start(now, xRtcIceRole_Controlling);
  a.gather_mappings(now, {41000, 41001});
  EXPECT_EQ(5u, a.signals.size());
  EXPECT_TRUE(a.ports(xRtcIceCandidateType_PredictedPort).empty());

  b.configure({2, 0});
  b.start(now, xRtcIceRole_Controlled);
  b.gather_mappings(now, {42000, 42002, 42004});
  EXPECT_EQ((std::vector<uint16_t>{42006, 42008}), b.ports(xRtcIceCandidateType_PredictedPort));
  EXPECT_EQ(8u, b.signals.size());
  EXPECT_EQ(4u, b.stats().local_candidates);
  EXPECT_EQ(3u, b.stats().mappings);
  exchange();
  EXPECT_EQ(4u, a.stats().remote_candidates);
  EXPECT_EQ(4u, a.stats().pairs);
  EXPECT_EQ(3u, b.stats().pairs);
  ASSERT_NO_FATAL_FAILURE(drive(1000 * kMs));
  EXPECT_TRUE(a.selected() && b.selected());
}

TEST(IcePortStrategy, PredictionRequiresAConsistentSequenceOnOneSocket) {
  auto check = [](const std::vector<uint16_t> &observed, const std::vector<uint16_t> &expected) {
    Peer peer(5000);
    peer.configure({3, 0});
    peer.start(0, xRtcIceRole_Controlling);
    peer.gather_mappings(0, observed);
    EXPECT_EQ(expected, peer.ports(xRtcIceCandidateType_PredictedPort));
  };
  check({42000}, {});
  check({42000, 42000}, {});
  check({42000, 43000}, {});
  check({42000, 42002, 42005}, {});
  check({42000, 42002, 42002}, {});
  check({42000, 42001, 42002}, {42003, 42004, 42005});
  check({65531, 65533}, {65535});
  check({1028, 1026}, {1024});
  check({4998, 4999}, {5001, 5002});
}

TEST_F(IceLink, PortBudgetsAreSharedButMappingSequencesArePerEndpoint) {
  a.configure({3, 0});
  a.start(now, xRtcIceRole_Controlling);
  a.input(now, xRtcIceInputKind_Endpoint, a.local);
  xRtcIceInput second = {xRtcIceInputKind_Endpoint, a.generation, 2, address(5002)};
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleEvent(a.ice, now, &second));
  a.input(now, xRtcIceInputKind_StunServer, Nat::server(1));
  a.input(now, xRtcIceInputKind_StunServer, Nat::server(2));
  a.input(now, xRtcIceInputKind_GatherDone);
  uint16_t next[] = {41000, 43000};
  for (unsigned i = 0; i < 4; ++i) {
    xRtcIceWrite write;
    ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
    ASSERT_GE(write.endpoint, 1u);
    ASSERT_LE(write.endpoint, 2u);
    auto      &port     = next[write.endpoint - 1];
    const auto response = rtc_test::binding_reply(write, address(port));
    port += write.endpoint;
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Ok));
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleRead(a.ice, now, a.generation, write.endpoint,
                                           &write.destination, response.data(), response.size()));
  }
  a.collect();
  EXPECT_EQ(6u, a.stats().local_candidates);
  EXPECT_EQ(4u, a.stats().mappings);
  auto predicted = a.ports(xRtcIceCandidateType_PredictedPort);
  ASSERT_EQ(3u, predicted.size());
  std::sort(predicted.begin(), predicted.begin() + 2);
  EXPECT_EQ(41002u, predicted[0]);
  EXPECT_EQ(43004u, predicted[1]);
  EXPECT_TRUE(predicted[2] == 41003 || predicted[2] == 43006);
  EXPECT_EQ(11u, a.signals.size());
}

TEST_F(IceLink, MissingBindingCannotBridgeAGapInThePredictionSequence) {
  a.configure({3, 0});
  a.start(now, xRtcIceRole_Controlling);
  a.input(now, xRtcIceInputKind_Endpoint, a.local);
  for (uint8_t i = 1; i <= 3; ++i)
    a.input(now, xRtcIceInputKind_StunServer, Nat::server(i));
  a.input(now, xRtcIceInputKind_GatherDone);
  for (unsigned i = 0; i < 3; ++i) {
    xRtcIceWrite write;
    ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
    auto response = rtc_test::binding_reply(write, address(41000 + i));
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Ok));
    if (i == 1) continue;
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleRead(a.ice, now, a.generation, 1, &write.destination,
                                           response.data(), response.size()));
  }
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, 5000 * kMs));
  a.collect();
  EXPECT_EQ(2u, a.stats().mappings);
  EXPECT_TRUE(a.ports(xRtcIceCandidateType_PredictedPort).empty());
  EXPECT_EQ(xRtcIceSignalKind_End, a.signals.back().kind);
}

TEST_F(IceLink, PredictedPathsRequireAuthenticatedChecksAndSurviveRestart) {
  a.configure({2, 0});
  b.configure({1, 0});
  xRtcIceSignal old = {};
  for (uint16_t round = 0; round < 2; ++round) {
    a.start(now, xRtcIceRole_Controlling);
    b.start(now, xRtcIceRole_Controlled);
    uint16_t left  = 41000 + round * 10;
    uint16_t right = 42000 + round * 10;
    a.gather_mappings(now, {left, static_cast<uint16_t>(left + 1)});
    b.gather_mappings(now, {right, static_cast<uint16_t>(right + 2)});
    a.mapped.port = left + 2;
    b.mapped.port = right + 4;
    if (!round) {
      ASSERT_EQ(7u, a.signals.size());
      old = a.signals[4];
      EXPECT_EQ(xRtcIceCandidateType_PredictedPort, old.candidate.type);
    }
    exchange();
    if (round) EXPECT_EQ(xErrno_NotFound, xRtcIceApplyRemoteSignal(b.ice, now, &old));
    for (Peer *p : {&a, &b}) {
      EXPECT_EQ(4u, p->stats().pairs);
      EXPECT_FALSE(p->selected());
    }
    ASSERT_NO_FATAL_FAILURE(drive(now + 1000 * kMs));
    for (Peer *p : {&a, &b}) {
      ASSERT_TRUE(p->selected());
      xRtcIcePath path;
      ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(p->ice, &path));
      EXPECT_EQ(xRtcIceCandidateType_PeerReflexive, path.remote.type);
      EXPECT_EQ(p->mapped.port, path.local.address.port);
      EXPECT_EQ(0u, p->stats().in_progress);
    }
    std::vector<uint8_t> data{0x81, static_cast<uint8_t>(round)};
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWrite(a.ice, now, data.data(), data.size()));
    ASSERT_NO_FATAL_FAILURE(drive(now));
    b.read(data);
  }
}

TEST_F(IceLink, OneObservationDoesNotEnableAnyPortGuesses) {
  a.configure({10, 0});
  b.configure({10, 0});
  ASSERT_EQ(xErrno_Ok, xRtcIceSetBirthdayLimit(a.ice, 512));
  ASSERT_EQ(xErrno_Ok, xRtcIceSetBirthdayLimit(b.ice, 512));
  a.start(now, xRtcIceRole_Controlling);
  b.start(now, xRtcIceRole_Controlled);
  a.gather_mappings(now, {41000});
  b.gather_mappings(now, {42000});
  for (Peer *peer : {&a, &b}) {
    ASSERT_EQ(4u, peer->signals.size());
    EXPECT_EQ(xRtcIceSignalKind_End, peer->signals.back().kind);
    EXPECT_EQ(2u, peer->stats().local_candidates);
  }
  exchange();
  EXPECT_EQ(2u, a.stats().pairs);
  EXPECT_EQ(2u, b.stats().pairs);
}

TEST_F(IceLink, LegacyPortHintDoesNotCreateACandidateOrConsumeAPrediction) {
  a.configure({1, 0});
  b.configure({1, 0});
  a.start(now, xRtcIceRole_Controlling);
  b.start(now, xRtcIceRole_Controlled);
  a.gather(now, false);
  b.gather_mappings(now, {42000, 42001});
  ASSERT_EQ(6u, b.signals.size());
  auto legacy                   = b.signals[4];
  legacy.candidate.type         = 5; // Retired native candidate kind.
  legacy.candidate.address.port = 50000;
  b.signals.insert(b.signals.begin() + 4, legacy);
  b.signalTo(a, now);
  EXPECT_EQ(3u, a.stats().remote_candidates);
  EXPECT_EQ(4u, a.stats().pairs);
  for (uint16_t port : {5001, 42001, 42000, 42002}) {
    ASSERT_NO_FATAL_FAILURE(submit(a, port));
    now += 50 * kMs;
  }
}

TEST_F(IceLink, BothEndsAndASignaledMappingAreRequiredBeforeExtraChecks) {
  a.configure({2, 0});
  b.configure({2, 0});
  a.start(now, xRtcIceRole_Controlling);
  b.start(now, xRtcIceRole_Controlled);
  b.gather_mappings(now, {42000, 42001});
  ASSERT_EQ(7u, b.signals.size());
  const auto &prediction = b.signals[4];
  auto apply = [&](const xRtcIceSignal &s) { return xRtcIceApplyRemoteSignal(a.ice, now, &s); };
  ASSERT_EQ(xErrno_Ok, apply(b.signals.front()));
  auto invalid = prediction;
  ++invalid.candidate.related.ip[3];
  EXPECT_EQ(xErrno_InvalidArg, apply(invalid));
  invalid                        = b.signals[5];
  invalid.candidate.address.port = 80;
  EXPECT_EQ(xErrno_InvalidArg, apply(invalid));
  invalid                   = prediction;
  invalid.candidate.related = {};
  EXPECT_EQ(xErrno_InvalidArg, apply(invalid));
  auto orphan                   = b.signals[5];
  orphan.candidate.related.port = 42010;
  ASSERT_EQ(xErrno_Ok, apply(orphan));
  ASSERT_EQ(xErrno_Ok, apply(prediction));
  ASSERT_EQ(xErrno_Ok, apply(prediction));
  b.signalTo(a, now);
  EXPECT_TRUE(a.stats().remote_done);
  EXPECT_EQ(0u, a.stats().pairs);
  a.input(now, xRtcIceInputKind_Endpoint, a.local);
  EXPECT_EQ(3u, a.stats().pairs);
  a.input(now, xRtcIceInputKind_GatherDone);
  EXPECT_EQ(3u, a.stats().remote_candidates);
  EXPECT_EQ(4u, a.stats().pairs);
  xRtcIceSignal end = {};
  end.kind          = xRtcIceSignalKind_End;
  std::strcpy(end.ufrag, orphan.ufrag);
  EXPECT_EQ(xErrno_Ok, apply(end));
  EXPECT_EQ(xErrno_Ok, apply(orphan));
  EXPECT_EQ(4u, a.stats().pairs);
}

TEST_F(IceLink, OrdinaryChecksKeepTheirSlotsAndPrecedePortHints) {
  xRtcIceConfig config = {};
  config.max_pairs     = 4;
  a.configure({2, 0}, &config);
  b.configure({2, 0});
  a.start(now, xRtcIceRole_Controlling);
  b.start(now, xRtcIceRole_Controlled);
  a.gather(now, false);
  b.gather_mappings(now, {42000, 42001});
  ASSERT_EQ(7u, b.signals.size());
  auto end = b.signals.back();
  b.signals.pop_back();
  b.signalTo(a, now);
  EXPECT_EQ(3u, a.stats().pairs);
  ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(a.ice, now, &end));
  EXPECT_EQ(4u, a.stats().pairs);
  for (uint16_t port : {5001, 42001, 42000, 42002}) {
    ASSERT_NO_FATAL_FAILURE(submit(a, port));
    now += 50 * kMs;
  }
  xRtcIceWrite write;
  EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(a.ice, now, &write));
  EXPECT_EQ(4u, a.stats().checks_sent);
}

TEST_F(IceLink, PortCheckRetriesOnlyLocalBackpressureAndSharesTheDeadline) {
  xRtcIceConfig config    = {};
  config.check_timeout_ms = 900;
  a.configure({1, 0}, &config);
  b.configure({1, 0});
  a.start(now, xRtcIceRole_Controlling);
  b.start(now, xRtcIceRole_Controlled);
  a.gather(now, false);
  b.gather_mappings(now, {42000, 42001});
  exchange();
  for (uint16_t port : {5001, 42001, 42000}) {
    ASSERT_NO_FATAL_FAILURE(submit(a, port));
    now += 50 * kMs;
  }
  xRtcIceWrite write;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
  EXPECT_EQ(42002u, write.destination.port);
  std::vector<uint8_t> original(write.data, write.data + write.size);
  EXPECT_EQ(xErrno_Busy, xRtcIceHandleWrite(a.ice, now, nullptr, 0));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Again));
  EXPECT_EQ(3u, a.stats().checks_sent);
  EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(a.ice, now, &write));
  a.input(now, xRtcIceInputKind_Writable);
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
  EXPECT_EQ(original, std::vector<uint8_t>(write.data, write.data + write.size));
  auto unauthenticated = rtc_test::binding_reply(write, a.local);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Ok));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleRead(a.ice, now, a.generation, 1, &write.destination,
                                         unauthenticated.data(), unauthenticated.size()));
  EXPECT_EQ(xRtcIceState_Checking, a.stats().state);
  EXPECT_FALSE(a.selected());
  now = 500 * kMs;
  for (uint16_t port : {5001, 42001, 42000}) {
    ASSERT_NO_FATAL_FAILURE(submit(a, port));
    now += 50 * kMs;
  }
  EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(a.ice, now, &write));
  EXPECT_EQ(3u, a.stats().retransmissions);
  uint64_t deadline;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollTimeout(a.ice, &deadline));
  EXPECT_EQ(900 * kMs, deadline);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, deadline));
  EXPECT_EQ(xRtcIceState_Failed, a.stats().state);
  EXPECT_EQ(0u, a.stats().in_progress);
  a.collect();
  EXPECT_EQ(1u, a.releases);
}

TEST_F(IceLink, ClosingABlockedPortAttemptReleasesItsEndpointOnce) {
  a.configure({1, 0});
  b.configure({1, 0});
  a.start(now, xRtcIceRole_Controlling);
  b.start(now, xRtcIceRole_Controlled);
  a.gather(now, false);
  b.gather_mappings(now, {42000, 42001});
  exchange();
  for (uint16_t port : {5001, 42001, 42000}) {
    ASSERT_NO_FATAL_FAILURE(submit(a, port));
    now += 50 * kMs;
  }
  xRtcIceWrite write;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
  EXPECT_EQ(42002u, write.destination.port);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Again));
  a.input(now, xRtcIceInputKind_EndpointClosed);
  EXPECT_EQ(0u, a.stats().in_progress);
  EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(a.ice, now, &write));
  xRtcIceInput late = {xRtcIceInputKind_Writable, a.generation, 1, {}};
  EXPECT_EQ(xErrno_NotFound, xRtcIceHandleEvent(a.ice, now, &late));
  EXPECT_EQ(xErrno_Ok, xRtcIceClose(a.ice));
  a.collect();
  EXPECT_EQ(1u, a.releases);
}

TEST_F(IceLink, AuthenticatedOrdinaryPathStopsExtraChecksBeforeNomination) {
  a.configure({2, 0});
  b.configure({2, 0});
  a.start(now, xRtcIceRole_Controlled);
  b.start(now, xRtcIceRole_Controlling);
  a.gather(now, false);
  b.gather_mappings(now, {42000, 42001});
  exchange();
  pump(a);
  ASSERT_EQ(1u, queue.size());
  auto request = queue.front();
  queue.clear();
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleRead(b.ice, now, b.generation, 1, &request.source,
                                         request.bytes.data(), request.bytes.size()));
  pump(b);
  ASSERT_FALSE(queue.empty());
  const auto &reply = queue.front();
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleRead(a.ice, now, a.generation, 1, &reply.source,
                                         reply.bytes.data(), reply.bytes.size()));
  EXPECT_EQ(xRtcIceState_Connected, a.stats().state);
  now = 50 * kMs;
  ASSERT_NO_FATAL_FAILURE(submit(a, 42001));
  now += 50 * kMs;
  ASSERT_NO_FATAL_FAILURE(submit(a, 42000));
  now += 50 * kMs;
  xRtcIceWrite write;
  EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(a.ice, now, &write));
  uint64_t deadline;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollTimeout(a.ice, &deadline));
  EXPECT_GT(deadline, now);
}

TEST_F(IceLink, SilentStunDoesNotBlockHostNomination) {
  start();
  ASSERT_NO_FATAL_FAILURE(connect());
  EXPECT_EQ(2U, stun_requests);
  EXPECT_LT(now, 5000 * kMs);
  for (Peer *p : {&a, &b}) {
    EXPECT_TRUE(p->stats().gathering_done);
    EXPECT_EQ(0U, p->stats().in_progress);
    EXPECT_EQ(xRtcIceState_Completed, p->stats().state);
    p->collect();
    ASSERT_EQ(1U, p->signals.size());
    EXPECT_EQ(xRtcIceSignalKind_End, p->signals[0].kind);
  }
  std::vector<uint8_t> first{0x16, 0, 0xff};
  std::vector<uint8_t> second{0x80, 1, 2};
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWrite(a.ice, now, first.data(), first.size()));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWrite(b.ice, now, second.data(), second.size()));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWrite(a.ice, now, nullptr, 0));
  drive(now);
  b.read(first);
  a.read(second);
  b.read({});
  for (Peer *p : {&a, &b}) {
    EXPECT_EQ(xErrno_Ok, xRtcIceClose(p->ice));
    p->collect();
    EXPECT_EQ(1U, p->releases);
    uint64_t at;
    EXPECT_EQ(xErrno_Again, xRtcIcePollTimeout(p->ice, &at));
  }
}

TEST_F(IceLink, CrossedInitiatorsResolveRoleAndRecoverLostCheck) {
  start(false, xRtcIceRole_Controlling);
  lose_next = true;
  ASSERT_NO_FATAL_FAILURE(connect());
  EXPECT_NE(a.stats().role, b.stats().role);
}

TEST_F(IceLink, CrossedControlledAgentsElectAControllingSide) {
  a.start(now, xRtcIceRole_Controlled);
  b.start(now, xRtcIceRole_Controlled);
  a.gather(now, false);
  b.gather(now, false);
  ASSERT_NO_FATAL_FAILURE(connect());
  EXPECT_NE(a.stats().role, b.stats().role);
}

TEST_F(IceLink, VerifiedPeerReflexiveBeatsSilentAdvertisedAddress) {
  start(false);
  b.mapped.port = 6000;
  ASSERT_NO_FATAL_FAILURE(connect());
  xRtcIcePath path;
  ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(a.ice, &path));
  EXPECT_EQ(b.mapped.port, path.remote.address.port);
  EXPECT_EQ(xRtcIceCandidateType_PeerReflexive, path.remote.type);
  ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(b.ice, &path));
  EXPECT_EQ(b.mapped.port, path.local.address.port);
  EXPECT_LT(now, 1000 * kMs);
}

TEST_F(IceLink, WaitForTrickleAcrossFamilies) {
  start(false);
  ASSERT_GE(a.signals.size(), 3U);
  ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(b.ice, now, &a.signals[0]));
  xRtcIceSignal early            = a.signals[1];
  early.candidate.address.family = 6;
  ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(b.ice, now, &early));
  now = 300 * kMs;
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(b.ice, now));
  EXPECT_EQ(xRtcIceState_Checking, b.stats().state);
  EXPECT_EQ(0U, b.stats().pairs);
  ASSERT_NO_FATAL_FAILURE(connect());
  EXPECT_EQ(2U, b.stats().remote_candidates);
}

TEST_F(IceLink, EarlyAuthenticatedCheckCreatesPairWithoutSignaledCandidate) {
  start(false);
  b.signalTo(a, now);
  pump(a);
  ASSERT_EQ(1U, queue.size());
  auto packet = queue.front();
  queue.clear();
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleRead(b.ice, now, 1, 1, &packet.source, packet.bytes.data(),
                                         packet.bytes.size()));
  EXPECT_EQ(1U, b.stats().pairs);
  EXPECT_EQ(0U, b.stats().remote_candidates);
  ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(b.ice, now, &a.signals.front()));
  drive(2000 * kMs);
  EXPECT_TRUE(a.selected());
  EXPECT_TRUE(b.selected());
}

TEST_F(IceLink, WriteResultCommitsOnceAndAgainKeepsTransaction) {
  start(false);
  exchange();
  xRtcIceWrite write;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
  std::vector<uint8_t> original(write.data, write.data + write.size);
  EXPECT_EQ(xErrno_Busy, xRtcIcePollWrite(a.ice, now, &write));
  EXPECT_EQ(xErrno_Busy, xRtcIceHandleTimeout(a.ice, now));
  EXPECT_EQ(xErrno_NotFound, xRtcIceHandleWriteResult(a.ice, now, write.id + 1, xErrno_Ok));
  EXPECT_EQ(0U, a.stats().in_progress);
  EXPECT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Again));
  EXPECT_EQ(xErrno_NotFound, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Ok));
  EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(a.ice, now, &write));
  uint64_t deadline;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollTimeout(a.ice, &deadline));
  EXPECT_GT(deadline, now);
  now = 100 * kMs;
  a.input(now, xRtcIceInputKind_Writable);
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
  EXPECT_EQ(original, std::vector<uint8_t>(write.data, write.data + write.size));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Ok));
  EXPECT_EQ(1U, a.stats().in_progress);
  ASSERT_EQ(xErrno_Ok, xRtcIcePollTimeout(a.ice, &deadline));
  EXPECT_EQ(now + 500 * kMs, deadline);
  EXPECT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, deadline));
  EXPECT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, deadline));
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, deadline, &write));
  EXPECT_EQ(original, std::vector<uint8_t>(write.data, write.data + write.size));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, deadline, write.id, xErrno_Ok));
  EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(a.ice, deadline, &write));
  EXPECT_EQ(1U, a.stats().retransmissions);
}

TEST_F(IceLink, InFlightChecksCanExceedLegacyTransactionCapacity) {
  start(false);
  ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(a.ice, now, &b.signals[0]));
  for (unsigned i = 0; i < 40; ++i) {
    xRtcIceSignal candidate          = b.signals[1];
    candidate.candidate.address.port = static_cast<uint16_t>(7000 + i);
    ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(a.ice, now, &candidate));
  }
  for (unsigned i = 0; i < 100 && a.stats().in_progress < 40; ++i) {
    pump(a);
    queue.clear();
    now += 50 * kMs;
  }
  EXPECT_EQ(40U, a.stats().in_progress);
  ASSERT_NO_FATAL_FAILURE(connect());
  EXPECT_EQ(0U, a.stats().in_progress);
}

TEST_F(IceLink, SingleBadStunResponseCannotAuthenticateACheck) {
  start(false);
  exchange();
  pump(a);
  ASSERT_EQ(1U, queue.size());
  auto request = queue.front();
  queue.clear();
  auto bytes = request.bytes;
  bytes.back() ^= 1;
  EXPECT_EQ(xErrno_Ok,
            xRtcIceHandleRead(b.ice, now, 1, 1, &request.source, bytes.data(), bytes.size()));
  EXPECT_FALSE(b.selected());
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleRead(b.ice, now, 1, 1, &request.source, request.bytes.data(),
                                         request.bytes.size()));
  xRtcIceWrite reply;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(b.ice, now, &reply));
  ASSERT_EQ(1u, reply.data[0]);
  xRtcAddress wrong = address(6001);
  EXPECT_EQ(xErrno_Ok, xRtcIceHandleRead(a.ice, now, 1, 1, &wrong, reply.data, reply.size));
  EXPECT_EQ(1U, a.stats().in_progress);
  EXPECT_EQ(xRtcIceState_Checking, a.stats().state);
  EXPECT_EQ(xErrno_Ok, xRtcIceHandleRead(a.ice, now, 1, 1, &b.local, reply.data, reply.size));
  EXPECT_EQ(xRtcIceState_Connected, a.stats().state);
  EXPECT_FALSE(a.selected());
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(b.ice, now, reply.id, xErrno_Ok));
  drive(2000 * kMs);
  EXPECT_TRUE(a.selected());
  EXPECT_TRUE(b.selected());
}

TEST_F(IceLink, InboundQueueRetainsOwnershipAcrossClose) {
  xRtcIceConfig cfg     = {};
  cfg.max_datagram_size = 2300;
  cfg.queue_capacity    = 1;
  start(false, xRtcIceRole_Controlled, &cfg);
  ASSERT_NO_FATAL_FAILURE(connect());
  std::vector<uint8_t> data(2301, 0x16);
  ASSERT_EQ(xErrno_InvalidArg, xRtcIceHandleWrite(a.ice, now, data.data(), data.size()));
  data.pop_back();
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWrite(a.ice, now, data.data(), data.size()));
  ASSERT_EQ(xErrno_Again, xRtcIceHandleWrite(a.ice, now, nullptr, 0));
  data[0] = 0x42;
  drive(now);
  xRtcIceDatagram datagram;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollRead(b.ice, &datagram));
  xRtcIceDestroy(b.ice);
  b.ice = nullptr;
  EXPECT_EQ(2300U, datagram.size);
  EXPECT_TRUE(
    std::all_of(datagram.data, datagram.data + datagram.size, [](uint8_t c) { return c == 0x16; }));
  xRtcIceDatagramRelease(&datagram);
}

TEST_F(IceLink, ConsentExpiresEvenWithABlockedWrite) {
  start(false);
  ASSERT_NO_FATAL_FAILURE(connect());
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWrite(a.ice, now, nullptr, 0));
  xRtcIceWrite blocked;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &blocked));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, blocked.id, xErrno_Again));
  uint64_t at;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollTimeout(a.ice, &at));
  EXPECT_EQ(now + 30000 * kMs, at);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, at - 1));
  EXPECT_TRUE(a.selected());
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, at));
  EXPECT_FALSE(a.selected());
  EXPECT_EQ(a.generation, a.stats().last_consent_lost);
  EXPECT_EQ(xRtcIceState_Failed, a.stats().state);
  EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(a.ice, at, &blocked));
  EXPECT_EQ(xErrno_Again, xRtcIcePollTimeout(a.ice, &at));
}

TEST_F(IceLink, RestartKeepsOldPathAndRejectsLateInputs) {
  start(false);
  ASSERT_NO_FATAL_FAILURE(connect());
  uint64_t original = now;
  a.start(now, xRtcIceRole_Controlling);
  b.start(now, xRtcIceRole_Controlled);
  xRtcIcePath old;
  ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(a.ice, &old));
  EXPECT_EQ(1U, old.generation);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWrite(a.ice, now, nullptr, 0));
  xRtcIceWrite packet;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &packet));
  EXPECT_EQ(1U, packet.generation);
  EXPECT_EQ(xErrno_Ok, xRtcIceHandleRead(b.ice, now, 1, 1, &a.local, packet.data, packet.size));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, packet.id, xErrno_Ok));
  b.read({});
  a.gather(now, false);
  b.gather(now, false);
  ASSERT_NO_FATAL_FAILURE(connect());
  EXPECT_LE(original, now);
  EXPECT_EQ(xErrno_NotFound, xRtcIceHandleRead(a.ice, now, 1, 1, &b.local, nullptr, 0));
  a.collect();
  b.collect();
  EXPECT_EQ(1U, a.releases);
  EXPECT_EQ(1U, b.releases);
}

TEST_F(IceLink, RollbackWithdrawsUnsentSignalsAndKeepsOnlyAnAuthorizedPath) {
  start(false);
  ASSERT_NO_FATAL_FAILURE(connect());
  a.collect();
  std::array<uint8_t, XRTC_ICE_SEED_SIZE> fresh = {{42}};
  ASSERT_EQ(xErrno_Ok, xRtcIceStart(a.ice, now, xRtcIceRole_Controlling, fresh.data()));
  ++a.generation;
  a.input(now, xRtcIceInputKind_Endpoint, address(6001));
  ASSERT_EQ(xErrno_NotFound, xRtcIceRollback(a.ice, now, 1));
  ASSERT_EQ(xErrno_Ok, xRtcIceRollback(a.ice, now, 2));
  a.collect();
  EXPECT_EQ(1u, a.releases);
  for (const auto &event : a.events)
    if (event.generation == 2) EXPECT_EQ(xRtcIceEventKind_Release, event.kind);
  EXPECT_EQ(1u, a.stats().generation);
  EXPECT_EQ(xRtcIceState_Completed, a.stats().state);

  ++fresh[0];
  ASSERT_EQ(xErrno_Ok, xRtcIceStart(a.ice, now, xRtcIceRole_Controlling, fresh.data()));
  ASSERT_EQ(xErrno_Ok, xRtcIceRollback(a.ice, now + 31000 * kMs, 3));
  xRtcIcePath path;
  EXPECT_EQ(xErrno_Again, xRtcIceGetSelectedPath(a.ice, &path));
  EXPECT_EQ(xRtcIceState_New, a.stats().state);
}

TEST_F(IceLink, PreviewHasNoSideEffectsAndFreshSeedsNameFreshRounds) {
  std::array<uint8_t, XRTC_ICE_SEED_SIZE> seed = {};
  seed[0]                                      = static_cast<uint8_t>(a.local.port);
  xRtcIceSignal expected;
  ASSERT_EQ(xErrno_Ok, xRtcIcePrepareCredentials(seed.data(), &expected));
  a.start(now, xRtcIceRole_Controlling);
  ASSERT_EQ(1u, a.signals.size());
  EXPECT_STREQ(expected.ufrag, a.signals[0].ufrag);
  EXPECT_STREQ(expected.password, a.signals[0].password);
  ASSERT_EQ(xErrno_Ok, xRtcIceRollback(a.ice, now, 1));
  a.start(now, xRtcIceRole_Controlled);
  ASSERT_EQ(2u, a.signals.size());
  EXPECT_STRNE(expected.ufrag, a.signals[1].ufrag);
  EXPECT_EQ(2u, a.stats().generation);
}

TEST_F(IceLink, MappingsArePublishedImmediatelyAndComparedByAddressAndPort) {
  a.configure({2, 0});
  a.start(now, xRtcIceRole_Controlling);
  a.input(now, xRtcIceInputKind_Endpoint, a.local);
  for (uint16_t port = 3478; port < 3482; ++port)
    a.input(now, xRtcIceInputKind_StunServer, address(port));
  a.input(now, xRtcIceInputKind_GatherDone);
  a.collect();
  ASSERT_EQ(2u, a.signals.size());
  for (unsigned n = 0; n < 4; ++n) {
    xRtcIceWrite write;
    ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(a.ice, now, &write));
    auto observed  = address(7000);
    observed.ip[3] = n == 3 ? 2 : 1;
    auto response  = rtc_test::binding_reply(write, observed);
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(a.ice, now, write.id, xErrno_Ok));
    if (n == 0) continue; // One server remains silent.
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleRead(a.ice, now, 1, 1, &write.destination, response.data(),
                                           response.size()));
    a.collect();
    EXPECT_EQ(n == 3 ? 4u : 3u, a.signals.size());
    EXPECT_EQ(n == 1   ? xRtcIceMapping_Unknown
              : n == 2 ? xRtcIceMapping_Consistent
                       : xRtcIceMapping_Varies,
              a.stats().mapping);
    EXPECT_FALSE(a.stats().gathering_done);
  }
  EXPECT_EQ(3u, a.stats().mappings);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, 5000 * kMs));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(a.ice, 5000 * kMs));
  a.collect();
  ASSERT_EQ(5u, a.signals.size());
  EXPECT_EQ(xRtcIceSignalKind_End, a.signals.back().kind);
}
} // namespace
