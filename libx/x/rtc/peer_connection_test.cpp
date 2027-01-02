/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "test_host_private.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <xpp/test.h>

#include <x/rtc/peer_connection.h>

namespace {
using rtc_test::Nat;

using Bytes            = std::vector<uint8_t>;
constexpr uint64_t kMs = 1000000;

// A caller compiled with the original header provides exactly this much
// storage to PollEvent and EventRelease, including in a shared-library build.
static_assert(sizeof(xRtcPeerEvent) == offsetof(xRtcPeerEvent, signal) + sizeof(xRtcSignal),
              "Channel event payloads must fit the existing signal storage");

struct Side {
  explicit Side(uint16_t base) : base(base) {}
  ~Side() {
    xRtcPeerDestroy(pc);
  }
  Side(const Side &)                                               = delete;
  Side                                    &operator=(const Side &) = delete;
  xRtcPeerConnection                       pc                      = nullptr;
  Nat                                     *nat                     = nullptr;
  uint32_t                                 last_endpoint           = 1;
  uint16_t                                 base;
  uint16_t                                 mapped          = 0;
  uint64_t                                 round           = 0;
  unsigned                                 gathers         = 0;
  unsigned                                 releases        = 0;
  unsigned                                 restarts_failed = 0;
  std::vector<xRtcChannelId>               incoming, opened, closed;
  std::vector<xRtcSignalKind>              signals;
  std::vector<std::string>                 descriptions;
  std::array<uint8_t, XRTC_PEER_SEED_SIZE> seed = {};

  xRtcAddress address(uint64_t generation) const {
    xRtcAddress addr = {};
    addr.family      = 4;
    addr.ip[0]       = 192;
    addr.ip[2]       = 2;
    addr.ip[3]       = static_cast<uint8_t>(base / 1000);
    addr.port        = static_cast<uint16_t>(base + generation);
    return addr;
  }
  xRtcPeerStats stats() const {
    xRtcPeerStats value = {};
    EXPECT_EQ(xErrno_Ok, xRtcPeerGetStats(pc, &value));
    return value;
  }
  xRtcChannelInfo channel(xRtcChannelId id) {
    xRtcChannelInfo info = {};
    EXPECT_EQ(xErrno_Ok, xRtcPeerGetChannel(pc, id, &info));
    return info;
  }
  xRtcChannelId create(const char *label = "files", bool unordered = false) {
    xRtcChannelOptions options = {};
    std::strcpy(options.label, label);
    options.unordered = unordered;
    xRtcChannelId id  = 0;
    EXPECT_EQ(xErrno_Ok, xRtcPeerCreateDataChannel(pc, &options, &id));
    return id;
  }
  xErrno commit(uint64_t now) {
    ++seed[1];
    return xRtcPeerSetLocalDescription(pc, now, seed.data(), nullptr);
  }
  bool send(uint64_t now, xRtcChannelId id, const Bytes &data, bool text = false) {
    xRtcMessage message = {id, text, data.data(), data.size()};
    return xRtcPeerHandleWrite(pc, now, &message) == xErrno_Ok;
  }
  void expect(xRtcChannelId id, const Bytes &bytes, bool text = false) {
    expectRead(id, id, bytes, text);
  }
  void expectRead(xRtcChannelId filter, xRtcChannelId id, const Bytes &bytes, bool text = false) {
    xRtcMessage message = {};
    ASSERT_EQ(xErrno_Ok, xRtcPeerPollRead(pc, filter, &message));
    EXPECT_EQ(message.channel_id, id);
    EXPECT_EQ(message.text, text);
    EXPECT_EQ(message.size, bytes.size());
    if (message.size == bytes.size() && message.size)
      EXPECT_EQ(0, std::memcmp(message.data, bytes.data(), bytes.size()));
    xRtcMessageRelease(&message);
  }
};

struct Packet {
  Side       *to;
  uint64_t    generation;
  uint32_t    endpoint;
  xRtcAddress source;
  Bytes       bytes;
};

struct Event {
  xRtcPeerEvent event = {};
  ~Event() {
    xRtcPeerEventRelease(&event);
  }
};

class RtcPeer : public xpp::test::Fixture {
protected:
  Side               a{4000}, b{5000};
  uint64_t           now = kMs;
  std::deque<Packet> network;
  bool               drop_hello         = false;
  bool               drop_data          = false;
  bool               hold_second        = false;
  bool               tamper             = false;
  bool               block              = false;
  bool               drop_old_candidate = false;
  bool               reorder_hello      = false;
  bool               replayed_hello     = false;
  bool               change_tls_id      = false;
  bool               auto_answer        = true;
  bool               defer_b_events     = false;
  uint32_t           delay              = 0;
  unsigned           dropped            = 0;

  void initialize(xRtcPeerConfig left = {}, xRtcPeerConfig right = {}) {
    a.seed[0] = 11;
    b.seed[0] = 22;
    ASSERT_EQ(xErrno_Ok, xRtcPeerCreate(&left, &a.pc));
    ASSERT_EQ(xErrno_Ok, xRtcPeerCreate(&right, &b.pc));
  }

  void gather(Side &side, uint64_t generation) {
    ++side.gathers;
    side.round         = generation;
    xRtcIceInput input = {xRtcIceInputKind_Endpoint, generation, 1, side.address(generation)};
    ASSERT_EQ(xErrno_Ok, xRtcPeerHandleEvent(side.pc, now, &input));
    if (side.nat) {
      input.kind = xRtcIceInputKind_StunServer;
      for (uint8_t i = 1; i <= 2; ++i) {
        input.address = Nat::server(i);
        ASSERT_EQ(xErrno_Ok, xRtcPeerHandleEvent(side.pc, now, &input));
      }
    }
    input.kind = xRtcIceInputKind_GatherDone;
    ASSERT_EQ(xErrno_Ok, xRtcPeerHandleEvent(side.pc, now, &input));
  }

  void signal(Side &from, Side &to, xRtcSignal s) {
    from.signals.push_back(s.kind);
    std::string text(s.data ? s.data : "", s.size);
    if (from.nat) EXPECT_EQ(std::string::npos, text.find("xpp-random "));
    const char *extension = "xpp-birthday varies/";
    auto        birthday  = text.find(extension);
    if (from.nat && birthday != std::string::npos) {
      unsigned port = 0;
      ASSERT_EQ(1, std::sscanf(text.c_str() + birthday + std::strlen(extension), "%*u,%u", &port));
      ASSERT_LE(port, UINT16_MAX);
      from.nat->assign(3, static_cast<uint16_t>(port));
    }
    if (s.kind == xRtcSignalKind_Offer || s.kind == xRtcSignalKind_Answer) {
      from.descriptions.push_back(text);
      if (change_tls_id) {
        auto pos = text.find("a=tls-id:");
        ASSERT_NE(pos, std::string::npos);
        pos += std::strlen("a=tls-id:");
        text[pos] = text[pos] == 'a' ? 'b' : 'a';
        s.data    = text.c_str();
      }
      if (tamper) {
        const std::string prefix = "a=fingerprint:sha-256 ";
        auto              pos    = text.find(prefix);
        ASSERT_NE(pos, std::string::npos);
        pos += prefix.size();
        text[pos] = text[pos] == '1' ? '2' : '1';
        s.data    = text.c_str();
      }
    }
    if (s.kind == xRtcSignalKind_Candidate && from.mapped && drop_old_candidate) return;
    ASSERT_EQ(xErrno_Ok, xRtcPeerApplyRemoteSignal(to.pc, now, &s)) << s.kind << " " << text;
    if (s.kind == xRtcSignalKind_Offer && auto_answer) ASSERT_EQ(xErrno_Ok, to.commit(now));
  }

  void events(Side &from, Side &to, bool &progress) {
    for (size_t n = 0; n < 100 + XRTC_ICE_BIRTHDAY_MAX; ++n) {
      Event value;
      auto &e  = value.event;
      auto  rc = xRtcPeerPollEvent(from.pc, &e);
      if (rc == xErrno_Again) return;
      ASSERT_EQ(xErrno_Ok, rc);
      progress = true;
      switch (e.kind) {
      case xRtcPeerEventKind_Signal:
        signal(from, to, e.signal);
        break;
      case xRtcPeerEventKind_Gather:
        gather(from, e.generation);
        break;
      case xRtcPeerEventKind_BindBirthday: {
        ASSERT_EQ(1u, e.endpoint);
        for (uint32_t i = 0; i < e.bind_count; ++i) {
          auto local = from.address(e.generation);
          local.port += ++from.last_endpoint;
          xRtcIceInput input = {xRtcIceInputKind_BirthdayEndpoint, e.generation, from.last_endpoint,
                                local};
          ASSERT_EQ(xErrno_Ok, xRtcPeerHandleEvent(from.pc, now, &input));
        }
        break;
      }
      case xRtcPeerEventKind_IncomingChannel:
        from.incoming.push_back(e.channel_id);
        break;
      case xRtcPeerEventKind_ChannelOpen:
        from.opened.push_back(e.channel_id);
        break;
      case xRtcPeerEventKind_ChannelClosed:
        from.closed.push_back(e.channel_id);
        break;
      case xRtcPeerEventKind_RestartFailed:
        ++from.restarts_failed;
        break;
      case xRtcPeerEventKind_Release:
        ++from.releases;
        break;
      }
      if (xpp::test::has_fatal_failure()) return;
    }
    FAIL() << "Event poll did not become idle";
  }

  void outgoing(Side &from, Side &to, bool &progress) {
    for (unsigned i = 0; i < 512; ++i) {
      xRtcIceWrite packet = {};
      auto         rc     = xRtcPeerPollWrite(from.pc, now, &packet);
      if (rc == xErrno_Again) return;
      if (rc && from.stats().state.connection == xRtcConnectionState_Failed) return;
      ASSERT_EQ(xErrno_Ok, rc);
      if (from.nat) {
        rtc_test::Datagram wire;
        bool               routed = from.nat->send(packet, wire);
        ASSERT_EQ(xErrno_Ok, xRtcPeerHandleWriteResult(from.pc, now, packet.id, xErrno_Ok));
        progress = true;
        if (!routed) continue;
        for (Side *side : {&from, &to}) {
          if (auto endpoint = side->nat->destination(wire)) {
            network.push_back({side, side->round, endpoint, wire.source, std::move(wire.bytes)});
            break;
          }
        }
        continue;
      }
      Bytes    data(packet.data, packet.data + packet.size);
      uint16_t dest       = packet.destination.port;
      uint64_t generation = packet.generation;
      if (block && data[0] == 23) {
        block = false;
        EXPECT_EQ(xErrno_Busy, xRtcPeerClose(from.pc, now));
        EXPECT_EQ(xErrno_NotFound,
                  xRtcPeerHandleWriteResult(from.pc, now, packet.id + 1, xErrno_Ok));
        ASSERT_EQ(xErrno_Ok, xRtcPeerHandleWriteResult(from.pc, now, packet.id, xErrno_Again));
        ASSERT_EQ(xErrno_Again, xRtcPeerPollWrite(from.pc, now, &packet));
        xRtcIceInput input = {xRtcIceInputKind_Writable, generation, 1, {}};
        ASSERT_EQ(xErrno_Ok, xRtcPeerHandleEvent(from.pc, now, &input));
        ASSERT_EQ(xErrno_Ok, xRtcPeerPollWrite(from.pc, now, &packet));
        EXPECT_EQ(data, Bytes(packet.data, packet.data + packet.size));
      }
      ASSERT_EQ(xErrno_Ok, xRtcPeerHandleWriteResult(from.pc, now, packet.id, xErrno_Ok));
      progress = true;
      if (hold_second && generation > 1) continue;
      if ((drop_hello && data[0] == 22) || (drop_data && data[0] == 23)) {
        drop_hello = drop_data = false;
        ++dropped;
        continue;
      }
      uint16_t offset = to.mapped ? to.mapped : to.base;
      if (dest <= offset || dest > offset + to.round) continue;
      auto source = from.address(generation);
      if (from.mapped) source.port = static_cast<uint16_t>(from.mapped + generation);
      Packet value{&to, static_cast<uint64_t>(dest - offset), 1, source, std::move(data)};
      if (reorder_hello && value.bytes[0] == 22 && value.bytes.size() >= 26 &&
          value.bytes[13] == 1 && !to.stats().state.has_path) {
        network.push_front(std::move(value));
        reorder_hello  = false;
        replayed_hello = true;
      } else
        network.push_back(std::move(value));
    }
    FAIL() << "Write poll did not become idle";
  }

  void step() {
    bool progress = false;
    ASSERT_NO_FATAL_FAILURE(events(a, b, progress));
    if (!defer_b_events) ASSERT_NO_FATAL_FAILURE(events(b, a, progress));
    ASSERT_NO_FATAL_FAILURE(outgoing(a, b, progress));
    ASSERT_NO_FATAL_FAILURE(outgoing(b, a, progress));
    if (!network.empty()) now += delay * kMs;
    while (!network.empty()) {
      Packet packet = std::move(network.front());
      network.pop_front();
      auto &to    = *packet.to;
      auto  stats = to.stats();
      if (stats.state.connection >= xRtcConnectionState_Failed) continue;
      auto rc = xRtcPeerHandleRead(to.pc, now, packet.generation, packet.endpoint, &packet.source,
                                   packet.bytes.data(), packet.bytes.size());
      if (rc != xErrno_NotFound && !(tamper && to.stats().state.failed_stage == xRtcStage_Dtls))
        ASSERT_EQ(xErrno_Ok, rc) << static_cast<unsigned>(packet.bytes[0]) << " to " << to.base
                                 << " at " << now;
    }
    if (progress) return;
    uint64_t due = UINT64_MAX;
    for (auto side : {&a, &b}) {
      uint64_t t;
      if (!xRtcPeerPollTimeout(side->pc, &t)) due = std::min(due, t);
    }
    ASSERT_NE(due, UINT64_MAX) << "No further input or timers";
#ifdef XRTC_TLS_OPENSSL
    if (dropped && !a.stats().association && due > now)
      std::this_thread::sleep_for(std::chrono::nanoseconds(due - now + 2 * kMs));
#endif
    now = std::max(now + 1, due);
    for (auto side : {&a, &b}) {
      auto rc = xRtcPeerHandleTimeout(side->pc, now);
      if (!tamper) ASSERT_EQ(xErrno_Ok, rc) << side->base << " at " << now;
    }
  }

  template <class Condition> void until(Condition ready) {
    for (int n = 0; n < 2500; ++n) {
      if (ready()) return;
      step();
      if (xpp::test::has_fatal_failure()) return;
    }
    FAIL() << "No progress at " << now << ", states " << a.stats().state.connection << " "
           << b.stats().state.connection << ", ICE " << a.stats().state.ice << " "
           << b.stats().state.ice;
  }

  void link() {
    ASSERT_EQ(xErrno_Ok, a.commit(now));
    ASSERT_NO_FATAL_FAILURE(until([&] { return !a.opened.empty() && !b.incoming.empty(); }));
    EXPECT_EQ(a.stats().state.connection, xRtcConnectionState_Connected);
    EXPECT_EQ(b.stats().state.connection, xRtcConnectionState_Connected);
    EXPECT_TRUE(a.stats().state.has_path && b.stats().state.has_path);
  }
};

class RtcPeerBehindNat : public RtcPeer, public xpp::test::WithParam<xRtcSignalingMode> {};

TEST_P(RtcPeerBehindNat, ServerReflexiveExtensionsReachAFilteredDataChannel) {
  xRtcPeerConfig config = {};
  config.signaling      = param();
  initialize(config, config);
  Nat left(1, 41000, Nat::Mapping::PerDestination);
  Nat right(2, 42000, Nat::Mapping::Independent);
  a.nat                     = &left;
  b.nat                     = &right;
  xRtcIcePortStrategy ports = {2, 0};
  EXPECT_EQ(xErrno_InvalidArg, xRtcPeerSetPortStrategy(nullptr, &ports));
  EXPECT_EQ(xErrno_InvalidArg, xRtcPeerSetPortStrategy(a.pc, nullptr));
  for (auto *side : {&a, &b})
    ASSERT_EQ(xErrno_Ok, xRtcPeerSetPortStrategy(side->pc, &ports));
  auto id = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  EXPECT_EQ(xErrno_InvalidState, xRtcPeerSetPortStrategy(a.pc, &ports));
  EXPECT_EQ(41002u, b.stats().state.path.remote.address.port);
  EXPECT_EQ(xRtcIceCandidateType_PeerReflexive, b.stats().state.path.remote.type);
  EXPECT_EQ(42000u, a.stats().state.path.remote.address.port);
  EXPECT_EQ(3u, b.stats().ice.remote_candidates);
  if (param() == xRtcSignalingMode_Complete) {
    ASSERT_EQ(1u, a.signals.size());
    ASSERT_EQ(1u, a.descriptions.size());
    const auto &offer = a.descriptions.front();
    EXPECT_NE(std::string::npos, offer.find("xpp-predicted 41002,41003"));
    EXPECT_EQ(std::string::npos, offer.find("41002 typ "));
  } else {
    // Description, host, two mappings, one update, end.
    EXPECT_EQ(6u, a.signals.size());
    EXPECT_EQ(xRtcSignalKind_EndOfCandidates, a.signals.back());
  }
  const Bytes message{1, 3, 5, 7};
  ASSERT_TRUE(a.send(now, id, message));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 1; }));
  b.expect(b.incoming[0], message);
  ASSERT_TRUE(b.send(now, b.incoming[0], message));
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.stats().received_messages == 1; }));
  a.expect(id, message);
}

TEST_P(RtcPeerBehindNat, BirthdaySocketCarriesDtlsAndBidirectionalMessages) {
  xRtcPeerConfig config = {};
  config.signaling      = param();
  initialize(config, config);
  // The answerer has varying mappings here, reversing the native ICE fixture.
  Nat left(1, 41000, Nat::Mapping::Independent);
  Nat right(2, 42000, Nat::Mapping::PerDestination);
  a.nat = &left;
  b.nat = &right;
  ASSERT_EQ(xErrno_Ok, xRtcPeerSetBirthdayLimit(a.pc, 256));
  ASSERT_EQ(xErrno_InvalidArg, xRtcPeerSetBirthdayLimit(b.pc, 513));
  ASSERT_EQ(xErrno_Ok, xRtcPeerSetBirthdayLimit(b.pc, 512));
  auto id = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  EXPECT_EQ(xErrno_InvalidState, xRtcPeerSetBirthdayLimit(b.pc, 0));
  EXPECT_EQ(1u, a.last_endpoint);
  // The second socket wins in the first batch. Both sides stop growing
  // the checklist even though they negotiated a much larger budget.
  EXPECT_EQ(5u, b.last_endpoint);
  EXPECT_EQ(7u, a.stats().ice.pairs);
  EXPECT_EQ(6u, b.stats().ice.pairs);
  EXPECT_EQ(3u, b.stats().state.path.endpoint);
  EXPECT_EQ(xRtcIceCandidateType_PeerReflexive, a.stats().state.path.remote.type);
  EXPECT_EQ(a.stats().state.path.remote.address.port, b.stats().state.path.local.address.port);
  EXPECT_EQ(3u, a.stats().ice.remote_candidates);
  EXPECT_EQ(2u, b.stats().ice.remote_candidates);
  if (param() == xRtcSignalingMode_Complete) {
    ASSERT_EQ(1u, a.signals.size());
    ASSERT_EQ(1u, b.signals.size());
    EXPECT_NE(std::string::npos, a.descriptions.front().find("xpp-birthday stable/32 "
                                                             "xpp-birthday-limit 256"));
    EXPECT_NE(std::string::npos, b.descriptions.front().find("xpp-birthday varies/"));
    EXPECT_NE(std::string::npos, b.descriptions.front().find("xpp-birthday-limit 512"));
  } else {
    EXPECT_EQ(5u, a.signals.size());
    EXPECT_EQ(6u, b.signals.size());
    EXPECT_EQ(xRtcSignalKind_EndOfCandidates, b.signals.back());
  }
  Bytes payload(8000, 0x81);
  ASSERT_TRUE(a.send(now, id, payload));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 1; }));
  b.expect(b.incoming[0], payload);
  ASSERT_TRUE(b.send(now, b.incoming[0], payload));
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.stats().received_messages == 1; }));
  a.expect(id, payload);
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.releases == 4; }));
  EXPECT_EQ(5u, b.last_endpoint);
  EXPECT_EQ(3u, b.stats().state.path.endpoint);
  EXPECT_EQ(0u, a.releases);
}

INSTANTIATE_TEST_SUITE_P(Signaling, RtcPeerBehindNat,
                         xpp::test::values(xRtcSignalingMode_Trickle, xRtcSignalingMode_Complete));

TEST_F(RtcPeer, TrickleDataAndOwnedMessages) {
  initialize();
  EXPECT_EQ(xErrno_InvalidState, a.commit(now));
  auto local = a.create();
  EXPECT_TRUE(a.stats().state.negotiation_needed);
  EXPECT_FALSE(a.channel(local).has_stream);
  EXPECT_EQ(xErrno_Again, xRtcPeerCanWrite(a.pc, local, 0));
  ASSERT_NO_FATAL_FAILURE(link());
  std::vector<xRtcSignalKind> expected = {xRtcSignalKind_Offer, xRtcSignalKind_Candidate,
                                          xRtcSignalKind_EndOfCandidates};
  EXPECT_EQ(expected, a.signals);
  expected[0] = xRtcSignalKind_Answer;
  EXPECT_EQ(expected, b.signals);
  auto remote = b.incoming[0];
  EXPECT_EQ(1u, a.channel(local).stream % 2);
  EXPECT_EQ(a.channel(local).stream, b.channel(remote).stream);
  EXPECT_STREQ("files", b.channel(remote).options.label);
  ASSERT_TRUE(a.send(now, local, {}, true));
  ASSERT_TRUE(a.send(now, local, {}));
  Bytes body(16384);
  for (size_t i = 0; i < body.size(); ++i)
    body[i] = static_cast<uint8_t>(i * 31);
  block = true;
  ASSERT_TRUE(a.send(now, local, body));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().queued_incoming_messages == 3; }));
  EXPECT_FALSE(block);
  b.expect(remote, {}, true);
  b.expect(remote, {});
  b.expect(remote, body);
  ASSERT_TRUE(b.send(now, remote, body));
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.stats().queued_incoming_messages == 1; }));
  xRtcMessage owned = {};
  ASSERT_EQ(xErrno_Ok, xRtcPeerPollRead(a.pc, local, &owned));
  xRtcPeerDestroy(a.pc);
  a.pc = nullptr;
  ASSERT_EQ(body.size(), owned.size);
  EXPECT_EQ(body, Bytes(owned.data, owned.data + owned.size));
  xRtcMessageRelease(&owned);
}

TEST_F(RtcPeer, RemotePacketizationIsIndependentOfLocalSendMtu) {
  xRtcPeerConfig left = {}, right = {};
  left.ice.max_datagram_size  = 1225;
  right.ice.max_datagram_size = 800;
  initialize(left, right);
  auto id = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  EXPECT_EQ(800u, b.stats().state.path.max_datagram_size);
  ASSERT_TRUE(a.send(now, id, Bytes(16384, 9)));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 1; }));
  b.expect(b.incoming[0], Bytes(16384, 9));
}

TEST_F(RtcPeer, CompleteDescriptionAndRemoteMessageLimit) {
  xRtcPeerConfig cfg     = {};
  cfg.signaling          = xRtcSignalingMode_Complete;
  xRtcPeerConfig right   = cfg;
  right.max_message_size = 8;
  initialize(cfg, right);
  auto id = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  ASSERT_EQ(1u, a.signals.size());
  ASSERT_EQ(1u, b.signals.size());
  for (auto side : {&a, &b}) {
    ASSERT_EQ(1u, side->descriptions.size());
    EXPECT_NE(std::string::npos, side->descriptions[0].find("a=candidate:"));
    EXPECT_NE(std::string::npos, side->descriptions[0].find("a=end-of-candidates"));
  }
  EXPECT_EQ(8u, a.stats().max_send_size);
  EXPECT_EQ(xErrno_InvalidArg, xRtcPeerCanWrite(a.pc, id, 9));
  EXPECT_TRUE(a.send(now, id, Bytes(8, 3)));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 1; }));
  b.expect(b.incoming[0], Bytes(8, 3));
}

TEST_F(RtcPeer, BothFingerprintsGateSctp) {
  initialize();
  auto left  = a.create();
  auto right = b.create();
  tamper     = true;
  ASSERT_EQ(xErrno_Ok, a.commit(now));
  ASSERT_NO_FATAL_FAILURE(until([&] {
    return a.stats().state.failed_stage == xRtcStage_Dtls ||
           b.stats().state.failed_stage == xRtcStage_Dtls;
  }));
  for (auto side : {&a, &b}) {
    EXPECT_EQ(0u, side->stats().sctp_packets_sent);
    EXPECT_EQ(0u, side->stats().association);
    EXPECT_TRUE(side->opened.empty());
    auto state = side->stats().state;
    if (state.connection != xRtcConnectionState_Failed) continue;
    auto id = side == &a ? left : right;
    EXPECT_EQ(xRtcChannelState_Failed, side->channel(id).state);
    unsigned closed = 0;
    for (;;) {
      Event event;
      auto  rc = xRtcPeerPollEvent(side->pc, &event.event);
      if (rc == xErrno_Again) break;
      ASSERT_EQ(xErrno_Ok, rc);
      if (event.event.kind != xRtcPeerEventKind_ChannelClosed) continue;
      EXPECT_EQ(id, event.event.channel_id);
      EXPECT_EQ(state.error, event.event.error);
      EXPECT_EQ(xRtcStage_Dtls, event.event.failed_stage);
      ++closed;
    }
    EXPECT_EQ(1u, closed);
  }
}

TEST_F(RtcPeer, ClientHelloCanPrecedeNominationResponse) {
  initialize();
  reorder_hello = true;
  auto id       = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  EXPECT_TRUE(replayed_hello);
  EXPECT_LT(now, 1000 * kMs);
  ASSERT_TRUE(a.send(now, id, {1}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 1; }));
}

TEST_F(RtcPeer, ClosingLastUncommittedChannelWithdrawsInitialNegotiation) {
  initialize();
  auto       id    = a.create();
  xRtcSignal draft = {};
  ASSERT_EQ(xErrno_Ok, xRtcPeerCreateDescription(a.pc, now, a.seed.data(), &draft));
  EXPECT_EQ(xErrno_Ok, xRtcPeerCloseChannel(a.pc, id));
  EXPECT_FALSE(a.stats().state.negotiation_needed);
  EXPECT_EQ(xErrno_InvalidState, xRtcPeerSetLocalDescription(a.pc, now, nullptr, &draft));
  EXPECT_EQ(xErrno_InvalidState, a.commit(now));
  xRtcSignalRelease(&draft);
}

TEST_F(RtcPeer, FirstClientHelloLossRetransmitsWithoutInput) {
  initialize();
  drop_hello = true;
  auto id    = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  EXPECT_EQ(1u, dropped);
  EXPECT_TRUE(a.send(now, id, {1, 2, 3}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 1; }));
  b.expect(b.incoming[0], {1, 2, 3});
}

TEST_F(RtcPeer, DataRetransmissionBackpressureAndSlowReceiver) {
  xRtcPeerConfig cfg        = {};
  cfg.max_incoming_messages = 1;
  cfg.max_buffered_bytes    = 16384;
  cfg.ice.queue_capacity    = 1;
  initialize(cfg, cfg);
  auto id = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  drop_data = true;
  ASSERT_TRUE(a.send(now, id, Bytes(16384, 1)));
  EXPECT_EQ(xErrno_Again, xRtcPeerCanWrite(a.pc, id, 1));
  ASSERT_NO_FATAL_FAILURE(until([&] { return !a.channel(id).buffered_bytes; }));
  EXPECT_EQ(1u, dropped);
  EXPECT_GT(a.stats().sctp_retransmissions, 0u);
  for (uint8_t i = 2; i < 10; ++i)
    ASSERT_TRUE(a.send(now, id, {i}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return !a.channel(id).buffered_bytes; }));
  ASSERT_EQ(1u, b.stats().queued_incoming_messages);
  auto remote = b.incoming[0];
  b.expect(remote, Bytes(16384, 1));
  for (uint8_t i = 2; i < 10; ++i)
    b.expect(remote, {i});
  EXPECT_EQ(9u, b.stats().received_messages);

  // Several reassembled messages are still behind the single receive slot
  // when the host closes. Draining the tail needs no further network input.
  for (uint8_t i = 10; i < 14; ++i)
    ASSERT_TRUE(a.send(now, id, {i}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return !a.channel(id).buffered_bytes; }));
  ASSERT_EQ(xErrno_Ok, xRtcPeerClose(b.pc, now));
  for (uint8_t i = 10; i < 14; ++i) {
    ASSERT_EQ(1u, b.stats().queued_incoming_messages);
    ASSERT_NO_FATAL_FAILURE(b.expect(remote, {i}));
  }
  EXPECT_EQ(0u, b.stats().queued_incoming_messages);
  EXPECT_EQ(13u, b.stats().received_messages);
  EXPECT_EQ(xRtcChannelState_Closed, b.channel(remote).state);
}

TEST_F(RtcPeer, FullReceiveQueueAllowsOtherStreamsToOpenInBothDirections) {
  xRtcPeerConfig right        = {};
  right.max_incoming_messages = 1;
  initialize({}, right);
  auto bulk = a.create("bulk");
  ASSERT_NO_FATAL_FAILURE(link());
  auto remote = b.incoming.front();
  // The first message fills the application queue. The second is already
  // acknowledged and precedes the next DCEP exchange in SCTP delivery order.
  ASSERT_TRUE(a.send(now, bulk, {1}));
  ASSERT_TRUE(a.send(now, bulk, {2}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return !a.channel(bulk).buffered_bytes; }));
  ASSERT_EQ(1u, b.stats().queued_incoming_messages);
  auto control = a.create("control");
  auto reverse = b.create("reverse");
  ASSERT_NO_FATAL_FAILURE(until([&] {
    return b.incoming.size() == 2 && a.incoming.size() == 1 &&
           a.channel(control).state == xRtcChannelState_Open &&
           b.channel(reverse).state == xRtcChannelState_Open;
  }));
  EXPECT_EQ(1u, b.stats().queued_incoming_messages);
  b.expect(remote, {1});
  b.expect(remote, {2});
  EXPECT_EQ(2u, b.stats().received_messages);
}

TEST_F(RtcPeer, BacklogDoesNotAdvertiseTemporaryReceiveCredit) {
  xRtcPeerConfig right        = {};
  right.max_incoming_bytes    = 4;
  right.max_incoming_messages = 1;
  initialize({}, right);
  auto local = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  ASSERT_TRUE(a.send(now, local, {1, 2, 3, 4}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return !a.channel(local).buffered_bytes; }));
  auto sent = b.stats().sctp_packets_sent;
  ASSERT_TRUE(a.send(now, local, {5, 6, 7, 8}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return !a.channel(local).buffered_bytes; }));
  // One new DATA fills the SCTP window. It must produce one zero-window
  // SACK, without advertising space while transferring the payload to DCEP.
  EXPECT_EQ(sent + 1, b.stats().sctp_packets_sent);
  EXPECT_EQ(1u, b.stats().queued_incoming_messages);
  EXPECT_EQ(4u, b.stats().queued_incoming_bytes);
  ASSERT_NO_FATAL_FAILURE(b.expect(b.incoming.front(), {1, 2, 3, 4}));
  EXPECT_EQ(sent + 2, b.stats().sctp_packets_sent);
  ASSERT_NO_FATAL_FAILURE(b.expect(b.incoming.front(), {5, 6, 7, 8}));
  EXPECT_EQ(0u, b.stats().queued_incoming_bytes);
}

TEST_F(RtcPeer, TargetedAndWildcardReadsShareOneOrderedBudget) {
  xRtcPeerConfig right        = {};
  right.max_incoming_bytes    = 4;
  right.max_incoming_messages = 2;
  initialize({}, right);
  auto bulk = a.create("bulk");
  ASSERT_NO_FATAL_FAILURE(link());
  auto other = a.create("other");
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.opened.size() == 2 && b.incoming.size() == 2; }));
  auto first = b.incoming[0], second = b.incoming[1];
  ASSERT_TRUE(a.send(now, bulk, {1, 2, 3, 4}));
  ASSERT_TRUE(a.send(now, bulk, {}, true));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 2; }));
  EXPECT_EQ(2u, b.stats().queued_incoming_messages);
  EXPECT_EQ(4u, b.stats().queued_incoming_bytes);

  // The backlog uses exactly four wire bytes, including both empty PPIDs.
  ASSERT_TRUE(a.send(now, other, {}));
  ASSERT_TRUE(a.send(now, bulk, {5, 6}));
  ASSERT_TRUE(a.send(now, other, {}, true));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 5; }));
  const auto sent = a.stats().sctp_packets_sent;
  ASSERT_TRUE(a.send(now, bulk, {7}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.stats().sctp_packets_sent > sent; }));
  ASSERT_NO_FATAL_FAILURE(step());
  EXPECT_EQ(5u, b.stats().received_messages);
  ASSERT_NO_FATAL_FAILURE(b.expect(second, {}));
  EXPECT_EQ(2u, b.stats().queued_incoming_messages);
  EXPECT_EQ(4u, b.stats().queued_incoming_bytes);
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 6; }));
  ASSERT_NO_FATAL_FAILURE(b.expectRead(0, first, {1, 2, 3, 4}));
  EXPECT_EQ(2u, b.stats().queued_incoming_messages);
  EXPECT_EQ(2u, b.stats().queued_incoming_bytes);
  ASSERT_NO_FATAL_FAILURE(b.expectRead(0, first, {}, true));
  ASSERT_NO_FATAL_FAILURE(b.expectRead(0, first, {5, 6}));
  ASSERT_NO_FATAL_FAILURE(b.expectRead(0, second, {}, true));
  ASSERT_NO_FATAL_FAILURE(b.expectRead(0, first, {7}));
  EXPECT_EQ(0u, b.stats().queued_incoming_messages);
  EXPECT_EQ(0u, b.stats().queued_incoming_bytes);
  xRtcMessage empty = {};
  EXPECT_EQ(xErrno_Again, xRtcPeerPollRead(b.pc, 0, &empty));
}

TEST_F(RtcPeer, PeerReflexivePortChangeWithAndWithoutAdvertisedAddress) {
  for (unsigned i = 0; i < 4; ++i) {
    SCOPED_TRACE(i);
    initialize();
    delay              = 80;
    auto &changed      = (i & 1) ? a : b;
    changed.mapped     = 8000;
    drop_old_candidate = (i & 2) != 0;
    const auto before  = now;
    auto       id      = a.create();
    ASSERT_NO_FATAL_FAILURE(link());
    EXPECT_LT(now - before, 10000 * kMs);
    EXPECT_EQ(8001u, ((i & 1) ? b : a).stats().state.path.remote.address.port);
    ASSERT_TRUE(a.send(now, id, {1, 2, 3}));
    ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 1; }));
    b.expect(b.incoming[0], {1, 2, 3});
    ASSERT_TRUE(b.send(now, b.incoming[0], {3, 2, 1}));
    ASSERT_NO_FATAL_FAILURE(until([&] { return a.stats().received_messages == 1; }));
    a.expect(id, {3, 2, 1});
    for (auto side : {&a, &b}) {
      xRtcPeerDestroy(side->pc);
      side->pc = nullptr;
      side->opened.clear();
      side->incoming.clear();
      side->mapped = 0;
    }
  }
}

TEST_F(RtcPeer, SameLabelIndependentStreamsResetAndTail) {
  initialize();
  auto first   = a.create();
  auto second  = a.create("files", true);
  auto reverse = b.create();
  ASSERT_NO_FATAL_FAILURE(link());
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.opened.size() == 3 && b.opened.size() == 3; }));
  ASSERT_EQ(2u, b.incoming.size());
  ASSERT_EQ(1u, a.incoming.size());
  const auto old = a.channel(first);
  EXPECT_NE(old.stream, a.channel(second).stream);
  EXPECT_TRUE(a.channel(second).options.unordered);
  EXPECT_EQ(0u, b.channel(reverse).stream % 2);
  ASSERT_TRUE(a.send(now, first, {1}));
  ASSERT_TRUE(a.send(now, second, {2}));
  ASSERT_EQ(xErrno_Ok, xRtcPeerCloseChannel(a.pc, first));
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.closed.size() == 1 && b.closed.size() == 1; }));
  EXPECT_EQ(first, a.closed[0]);
  b.expect(b.closed[0], {1});
  auto remaining = b.incoming[0] == b.closed[0] ? b.incoming[1] : b.incoming[0];
  b.expect(remaining, {2});
  auto reopened = a.create();
  ASSERT_NE(first, reopened);
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.opened.size() == 4 && b.incoming.size() == 3; }));
  EXPECT_EQ(old.stream, a.channel(reopened).stream);
  EXPECT_NE(xErrno_Ok, xRtcPeerCanWrite(a.pc, first, 1));
  EXPECT_EQ(1u, a.gathers);
  ASSERT_TRUE(a.send(now, reopened, {3}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 3; }));
  b.expect(b.incoming.back(), {3});
}

TEST_F(RtcPeer, DelayedIncomingEventSurvivesCloseAndStreamReuse) {
  initialize();
  a.create("first");
  ASSERT_NO_FATAL_FAILURE(link());
  // A driver drains a batch of reads before polling events. Let the wire
  // run through both resets and a new OPEN on the same stream in that gap.
  defer_b_events        = true;
  const char *old_label = "old channel before stream reset";
  auto        old       = a.create(old_label);
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.channel(old).state == xRtcChannelState_Open; }));
  const auto stream = a.channel(old).stream;
  ASSERT_TRUE(a.send(now, old, {1}));
  ASSERT_EQ(xErrno_Ok, xRtcPeerCloseChannel(a.pc, old));
  ASSERT_NO_FATAL_FAILURE(until([&] { return !a.closed.empty(); }));
  auto fresh = a.create("fresh");
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.channel(fresh).state == xRtcChannelState_Open; }));
  ASSERT_EQ(stream, a.channel(fresh).stream);
  ASSERT_TRUE(a.send(now, fresh, {2}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 2; }));
  xRtcChannelId previous = 0, current = 0;
  unsigned      closed = 0, readable = 0;
  for (;;) {
    Event value;
    auto &event = value.event;
    auto  rc    = xRtcPeerPollEvent(b.pc, &event);
    if (rc == xErrno_Again) break;
    ASSERT_EQ(xErrno_Ok, rc);
    if (event.kind == xRtcPeerEventKind_IncomingChannel) {
      xRtcChannelInfo info = {};
      ASSERT_EQ(xErrno_Ok, xRtcPeerGetChannel(b.pc, event.channel_id, &info));
      EXPECT_TRUE(info.has_stream);
      EXPECT_EQ(stream, info.stream);
      EXPECT_STREQ(previous ? "fresh" : old_label, info.options.label);
      EXPECT_STREQ(info.options.label, event.channel.options.label);
      EXPECT_TRUE(event.channel.has_stream);
      EXPECT_EQ(stream, event.channel.stream);
      if (previous)
        current = event.channel_id;
      else
        previous = event.channel_id;
    } else if (event.kind == xRtcPeerEventKind_ChannelClosed) {
      EXPECT_EQ(previous, event.channel_id);
      EXPECT_EQ(xErrno_Ok, event.error);
      EXPECT_STREQ(old_label, event.channel.options.label);
      EXPECT_TRUE(event.channel.has_stream);
      EXPECT_EQ(stream, event.channel.stream);
      ++closed;
    } else if (event.kind == xRtcPeerEventKind_ChannelUpdate && event.update.readable) {
      EXPECT_EQ(current, event.channel_id);
      ++readable;
    }
  }
  ASSERT_NE(previous, 0u);
  ASSERT_NE(current, 0u);
  EXPECT_NE(previous, current);
  EXPECT_EQ(1u, closed);
  EXPECT_EQ(1u, readable);
  b.expect(current, {2});
  b.expect(previous, {1});
}

TEST_F(RtcPeer, ExcessRemoteOpenDoesNotBlockAnExistingStream) {
  xRtcPeerConfig right = {};
  right.max_channels   = 1;
  initialize({}, right);
  auto id = a.create("accepted");
  ASSERT_NO_FATAL_FAILURE(link());
  auto extra = a.create("excess");
  ASSERT_TRUE(a.send(now, id, {1, 2, 3}));
  ASSERT_NO_FATAL_FAILURE(
    until([&] { return b.stats().received_messages == 1 && !a.closed.empty(); }));
  ASSERT_EQ(extra, a.closed.front());
  ASSERT_EQ(1u, b.incoming.size());
  b.expect(b.incoming[0], {1, 2, 3});
  EXPECT_EQ(xRtcConnectionState_Connected, a.stats().state.connection);
  EXPECT_EQ(xRtcConnectionState_Connected, b.stats().state.connection);
}

TEST_F(RtcPeer, IceRestartReusesAssociationAndRejectsLateSignals) {
  initialize();
  auto id = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  auto old      = a.stats();
  auto original = a.descriptions[0];
  ASSERT_EQ(xErrno_Ok, xRtcPeerRestartIce(a.pc));
  ASSERT_EQ(xErrno_Ok, xRtcPeerRestartIce(a.pc));
  EXPECT_TRUE(a.stats().state.negotiation_needed);
  ++a.seed[1];
  xRtcSignal one = {}, two = {};
  ASSERT_EQ(xErrno_Ok, xRtcPeerCreateDescription(a.pc, now, a.seed.data(), &one));
  ASSERT_EQ(xErrno_Ok, xRtcPeerCreateDescription(a.pc, now, b.seed.data(), &two));
  EXPECT_EQ(one.negotiation, two.negotiation);
  EXPECT_STREQ(one.data, two.data);
  EXPECT_NE(original, std::string(one.data));
  EXPECT_EQ(1u, a.gathers);
  EXPECT_EQ(xErrno_InvalidState, xRtcPeerSetLocalDescription(b.pc, now, nullptr, &one));
  ASSERT_EQ(xErrno_Ok, xRtcPeerSetLocalDescription(a.pc, now, nullptr, &two));
  xRtcSignalRelease(&one);
  xRtcSignalRelease(&two);
  EXPECT_EQ(1u, a.stats().state.path.generation);
  ASSERT_TRUE(a.send(now, id, {1}));
  ASSERT_NO_FATAL_FAILURE(until(
    [&] { return a.stats().state.path.generation == 2 && b.stats().state.path.generation == 2; }));
  EXPECT_EQ(old.association, a.stats().association);
  EXPECT_EQ(old.dtls_authenticated_ns, a.stats().dtls_authenticated_ns);
  EXPECT_FALSE(a.stats().state.negotiation_needed);
  xRtcSignal stale = {};
  stale.kind       = xRtcSignalKind_Offer;
  stale.data       = original.c_str();
  stale.size       = original.size();
  EXPECT_EQ(xErrno_NotFound, xRtcPeerApplyRemoteSignal(b.pc, now, &stale));
  ASSERT_TRUE(a.send(now, id, {2}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 2; }));
  b.expect(b.incoming[0], {1});
  b.expect(b.incoming[0], {2});
  EXPECT_EQ(1u, a.releases);
  EXPECT_EQ(1u, b.releases);
}

TEST_F(RtcPeer, RestartWithChangedIdentityRetiresOldChannelsAndTimers) {
  initialize();
  auto old = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  change_tls_id = true;
  ASSERT_EQ(xErrno_Ok, xRtcPeerRestartIce(a.pc));
  ASSERT_EQ(xErrno_Ok, a.commit(now));
  ASSERT_NO_FATAL_FAILURE(until([&] {
    return a.stats().association == 2 && b.stats().association == 2 &&
           a.stats().state.connection == xRtcConnectionState_Connected &&
           b.stats().state.connection == xRtcConnectionState_Connected;
  }));
  ASSERT_EQ(1u, a.closed.size());
  EXPECT_EQ(old, a.closed.front());
  EXPECT_EQ(xErrno_NotFound, xRtcPeerCanWrite(a.pc, old, 1));
  auto fresh = a.create();
  EXPECT_NE(fresh, old);
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.opened.size() == 2 && b.incoming.size() == 2; }));
  ASSERT_TRUE(a.send(now, fresh, {7}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 1; }));
  b.expect(b.incoming.back(), {7});
  auto stale = b.address(1);
  EXPECT_EQ(xErrno_NotFound, xRtcPeerHandleRead(a.pc, now, 1, 1, &stale, nullptr, 0));
  EXPECT_EQ(xErrno_Ok, xRtcPeerHandleTimeout(a.pc, now));
  EXPECT_EQ(2u, a.stats().association);
}

TEST_F(RtcPeer, ReplacementPreservesAcknowledgedTailAndOldChannelIds) {
  xRtcPeerConfig right        = {};
  right.max_incoming_messages = 1;
  initialize({}, right);
  auto local = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  auto old = b.incoming.front();
  for (uint8_t i = 1; i <= 3; ++i)
    ASSERT_TRUE(a.send(now, local, {i}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return !a.channel(local).buffered_bytes; }));
  ASSERT_EQ(1u, b.stats().queued_incoming_messages);
  change_tls_id = true;
  ASSERT_EQ(xErrno_Ok, xRtcPeerRestartIce(a.pc));
  ASSERT_EQ(xErrno_Ok, a.commit(now));
  ASSERT_NO_FATAL_FAILURE(until([&] {
    return a.stats().association == 2 && b.stats().association == 2 &&
           a.stats().state.connection == xRtcConnectionState_Connected &&
           b.stats().state.connection == xRtcConnectionState_Connected;
  }));
  ASSERT_EQ(1u, b.closed.size());
  EXPECT_EQ(old, b.closed.front());
  auto fresh = a.create();
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.opened.size() == 2 && b.incoming.size() == 2; }));
  ASSERT_NE(old, b.incoming.back());
  ASSERT_TRUE(a.send(now, fresh, {4}));
  for (uint8_t i = 1; i <= 3; ++i) {
    EXPECT_EQ(1u, b.stats().queued_incoming_messages);
    ASSERT_NO_FATAL_FAILURE(b.expect(old, {i}));
  }
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 4; }));
  b.expect(b.incoming.back(), {4});
  EXPECT_EQ(0u, b.stats().queued_incoming_messages);
}

TEST_F(RtcPeer, UnreadBacklogSpansConsecutiveAssociationReplacements) {
  xRtcPeerConfig right        = {};
  right.max_incoming_messages = 1;
  right.max_incoming_bytes    = 4;
  initialize({}, right);
  auto local = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  ASSERT_TRUE(a.send(now, local, {1}));
  for (unsigned round = 1; round <= 2; ++round) {
    SCOPED_TRACE(round);
    ASSERT_TRUE(a.send(now, local, Bytes(2, static_cast<uint8_t>(round + 1))));
    ASSERT_NO_FATAL_FAILURE(until([&] { return !a.channel(local).buffered_bytes; }));
    change_tls_id = !change_tls_id;
    ASSERT_EQ(xErrno_Ok, xRtcPeerRestartIce(a.pc));
    ASSERT_EQ(xErrno_Ok, a.commit(now));
    ASSERT_NO_FATAL_FAILURE(until([&] {
      return a.stats().association == round + 1 && b.stats().association == round + 1 &&
             a.stats().state.connection == xRtcConnectionState_Connected &&
             b.stats().state.connection == xRtcConnectionState_Connected;
    }));
    local = a.create();
    ASSERT_NO_FATAL_FAILURE(
      until([&] { return a.opened.size() == round + 1 && b.incoming.size() == round + 1; }));
    EXPECT_EQ(round, b.closed.size());
    EXPECT_NE(b.incoming[round - 1], b.incoming[round]);
  }
  ASSERT_EQ(3u, b.stats().received_messages);
  const auto sent = a.stats().sctp_packets_sent;
  ASSERT_TRUE(a.send(now, local, {4, 4}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.stats().sctp_packets_sent > sent; }));
  ASSERT_NO_FATAL_FAILURE(step());
  EXPECT_EQ(3u, b.stats().received_messages);
  ASSERT_NO_FATAL_FAILURE(b.expect(b.incoming[1], {3, 3}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 4; }));
  b.expectRead(0, b.incoming[0], {1});
  b.expectRead(0, b.incoming[0], {2, 2});
  b.expectRead(0, b.incoming[2], {4, 4});
  EXPECT_EQ(0u, b.stats().queued_incoming_messages);
}

TEST_F(RtcPeer, ExpiredOldConsentBlocksWritesUntilNewPathWins) {
  initialize();
  auto id = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  ASSERT_EQ(xErrno_Ok, xRtcPeerRestartIce(a.pc));
  ASSERT_EQ(xErrno_Ok, a.commit(now));
  hold_second = true;
  ASSERT_NO_FATAL_FAILURE(until([&] {
    return a.stats().state.signaling == xRtcSignalingState_Stable &&
           b.stats().state.generation == 2;
  }));
  now += 31000 * kMs;
  for (auto side : {&a, &b}) {
    ASSERT_EQ(xErrno_Ok, xRtcPeerHandleTimeout(side->pc, now));
    EXPECT_FALSE(side->stats().state.has_path);
    EXPECT_EQ(xRtcConnectionState_Disconnected, side->stats().state.connection);
    EXPECT_EQ(1u, side->stats().ice.last_consent_lost);
  }
  EXPECT_EQ(xErrno_Again, xRtcPeerCanWrite(a.pc, id, 1));
  hold_second = false;
  ASSERT_NO_FATAL_FAILURE(
    until([&] { return a.stats().state.has_path && b.stats().state.has_path; }));
  ASSERT_TRUE(a.send(now, id, {8}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 1; }));
  b.expect(b.incoming[0], {8});
}

TEST_F(RtcPeer, RestartFailureFallsBackAndRollbackPreservesIntent) {
  xRtcPeerConfig cfg       = {};
  cfg.ice.check_timeout_ms = 1200;
  initialize(cfg, cfg);
  auto id = a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  ASSERT_EQ(xErrno_Ok, xRtcPeerRestartIce(a.pc));
  ASSERT_EQ(xErrno_Ok, a.commit(now));
  ASSERT_EQ(xErrno_Ok, xRtcPeerRollback(a.pc, now));
  EXPECT_EQ(1u, a.stats().state.generation);
  EXPECT_TRUE(a.stats().state.negotiation_needed);
  hold_second = true;
  ASSERT_EQ(xErrno_Ok, a.commit(now));
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.restarts_failed && b.restarts_failed; }));
  for (auto side : {&a, &b}) {
    EXPECT_EQ(1u, side->stats().state.generation);
    EXPECT_EQ(1u, side->stats().state.path.generation);
    EXPECT_EQ(xRtcConnectionState_Connected, side->stats().state.connection);
    EXPECT_EQ(1u, side->stats().association);
  }
  ASSERT_TRUE(a.send(now, id, {4}));
  ASSERT_NO_FATAL_FAILURE(until([&] { return b.stats().received_messages == 1; }));
  b.expect(b.incoming[0], {4});
}

TEST_F(RtcPeer, PreviewCollisionRollbackAndEarlyCandidates) {
  initialize();
  a.create();
  b.create();
  xRtcSignal draft = {};
  ASSERT_EQ(xErrno_Ok, xRtcPeerCreateDescription(a.pc, now, a.seed.data(), &draft));
  EXPECT_EQ(xRtcSignalingState_Stable, a.stats().state.signaling);
  EXPECT_EQ(0u, a.stats().state.generation);
  xRtcSignal altered = draft;
  --altered.size;
  EXPECT_EQ(xErrno_InvalidState, xRtcPeerSetLocalDescription(a.pc, now, nullptr, &altered));
  ASSERT_EQ(xErrno_Ok, xRtcPeerSetLocalDescription(a.pc, now, nullptr, &draft));
  ASSERT_EQ(xErrno_Ok, b.commit(now));
  EXPECT_EQ(xErrno_AlreadyExists, xRtcPeerApplyRemoteSignal(b.pc, now, &draft));
  ASSERT_EQ(xErrno_Ok, xRtcPeerRollback(b.pc, now));
  EXPECT_EQ(0u, b.stats().state.generation);
  EXPECT_EQ(xErrno_InvalidState, xRtcPeerSetLocalDescription(a.pc, now, nullptr, &draft));
  xRtcSignalRelease(&draft);

  Event offer;
  ASSERT_EQ(xErrno_Ok, xRtcPeerPollEvent(a.pc, &offer.event));
  ASSERT_EQ(xRtcSignalKind_Offer, offer.event.signal.kind);
  Event start;
  ASSERT_EQ(xErrno_Ok, xRtcPeerPollEvent(a.pc, &start.event));
  gather(a, start.event.generation);
  Event cand, end;
  ASSERT_EQ(xErrno_Ok, xRtcPeerPollEvent(a.pc, &cand.event));
  ASSERT_EQ(xErrno_Ok, xRtcPeerPollEvent(a.pc, &end.event));
  ASSERT_EQ(xRtcSignalKind_Candidate, cand.event.signal.kind);
  ASSERT_EQ(xRtcSignalKind_EndOfCandidates, end.event.signal.kind);
  ASSERT_EQ(xErrno_Ok, xRtcPeerApplyRemoteSignal(b.pc, now, &end.event.signal));
  ASSERT_EQ(xErrno_Ok, xRtcPeerApplyRemoteSignal(b.pc, now, &cand.event.signal));
  ASSERT_EQ(xErrno_Ok, xRtcPeerApplyRemoteSignal(b.pc, now, &cand.event.signal));
  ASSERT_EQ(xErrno_Ok, xRtcPeerApplyRemoteSignal(b.pc, now, &offer.event.signal));
  ASSERT_EQ(xErrno_Ok, b.commit(now));
  EXPECT_EQ(1u, b.stats().ice.remote_candidates);
  EXPECT_TRUE(b.stats().ice.remote_done);
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.opened.size() == 2 && b.opened.size() == 2; }));
}

TEST_F(RtcPeer, RepeatedNegotiationMatchesAnswerAndDefersNextRestart) {
  initialize();
  a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  auto_answer = false;
  ASSERT_EQ(xErrno_Ok, a.commit(now));
  ASSERT_NO_FATAL_FAILURE(
    until([&] { return b.stats().state.signaling == xRtcSignalingState_HaveRemoteOffer; }));
  xRtcSignal stale  = {};
  stale.kind        = xRtcSignalKind_Answer;
  stale.negotiation = 1;
  stale.data        = b.descriptions.front().c_str();
  stale.size        = b.descriptions.front().size();
  EXPECT_EQ(xErrno_NotFound, xRtcPeerApplyRemoteSignal(a.pc, now, &stale));
  ASSERT_EQ(xErrno_Ok, xRtcPeerRestartIce(a.pc));
  ASSERT_FALSE(a.stats().state.negotiation_needed);
  ASSERT_EQ(xErrno_Ok, b.commit(now));
  ASSERT_NO_FATAL_FAILURE(
    until([&] { return a.stats().state.signaling == xRtcSignalingState_Stable; }));
  EXPECT_TRUE(a.stats().state.negotiation_needed);
  EXPECT_EQ(1u, a.gathers);
  EXPECT_EQ(1u, b.gathers);
  EXPECT_EQ(1u, a.stats().association);
}

TEST_F(RtcPeer, InBandChannelDuringInitialChecksNeedsNoNewOffer) {
  initialize();
  a.create();
  ASSERT_EQ(xErrno_Ok, a.commit(now));
  bool progress = false;
  ASSERT_NO_FATAL_FAILURE(events(a, b, progress));
  ASSERT_NO_FATAL_FAILURE(events(b, a, progress));
  ASSERT_EQ(xRtcSignalingState_Stable, a.stats().state.signaling);
  ASSERT_FALSE(a.stats().state.has_path);
  a.create("second");
  EXPECT_FALSE(a.stats().state.negotiation_needed);
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.opened.size() == 2 && b.incoming.size() == 2; }));
  EXPECT_EQ(1u, a.descriptions.size());
  EXPECT_FALSE(a.stats().state.negotiation_needed);
}

TEST_F(RtcPeer, RestartNotificationWaitsUntilAnotherOfferCanCommit) {
  initialize();
  a.create();
  ASSERT_EQ(xErrno_Ok, a.commit(now));
  ASSERT_EQ(xErrno_Ok, xRtcPeerRestartIce(a.pc));
  bool progress = false;
  ASSERT_NO_FATAL_FAILURE(events(a, b, progress));
  ASSERT_NO_FATAL_FAILURE(events(b, a, progress));
  ASSERT_EQ(xRtcSignalingState_Stable, a.stats().state.signaling);
  ASSERT_FALSE(a.stats().state.has_path);
  EXPECT_FALSE(a.stats().state.negotiation_needed);
  ASSERT_EQ(xErrno_Ok, xRtcPeerRestartIce(a.pc));
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.stats().state.negotiation_needed; }));
  ASSERT_EQ(xErrno_Ok, a.commit(now));
  EXPECT_EQ(2u, a.stats().state.generation);
  EXPECT_FALSE(a.stats().state.negotiation_needed);
}

TEST_F(RtcPeer, BlockedShutdownWriteSurvivesIdlePollUntilWritable) {
  initialize();
  a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  bool progress = false;
  ASSERT_NO_FATAL_FAILURE(outgoing(a, b, progress));
  ASSERT_EQ(xErrno_Ok, xRtcPeerClose(a.pc, now));
  xRtcIceWrite packet = {};
  ASSERT_EQ(xErrno_Ok, xRtcPeerPollWrite(a.pc, now, &packet));
  const Bytes  expected(packet.data, packet.data + packet.size);
  xRtcIceInput writable = {xRtcIceInputKind_Writable, packet.generation, packet.endpoint, {}};
  ASSERT_EQ(xErrno_Ok, xRtcPeerHandleWriteResult(a.pc, now, packet.id, xErrno_Again));
  EXPECT_EQ(xErrno_Again, xRtcPeerPollWrite(a.pc, now, &packet));
  ASSERT_NO_FATAL_FAILURE(events(a, b, progress));
  EXPECT_EQ(0u, a.releases);
  ASSERT_EQ(xErrno_Ok, xRtcPeerHandleEvent(a.pc, now, &writable));
  ASSERT_EQ(xErrno_Ok, xRtcPeerPollWrite(a.pc, now, &packet));
  EXPECT_EQ(expected, Bytes(packet.data, packet.data + packet.size));
  ASSERT_EQ(xErrno_Ok, xRtcPeerHandleWriteResult(a.pc, now, packet.id, xErrno_Ok));
  ASSERT_NO_FATAL_FAILURE(outgoing(a, b, progress));
  ASSERT_NO_FATAL_FAILURE(events(a, b, progress));
  EXPECT_EQ(1u, a.releases);
}

TEST_F(RtcPeer, EndpointClosedReleasesBlockedShutdownWriteOnce) {
  initialize();
  a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  bool progress = false;
  ASSERT_NO_FATAL_FAILURE(outgoing(a, b, progress));
  ASSERT_EQ(xErrno_Ok, xRtcPeerClose(a.pc, now));
  xRtcIceWrite packet = {};
  ASSERT_EQ(xErrno_Ok, xRtcPeerPollWrite(a.pc, now, &packet));
  xRtcIceInput input = {xRtcIceInputKind_EndpointClosed, packet.generation, packet.endpoint, {}};
  ASSERT_EQ(xErrno_Ok, xRtcPeerHandleWriteResult(a.pc, now, packet.id, xErrno_Again));
  EXPECT_EQ(xErrno_Again, xRtcPeerPollWrite(a.pc, now, &packet));
  EXPECT_TRUE(a.stats().ice.write_blocked);
  ASSERT_EQ(xErrno_Ok, xRtcPeerHandleEvent(a.pc, now, &input));
  EXPECT_EQ(xErrno_Again, xRtcPeerPollWrite(a.pc, now, &packet));
  ASSERT_NO_FATAL_FAILURE(events(a, b, progress));
  EXPECT_EQ(1u, a.releases);
  EXPECT_FALSE(a.stats().ice.write_blocked);
  EXPECT_FALSE(a.stats().state.has_path);
  input.kind = xRtcIceInputKind_Writable;
  EXPECT_EQ(xErrno_NotFound, xRtcPeerHandleEvent(a.pc, now, &input));
  EXPECT_EQ(xErrno_Again, xRtcPeerPollWrite(a.pc, now, &packet));
  ASSERT_NO_FATAL_FAILURE(events(a, b, progress));
  EXPECT_EQ(1u, a.releases);
}

TEST_F(RtcPeer, CloseReleasesEndpointsAndTimers) {
  initialize();
  a.create();
  ASSERT_NO_FATAL_FAILURE(link());
  EXPECT_EQ(xErrno_Ok, xRtcPeerClose(a.pc, now));
  EXPECT_EQ(xErrno_Ok, xRtcPeerClose(a.pc, now));
  ASSERT_NO_FATAL_FAILURE(until([&] { return a.releases && b.releases; }));
  for (auto side : {&a, &b}) {
    EXPECT_EQ(xRtcConnectionState_Closed, side->stats().state.connection);
    EXPECT_FALSE(side->stats().state.has_path);
    EXPECT_EQ(1u, side->releases);
    uint64_t due;
    EXPECT_EQ(xErrno_Again, xRtcPeerPollTimeout(side->pc, &due));
  }
}

} // namespace
