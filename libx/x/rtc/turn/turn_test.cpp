/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "turn_private.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include <xpp/test.h>

#include <x/crypto/hmac_sha1.h>
#include <x/rtc/stun/stun_private.h>

namespace {
using Bytes                  = std::vector<uint8_t>;
constexpr uint64_t kMs       = 1000000;
constexpr uint64_t kSecond   = 1000 * kMs;
constexpr uint64_t kTimeout  = XRTC_TURN_TRANSACTION_TIMEOUT_MS * kMs;
constexpr uint16_t kAllocate = 0x0003, kRefresh = 0x0004, kPermission = 0x0008, kBind = 0x0009;
constexpr uint16_t kChannel = 0x000c, kLifetime = 0x000d, kPeer = 0x0012, kData = 0x0013;
constexpr uint16_t kRealm = 0x0014, kNonce = 0x0015, kRelayed = 0x0016;
constexpr size_t   kPaddingMask = 3;

// MD5 of the synthetic long-term credential string "unit:example.test:fixture".
constexpr uint8_t kKey[] = {0x25, 0x1a, 0x09, 0x7f, 0x8e, 0xa7, 0x1f, 0x23,
                            0x9b, 0xae, 0x4d, 0x62, 0xef, 0x6b, 0x82, 0x70};

xRtcAddress address(uint8_t host, uint16_t port, bool v6 = false) {
  xRtcAddress result = {};
  result.port        = port;
  result.family      = v6 ? 6 : 4;
  if (v6) {
    result.ip[0]  = 0x20;
    result.ip[1]  = 0x01;
    result.ip[2]  = 0x0d;
    result.ip[3]  = 0xb8;
    result.ip[15] = host;
  } else {
    result.ip[0] = 192;
    result.ip[2] = 2;
    result.ip[3] = host;
  }
  return result;
}

void expect_address(const xRtcAddress &expected, const xRtcAddress &actual) {
  EXPECT_EQ(expected.family, actual.family);
  EXPECT_EQ(expected.port, actual.port);
  EXPECT_EQ(expected.scope, actual.scope);
  EXPECT_EQ(0, std::memcmp(expected.ip, actual.ip, expected.family == 4 ? 4 : 16));
}

Bytes text(const char *value) {
  return Bytes(value, value + std::strlen(value));
}

Bytes number(uint32_t value) {
  Bytes bytes(4);
  stunPut32(bytes.data(), value);
  return bytes;
}

void append(Bytes &dst, const Bytes &src) {
  dst.insert(dst.end(), src.begin(), src.end());
}

// Build server frames independently of the client writer. Only the transaction
// ID is taken from the request. The server omits the optional fingerprint.
struct Message {
  Bytes bytes;

  explicit Message(uint16_t type, const Bytes &request = {}) : bytes(20) {
    stunPut16(bytes.data(), type);
    stunPut32(bytes.data() + 4, 0x2112a442);
    if (request.size() >= 20) std::memcpy(bytes.data() + 8, request.data() + 8, 12);
  }

  Message &add(uint16_t type, const Bytes &value) {
    const auto offset = bytes.size();
    bytes.resize(offset + 4 + ((value.size() + kPaddingMask) & ~kPaddingMask));
    stunPut16(bytes.data() + offset, type);
    stunPut16(bytes.data() + offset + 2, static_cast<uint16_t>(value.size()));
    if (!value.empty()) std::memcpy(bytes.data() + offset + 4, value.data(), value.size());
    stunPut16(bytes.data() + 2, static_cast<uint16_t>(bytes.size() - 20));
    return *this;
  }

  Message &endpoint(uint16_t type, const xRtcAddress &addr) {
    Bytes value(addr.family == 4 ? 8 : 20);
    value[1] = addr.family == 4 ? 1 : 2;
    stunPut16(value.data() + 2, addr.port ^ 0x2112);
    for (size_t i = 4; i < value.size(); ++i)
      value[i] = addr.ip[i - 4] ^ bytes[i];
    return add(type, value);
  }

  Bytes signed_bytes() {
    const auto offset = bytes.size();
    add(0x0008, Bytes(20));
    EXPECT_EQ(xErrno_Ok,
              xHmacSha1(kKey, sizeof(kKey), bytes.data(), offset, bytes.data() + offset + 4));
    return bytes;
  }
};

Bytes indication(const xRtcAddress &peer, const Bytes &data) {
  return Message(0x0017).endpoint(kPeer, peer).add(kData, data).bytes;
}

Bytes channel_data(uint16_t channel, const Bytes &payload, bool padded) {
  Bytes frame(4);
  stunPut16(frame.data(), channel);
  stunPut16(frame.data() + 2, static_cast<uint16_t>(payload.size()));
  append(frame, payload);
  if (padded) frame.resize((frame.size() + kPaddingMask) & ~kPaddingMask);
  return frame;
}

struct Transport {
  xRtcIceTransport ice = nullptr;
  ~Transport() {
    xRtcIceDestroy(ice);
  }
};

TEST(IceRelay, BlockedReleaseSurvivesCloseUntilWritable) {
  Transport transport;
  ASSERT_EQ(xErrno_Ok, xRtcIceCreate(nullptr, &transport.ice));
  const auto    ice                      = transport.ice;
  const uint8_t seed[XRTC_ICE_SEED_SIZE] = {7};
  ASSERT_EQ(xErrno_Ok, xRtcIceStart(ice, 0, xRtcIceRole_Controlling, seed));
  xRtcIceRelay relay = {};
  relay.generation   = 1;
  relay.endpoint     = 42;
  relay.stream       = true;
  relay.server       = address(1, 3478);
  std::strcpy(relay.username, "unit");
  std::strcpy(relay.password, "fixture");
  ASSERT_EQ(xErrno_Ok, xRtcIceAddRelay(ice, 0, &relay));
  xRtcIceWrite frame = {};
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, 0, &frame));
  Bytes request(frame.data, frame.data + frame.size);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, 0, frame.id, xErrno_Ok));
  auto success = Message(0x0103, request)
                   .endpoint(kRelayed, address(2, 5000))
                   .endpoint(RTC_XOR_MAPPED, address(3, 6000))
                   .add(kLifetime, number(600))
                   .bytes;
  // Many complete stream frames can share a single host read.
  Bytes batch;
  while (batch.size() <= UINT16_MAX)
    append(batch, success);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleRead(ice, 1, 1, 42, &relay.server, batch.data(), batch.size()));
  ASSERT_EQ(xErrno_Ok, xRtcIceClose(ice));
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, 2, &frame));
  Bytes release(frame.data, frame.data + frame.size);
  ASSERT_EQ(kRefresh, stunGet16(release.data()));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, 2, frame.id, xErrno_Again));
  ASSERT_EQ(xErrno_Again, xRtcIcePollWrite(ice, 3, &frame));
  xRtcIceEvent event = {};
  while (xRtcIcePollEvent(ice, &event) == xErrno_Ok)
    EXPECT_NE(xRtcIceEventKind_Release, event.kind);
  xRtcIceInput writable = {xRtcIceInputKind_Writable, 1, 42, {}};
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleEvent(ice, 4, &writable));
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, 4, &frame));
  EXPECT_EQ(release, Bytes(frame.data, frame.data + frame.size));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, 4, frame.id, xErrno_Ok));
  ASSERT_EQ(xErrno_Ok, xRtcIcePollEvent(ice, &event));
  EXPECT_EQ(xRtcIceEventKind_Release, event.kind);
  EXPECT_EQ(42u, event.endpoint);
  EXPECT_EQ(xErrno_Again, xRtcIcePollEvent(ice, &event));
}

TEST(IceRelay, InterruptedAllocationReleasesOnCloseRollbackAndGatherDeadline) {
  enum class End {
    Close,
    Rollback,
    Deadline
  };
  for (auto end : {End::Close, End::Rollback, End::Deadline}) {
    SCOPED_TRACE(static_cast<int>(end));
    Transport     owner;
    xRtcIceConfig config     = {};
    config.gather_timeout_ms = 5;
    ASSERT_EQ(xErrno_Ok, xRtcIceCreate(&config, &owner.ice));
    auto          ice                      = owner.ice;
    const uint8_t seed[XRTC_ICE_SEED_SIZE] = {7};
    ASSERT_EQ(xErrno_Ok, xRtcIceStart(ice, 0, xRtcIceRole_Controlling, seed));
    xRtcIceRelay relay = {};
    relay.generation   = 1;
    relay.endpoint     = 42;
    relay.server       = address(1, 3478);
    std::strcpy(relay.username, "unit");
    std::strcpy(relay.password, "fixture");
    ASSERT_EQ(xErrno_Ok, xRtcIceAddRelay(ice, 0, &relay));
    xRtcIceWrite out;
    ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, 0, &out));
    auto challenge = Message(0x0113, Bytes(out.data, out.data + out.size))
                       .add(RTC_ERROR_CODE, {0, 0, 4, 1})
                       .add(kRealm, text("example.test"))
                       .add(kNonce, text("first"))
                       .bytes;
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, 0, out.id, xErrno_Ok));
    ASSERT_EQ(xErrno_Ok,
              xRtcIceHandleRead(ice, 1, 1, 42, &relay.server, challenge.data(), challenge.size()));
    ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, 1, &out));
    ASSERT_EQ(kAllocate, stunGet16(out.data));
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, 1, out.id, xErrno_Ok));

    // The server has allocated the address. Its success response is in flight.
    if (end == End::Close) ASSERT_EQ(xErrno_Ok, xRtcIceClose(ice));
    if (end == End::Rollback) ASSERT_EQ(xErrno_Ok, xRtcIceRollback(ice, 2, 1));
    ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, 5 * kMs, &out));
    EXPECT_EQ(1u, out.generation);
    EXPECT_EQ(42u, out.endpoint);
    StunMessage release;
    ASSERT_TRUE(rtcStunParse(&release, out.data, out.size));
    ASSERT_EQ(kRefresh, release.type);
    EXPECT_TRUE(rtcStunVerify(&release, kKey, sizeof(kKey)));
    auto lifetime = rtcStunFind(&release, kLifetime);
    ASSERT_EQ(4u, lifetime.size);
    EXPECT_EQ(0u, stunGet32(lifetime.data));
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, 5 * kMs, out.id, xErrno_Ok));
    ASSERT_EQ(xErrno_Ok, xRtcIceClose(ice));
    EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(ice, 6 * kMs, &out));
    xRtcIceEvent event;
    unsigned     releases = 0;
    while (xRtcIcePollEvent(ice, &event) == xErrno_Ok) {
      if (event.kind == xRtcIceEventKind_Release) ++releases;
    }
    EXPECT_EQ(1u, releases);
  }
}

Bytes binding_success(const uint8_t *check, const xRtcAddress &mapped, const char *password) {
  Bytes      reply(128);
  StunWriter writer;
  rtcStunBegin(&writer, reply.data(), reply.size(), RTC_BINDING_SUCCESS, check + 8);
  rtcStunAddAddress(&writer, RTC_XOR_MAPPED, &mapped);
  const auto *key = reinterpret_cast<const uint8_t *>(password);
  EXPECT_EQ(xErrno_Ok, rtcStunFinish(&writer, key, std::strlen(password)));
  reply.resize(writer.size);
  return reply;
}

TEST(IceRelay, DirectNominationRetiresSpareEndpointsAfterGracePeriod) {
  Transport owner;
  ASSERT_EQ(xErrno_Ok, xRtcIceCreate(nullptr, &owner.ice));
  auto          ice                      = owner.ice;
  const uint8_t seed[XRTC_ICE_SEED_SIZE] = {9};
  ASSERT_EQ(xErrno_Ok, xRtcIceStart(ice, 0, xRtcIceRole_Controlling, seed));
  xRtcIceInput host  = {xRtcIceInputKind_Endpoint, 1, 1, address(1, 4000)};
  xRtcIceInput spare = {xRtcIceInputKind_Endpoint, 1, 2, address(1, 4001, true)};
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleEvent(ice, 0, &host));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleEvent(ice, 0, &spare));
  xRtcIceRelay relay = {};
  relay.generation   = 1;
  relay.endpoint     = 3;
  relay.server       = address(2, 3478, true);
  std::strcpy(relay.username, "unit");
  std::strcpy(relay.password, "fixture");
  ASSERT_EQ(xErrno_Ok, xRtcIceAddRelay(ice, 0, &relay));
  xRtcIceInput done = {xRtcIceInputKind_GatherDone, 1, 0, {}};
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleEvent(ice, 0, &done));
  xRtcIceWrite out;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, 0, &out));
  ASSERT_EQ(relay.endpoint, out.endpoint);
  auto allocated = Message(0x0103, Bytes(out.data, out.data + out.size))
                     .endpoint(kRelayed, address(3, 5000, true))
                     .endpoint(RTC_XOR_MAPPED, address(4, 6000, true))
                     .add(kLifetime, number(600))
                     .bytes;
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, 0, out.id, xErrno_Ok));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleRead(ice, 0, 1, relay.endpoint, &relay.server, allocated.data(),
                                         allocated.size()));
  xRtcIceSignal remote = {};
  std::strcpy(remote.ufrag, "peer");
  std::strcpy(remote.password, "peerpassword12345678901234567890");
  ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(ice, 0, &remote));
  remote.kind               = xRtcIceSignalKind_Candidate;
  remote.candidate.address  = address(5, 7000);
  remote.candidate.priority = 1000;
  std::strcpy(remote.candidate.foundation, "host");
  ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(ice, 0, &remote));
  for (auto now : {0 * kMs, 50 * kMs}) {
    ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, now, &out));
    ASSERT_EQ(host.endpoint, out.endpoint);
    auto reply = binding_success(out.data, host.address, remote.password);
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, now, out.id, xErrno_Ok));
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleRead(ice, now, 1, host.endpoint, &remote.candidate.address,
                                           reply.data(), reply.size()));
  }
  xRtcIcePath path;
  ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(ice, &path));
  EXPECT_EQ(host.endpoint, path.endpoint);
  uint64_t deadline;
  ASSERT_EQ(xErrno_Ok, xRtcIcePollTimeout(ice, &deadline));
  ASSERT_EQ(3050 * kMs, deadline);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(ice, deadline - 1));
  xRtcIceEvent event;
  while (xRtcIcePollEvent(ice, &event) == xErrno_Ok)
    EXPECT_NE(xRtcIceEventKind_Release, event.kind);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(ice, deadline));
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, deadline, &out));
  EXPECT_EQ(relay.endpoint, out.endpoint);
  EXPECT_EQ(kRefresh, stunGet16(out.data));
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, deadline, out.id, xErrno_Ok));
  std::vector<uint32_t> released;
  while (xRtcIcePollEvent(ice, &event) == xErrno_Ok)
    if (event.kind == xRtcIceEventKind_Release) released.push_back(event.endpoint);
  std::sort(released.begin(), released.end());
  EXPECT_EQ((std::vector<uint32_t>{spare.endpoint, relay.endpoint}), released);
  const Bytes payload = {1, 2, 3};
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWrite(ice, deadline, payload.data(), payload.size()));
  ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, deadline, &out));
  EXPECT_EQ(host.endpoint, out.endpoint);
  ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, deadline, out.id, xErrno_Ok));
}

// Hold every CreatePermission response until the TURN transaction pool is
// full. The only responsive ICE address has the lowest advertised priority.
TEST(IceRelay, ReachesTheLastCandidateAfterPermissionSlotsFill) {
  for (unsigned silent : {31u, 32u, 64u, 99u}) {
    SCOPED_TRACE(silent);
    Transport     owner;
    xRtcIceConfig config = {};
    config.policy        = xRtcIcePolicy_RelayOnly;
    ASSERT_EQ(xErrno_Ok, xRtcIceCreate(&config, &owner.ice));
    auto          ice                      = owner.ice;
    uint64_t      now                      = 0;
    const uint8_t seed[XRTC_ICE_SEED_SIZE] = {22};
    ASSERT_EQ(xErrno_Ok, xRtcIceStart(ice, now, xRtcIceRole_Controlling, seed));
    xRtcIceRelay relay = {};
    relay.generation   = 1;
    relay.endpoint     = 1;
    relay.server       = address(1, 3478);
    std::strcpy(relay.username, "unit");
    std::strcpy(relay.password, "fixture");
    ASSERT_EQ(xErrno_Ok, xRtcIceAddRelay(ice, now, &relay));
    xRtcIceInput done = {xRtcIceInputKind_GatherDone, 1, 0, {}};
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleEvent(ice, now, &done));
    auto feed = [&](const Bytes &bytes) {
      return xRtcIceHandleRead(ice, now, 1, 1, &relay.server, bytes.data(), bytes.size());
    };
    const auto   local = address(2, 5000);
    xRtcIceWrite out;
    ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, now, &out));
    Bytes request(out.data, out.data + out.size);
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, now, out.id, xErrno_Ok));
    ASSERT_EQ(xErrno_Ok, feed(Message(0x0103, request)
                                .endpoint(kRelayed, local)
                                .endpoint(RTC_XOR_MAPPED, address(3, 6000))
                                .add(kLifetime, number(600))
                                .bytes));
    xRtcIceSignal signal = {};
    std::strcpy(signal.ufrag, "peer");
    std::strcpy(signal.password, "peerpassword12345678901234567890");
    ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(ice, now, &signal));
    signal.kind = xRtcIceSignalKind_Candidate;
    std::strcpy(signal.candidate.foundation, "r");
    for (unsigned i = 0; i <= silent; ++i) {
      signal.candidate.address  = address(static_cast<uint8_t>(10 + i), 6000);
      signal.candidate.priority = 10000 - i;
      ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(ice, now, &signal));
    }
    auto target = signal.candidate.address;
    signal.kind = xRtcIceSignalKind_End;
    ASSERT_EQ(xErrno_Ok, xRtcIceApplyRemoteSignal(ice, now, &signal));
    std::vector<Bytes> permissions;
    size_t             watermark = 0;
    unsigned           responses = 0;
    xRtcIcePath        path      = {};
    for (int step = 0; step < 1600 && xRtcIceGetSelectedPath(ice, &path) == xErrno_Again; ++step) {
      auto rc = xRtcIcePollWrite(ice, now, &out);
      if (rc == xErrno_Again) {
        if (!permissions.empty()) {
          if (watermark < permissions.size()) watermark = permissions.size();
          for (auto &p : permissions)
            ASSERT_EQ(xErrno_Ok, feed(Message(0x0108, p).bytes));
          permissions.clear();
        } else {
          uint64_t due;
          ASSERT_EQ(xErrno_Ok, xRtcIcePollTimeout(ice, &due));
          ASSERT_GT(due, now);
          ASSERT_LT(due, 10 * kSecond);
          now = due;
          ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(ice, now));
        }
        continue;
      }
      ASSERT_EQ(xErrno_Ok, rc);
      request.assign(out.data, out.data + out.size);
      ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, now, out.id, xErrno_Ok));
      StunMessage msg;
      ASSERT_TRUE(rtcStunParse(&msg, request.data(), request.size()));
      if (msg.type == kPermission) {
        permissions.push_back(request);
        continue;
      }
      ASSERT_EQ(0x0016, msg.type);
      xRtcAddress host;
      ASSERT_TRUE(rtcStunAddress(&msg, kPeer, &host));
      if (host.ip[3] != target.ip[3]) continue;
      auto        data = rtcStunFind(&msg, kData);
      StunMessage check;
      ASSERT_TRUE(rtcStunParse(&check, data.data, data.size));
      ASSERT_EQ(RTC_BINDING, check.type);
      const auto *key = reinterpret_cast<const uint8_t *>(signal.password);
      ASSERT_TRUE(rtcStunVerify(&check, key, std::strlen(signal.password)));
      EXPECT_EQ(responses != 0, rtcStunFind(&check, RTC_USE_CANDIDATE).data != nullptr);
      auto reply = binding_success(check.data, local, signal.password);
      ASSERT_EQ(xErrno_Ok, feed(indication(target, reply)));
      ++responses;
    }
    ASSERT_EQ(xErrno_Ok, xRtcIceGetSelectedPath(ice, &path));
    expect_address(target, path.remote.address);
    EXPECT_EQ(std::min<size_t>(silent + 1, XRTC_TURN_QUEUE_CAPACITY), watermark);
    EXPECT_EQ(2u, responses);
    xRtcIceStats stats;
    ASSERT_EQ(xErrno_Ok, xRtcIceGetStats(ice, &stats));
    EXPECT_EQ(0u, stats.in_progress);
    EXPECT_EQ(silent + 1, stats.pairs);

    now += 31 * kSecond;
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleTimeout(ice, now));
    EXPECT_EQ(xErrno_Again, xRtcIceGetSelectedPath(ice, &path));
    ASSERT_EQ(xErrno_Ok, xRtcIcePollWrite(ice, now, &out));
    EXPECT_EQ(kRefresh, stunGet16(out.data));
    ASSERT_EQ(xErrno_Ok, xRtcIceHandleWriteResult(ice, now, out.id, xErrno_Ok));
    EXPECT_EQ(xErrno_Again, xRtcIcePollWrite(ice, now, &out));
  }
}

class TurnTest : public xpp::test::Fixture {
protected:
  xRtcTurn    turn    = nullptr;
  uint64_t    now     = 0;
  xRtcAddress server  = address(1, 3478);
  xRtcAddress relayed = address(2, 5000);
  xRtcAddress mapped  = address(3, 6000);
  xRtcAddress peer    = address(4, 7000);
  Bytes       wire;
  StunMessage sent = {};

  void tear_down() override {
    xRtcTurnDestroy(turn);
  }

  void start(xRtcTurnTransport transport = xRtcTurnTransport_UDP, uint32_t capacity = 0,
             uint32_t refresh_ms = 0) {
    const uint8_t  seed[XRTC_TURN_SEED_SIZE] = {1, 2, 3};
    xRtcTurnConfig config                    = {};
    config.server                            = server;
    config.transport                         = transport;
    config.queue_capacity                    = capacity;
    config.refresh_ms                        = refresh_ms;
    std::strcpy(config.username, "unit");
    std::strcpy(config.password, "fixture");
    ASSERT_EQ(xErrno_Ok, xRtcTurnCreate(&config, seed, &turn));
    ASSERT_EQ(xErrno_Ok, xRtcTurnStart(turn, now));
  }

  void submit(xErrno result = xErrno_Ok) {
    xRtcTurnWrite out = {};
    ASSERT_EQ(xErrno_Ok, xRtcTurnPollWrite(turn, now, &out));
    expect_address(server, out.destination);
    wire.assign(out.data, out.data + out.size);
    ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWriteResult(turn, now, out.id, result));
  }

  void request(uint16_t type, bool authenticated = true) {
    ASSERT_NO_FATAL_FAILURE(submit());
    ASSERT_TRUE(rtcStunParse(&sent, wire.data(), wire.size()));
    ASSERT_EQ(type, sent.type);
    EXPECT_TRUE(sent.fingerprint);
    if (authenticated) {
      EXPECT_TRUE(rtcStunVerify(&sent, kKey, sizeof(kKey)));
      attribute(RTC_USERNAME, text("unit"));
      attribute(kRealm, text("example.test"));
    } else {
      EXPECT_EQ(nullptr, sent.integrity);
      EXPECT_EQ(nullptr, rtcStunFind(&sent, RTC_USERNAME).data);
    }
  }

  void attribute(uint16_t type, const Bytes &expected) {
    const auto attr = rtcStunFind(&sent, type);
    ASSERT_NE(nullptr, attr.data);
    EXPECT_EQ(expected, Bytes(attr.data, attr.data + attr.size));
  }

  void destination(const xRtcAddress &expected) {
    xRtcAddress addr = {};
    ASSERT_TRUE(rtcStunAddress(&sent, kPeer, &addr));
    expect_address(expected, addr);
  }

  void feed(const Bytes &packet) {
    ASSERT_EQ(xErrno_Ok, xRtcTurnHandleRead(turn, now, packet.data(), packet.size()));
  }

  void tick(uint64_t at) {
    now = at;
    ASSERT_EQ(xErrno_Ok, xRtcTurnHandleTimeout(turn, now));
  }

  void deadline(uint64_t at) {
    uint64_t next = 0;
    ASSERT_EQ(xErrno_Ok, xRtcTurnPollTimeout(turn, &next));
    EXPECT_EQ(at, next);
  }

  void idle() {
    xRtcTurnWrite out;
    EXPECT_EQ(xErrno_Again, xRtcTurnPollWrite(turn, now, &out));
  }

  void drained() {
    idle();
    uint64_t      next;
    xRtcTurnEvent event;
    xRtcTurnRead  data;
    EXPECT_EQ(xErrno_Again, xRtcTurnPollTimeout(turn, &next));
    EXPECT_EQ(xErrno_Again, xRtcTurnPollEvent(turn, &event));
    EXPECT_EQ(xErrno_Again, xRtcTurnPollRead(turn, &data));
  }

  void event(xRtcTurnState state, xErrno error = xErrno_Ok, uint32_t lifetime = 600) {
    xRtcTurnEvent value = {};
    ASSERT_EQ(xErrno_Ok, xRtcTurnPollEvent(turn, &value));
    EXPECT_EQ(state, value.state);
    EXPECT_EQ(error, value.error);
    if (state == xRtcTurnState_Allocated) {
      EXPECT_EQ(xRtcTurnEventKind_Allocated, value.kind);
      expect_address(relayed, value.relayed);
      expect_address(mapped, value.mapped);
      EXPECT_EQ(lifetime, value.lifetime);
    } else {
      EXPECT_EQ(state == xRtcTurnState_Closed ? xRtcTurnEventKind_Closed : xRtcTurnEventKind_Failed,
                value.kind);
    }
  }

  void read(const xRtcAddress &from, const Bytes &expected) {
    xRtcTurnRead data = {};
    ASSERT_EQ(xErrno_Ok, xRtcTurnPollRead(turn, &data));
    expect_address(from, data.peer);
    EXPECT_EQ(expected, Bytes(data.data, data.data + data.size));
  }

  void challenge() {
    ASSERT_NO_FATAL_FAILURE(request(kAllocate, false));
    attribute(0x0019, {17, 0, 0, 0});
    if (server.family == 6) attribute(0x0017, {2, 0, 0, 0});
    auto response = Message(0x0113, wire)
                      .add(RTC_ERROR_CODE, {0, 0, 4, 1})
                      .add(kRealm, text("example.test"))
                      .add(kNonce, text("first"))
                      .bytes;
    feed(response);
    ASSERT_NO_FATAL_FAILURE(request(kAllocate));
    attribute(kNonce, text("first"));
    EXPECT_NE(0, std::memcmp(response.data() + 8, wire.data() + 8, 12));
  }

  Bytes allocation(uint32_t lifetime) {
    return Message(0x0103, wire)
      .endpoint(kRelayed, relayed)
      .endpoint(RTC_XOR_MAPPED, mapped)
      .add(kLifetime, number(lifetime))
      .signed_bytes();
  }

  void allocate(uint32_t lifetime = 600) {
    ASSERT_NO_FATAL_FAILURE(challenge());
    feed(allocation(lifetime));
    event(xRtcTurnState_Allocated, xErrno_Ok, lifetime);
  }

  void permit(const xRtcAddress &addr) {
    ASSERT_EQ(xErrno_Again, xRtcTurnHandlePermission(turn, now, &addr));
    ASSERT_NO_FATAL_FAILURE(request(kPermission));
    destination(addr);
    feed(Message(0x0108, wire).signed_bytes());
    EXPECT_EQ(xErrno_Ok, xRtcTurnPermissionReady(turn, now, &addr));
  }

  void bind(uint16_t &channel) {
    ASSERT_EQ(xErrno_Again, xRtcTurnHandleChannelBind(turn, now, &peer));
    ASSERT_NO_FATAL_FAILURE(request(kBind));
    destination(peer);
    const auto attr = rtcStunFind(&sent, kChannel);
    ASSERT_EQ(4u, attr.size);
    channel = stunGet16(attr.data);
    ASSERT_GE(channel, 0x4000);
    ASSERT_LE(channel, 0x4fff);
    EXPECT_EQ(0, stunGet16(attr.data + 2));
    feed(Message(0x0109, wire).signed_bytes());
    EXPECT_EQ(xErrno_Ok, xRtcTurnHandleChannelBind(turn, now, &peer));
  }
};

TEST_F(TurnTest, OnlyAcceptedMatchingAuthenticatedResponsesAdvanceState) {
  start();
  ASSERT_EQ(xErrno_InvalidState, xRtcTurnStart(turn, now));
  ASSERT_NO_FATAL_FAILURE(challenge());
  const auto ok       = allocation(600);
  Bytes      wrong_id = wire;
  wrong_id[8] ^= 1;
  feed(Message(0x0103, wrong_id).signed_bytes());
  feed(Message(0x0104, wire).add(kLifetime, number(10)).signed_bytes());
  Bytes invalid = ok;
  invalid.back() ^= 1;
  feed(invalid);
  xRtcTurnState state;
  ASSERT_EQ(xErrno_Ok, xRtcTurnGetState(turn, &state, nullptr, nullptr));
  EXPECT_EQ(xRtcTurnState_Allocating, state);
  deadline(500 * kMs);
  tick(500 * kMs);
  feed(ok);
  feed(ok);
  event(xRtcTurnState_Allocated);
  xRtcTurnEvent extra;
  EXPECT_EQ(xErrno_Again, xRtcTurnPollEvent(turn, &extra));
  idle();
  deadline(now + 480 * kSecond);
}

TEST_F(TurnTest, StaleNonceRetriesOnceWithNewTransaction) {
  start();
  ASSERT_NO_FATAL_FAILURE(challenge());
  auto stale = Message(0x0113, wire)
                 .add(RTC_ERROR_CODE, {0, 0, 4, 38})
                 .add(kRealm, text("example.test"))
                 .add(kNonce, text("second"))
                 .signed_bytes();
  feed(stale);
  ASSERT_NO_FATAL_FAILURE(request(kAllocate));
  attribute(kNonce, text("second"));
  EXPECT_NE(0, std::memcmp(stale.data() + 8, wire.data() + 8, 12));
  feed(stale);
  feed(Message(0x0113, wire)
         .add(RTC_ERROR_CODE, {0, 0, 4, 38})
         .add(kRealm, text("example.test"))
         .add(kNonce, text("third"))
         .signed_bytes());
  event(xRtcTurnState_Failed, xErrno_SysError);
  drained();
}

TEST_F(TurnTest, ZeroLifetimeDoesNotCreateAnAllocation) {
  start();
  ASSERT_NO_FATAL_FAILURE(challenge());
  feed(allocation(0));
  event(xRtcTurnState_Failed, xErrno_InvalidArg);
  drained();
}

TEST_F(TurnTest, MissingRelayedAddressEndsAllocate) {
  start();
  ASSERT_NO_FATAL_FAILURE(challenge());
  feed(Message(0x0103, wire)
         .endpoint(RTC_XOR_MAPPED, mapped)
         .add(kLifetime, number(600))
         .signed_bytes());
  event(xRtcTurnState_Failed, xErrno_InvalidArg);
  drained();
}

TEST_F(TurnTest, WriteAcceptanceStartsUdpBackoffAndRetryPreservesBytes) {
  start();
  xRtcTurnWrite out;
  ASSERT_EQ(xErrno_Ok, xRtcTurnPollWrite(turn, now, &out));
  const uint64_t id = out.id;
  const Bytes    original(out.data, out.data + out.size);
  EXPECT_EQ(xErrno_InvalidState, xRtcTurnPollWrite(turn, now, &out));
  EXPECT_EQ(xErrno_InvalidState, xRtcTurnClose(turn, now));
  EXPECT_EQ(xErrno_InvalidState, xRtcTurnHandleTimeout(turn, now));
  EXPECT_EQ(xErrno_InvalidArg, xRtcTurnHandleWriteResult(turn, now, id + 1, xErrno_Ok));
  EXPECT_EQ(original, Bytes(out.data, out.data + out.size));
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWriteResult(turn, now, id, xErrno_Again));
  tick(60 * kSecond);
  feed(Message(0x0113, original).add(RTC_ERROR_CODE, {0, 0, 4, 3}).bytes);
  drained();
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWritable(turn, now));
  ASSERT_EQ(xErrno_Ok, xRtcTurnPollWrite(turn, now, &out));
  EXPECT_EQ(id, out.id);
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWriteResult(turn, now, id, xErrno_Ok));
  const uint64_t accepted = now;
  for (uint64_t ms : {500, 1500, 3500, 7500, 15500, 31500}) {
    const auto at = accepted + ms * kMs;
    deadline(at);
    tick(at - 1);
    idle();
    tick(at);
    tick(at);
    ASSERT_NO_FATAL_FAILURE(submit());
    EXPECT_EQ(original, wire);
    idle();
  }
  deadline(accepted + kTimeout);
  tick(accepted + kTimeout);
  event(xRtcTurnState_Failed, xErrno_Timeout);
  drained();
}

TEST_F(TurnTest, StreamNeverRetransmitsAndRejectsBadIntegrity) {
  start(xRtcTurnTransport_Stream);
  ASSERT_NO_FATAL_FAILURE(challenge());
  deadline(kTimeout);
  tick(kSecond);
  idle();
  Bytes invalid = allocation(600);
  invalid.back() ^= 1;
  feed(invalid);
  event(xRtcTurnState_Failed, xErrno_InvalidState);
  drained();
}

TEST_F(TurnTest, PermissionByIpAndIndicationsPreserveEmptyDatagrams) {
  start();
  ASSERT_NO_FATAL_FAILURE(allocate());
  auto other = peer;
  ++other.port;
  EXPECT_EQ(xErrno_Again, xRtcTurnHandleWrite(turn, now, &other, nullptr, 0));
  ASSERT_EQ(xErrno_Again, xRtcTurnHandlePermission(turn, now, &peer));
  ASSERT_EQ(xErrno_Again, xRtcTurnHandlePermission(turn, now, &other));
  bool     ready   = true;
  uint64_t expires = 1;
  ASSERT_EQ(xErrno_Ok, xRtcTurnPermissionState(turn, now, &other, &ready, &expires));
  EXPECT_FALSE(ready);
  EXPECT_EQ(0u, expires);
  ASSERT_NO_FATAL_FAILURE(request(kPermission));
  destination(peer);
  idle();
  feed(indication(peer, {7}));
  feed(Message(0x0108, wire).signed_bytes());
  ASSERT_EQ(xErrno_Ok, xRtcTurnPermissionState(turn, now, &other, &ready, &expires));
  EXPECT_TRUE(ready);
  EXPECT_EQ(300 * kSecond, expires);
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &other, nullptr, 0));
  ASSERT_NO_FATAL_FAILURE(request(0x0016, false));
  destination(other);
  attribute(kData, {});
  feed(indication(address(5, 7000), {1}));
  feed(Message(0x0017).endpoint(kPeer, other).bytes);
  feed(indication(other, {}));
  feed(indication(peer, {0, 0xff, 42}));
  read(other, {});
  read(peer, {0, 0xff, 42});
  xRtcTurnRead empty;
  EXPECT_EQ(xErrno_Again, xRtcTurnPollRead(turn, &empty));
}

TEST_F(TurnTest, ChannelIsPortSpecificAndCreatesPermission) {
  start();
  ASSERT_NO_FATAL_FAILURE(allocate());
  uint16_t channel = 0;
  ASSERT_NO_FATAL_FAILURE(bind(channel));
  const Bytes payload = {0x16, 0x80, 0};
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &peer, payload.data(), payload.size()));
  ASSERT_NO_FATAL_FAILURE(submit());
  EXPECT_TRUE(wire == channel_data(channel, payload, false) ||
              wire == channel_data(channel, payload, true));
  auto other = peer;
  ++other.port;
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &other, payload.data(), payload.size()));
  ASSERT_NO_FATAL_FAILURE(request(0x0016, false));
  destination(other);
  attribute(kData, payload);
  feed(channel_data(channel + 1, payload, false));
  feed({static_cast<uint8_t>(channel >> 8), static_cast<uint8_t>(channel), 0, 2, 1});
  auto partial_padding = channel_data(channel, {3}, true);
  partial_padding.pop_back();
  feed(partial_padding);
  feed(channel_data(channel, payload, false));
  feed(channel_data(channel, {9}, true));
  feed(channel_data(channel, {}, false));
  read(peer, payload);
  read(peer, {9});
  read(peer, {});
}

TEST_F(TurnTest, UdpPayloadLimitIncludesTheSelectedEnvelope) {
  start();
  ASSERT_NO_FATAL_FAILURE(allocate());
  ASSERT_NO_FATAL_FAILURE(permit(peer));
  constexpr size_t kUdpLimit  = 65507;
  constexpr size_t kSendLimit = (kUdpLimit - 44) & ~kPaddingMask;
  Bytes            payload(kUdpLimit, 0x80);
  EXPECT_EQ(xErrno_InvalidArg,
            xRtcTurnHandleWrite(turn, now, &peer, payload.data(), kSendLimit + 1));
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &peer, payload.data(), kSendLimit));
  ASSERT_NO_FATAL_FAILURE(request(0x0016, false));
  EXPECT_LE(wire.size(), kUdpLimit);
  attribute(kData, Bytes(kSendLimit, 0x80));
  uint16_t channel = 0;
  ASSERT_NO_FATAL_FAILURE(bind(channel));
  EXPECT_EQ(xErrno_InvalidArg,
            xRtcTurnHandleWrite(turn, now, &peer, payload.data(), kUdpLimit - 3));
  payload.resize(kUdpLimit - 4);
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &peer, payload.data(), payload.size()));
  ASSERT_NO_FATAL_FAILURE(submit());
  EXPECT_EQ(kUdpLimit, wire.size());
  feed(wire);
  read(peer, payload);
  idle();
}

TEST_F(TurnTest, StreamSplitsHeadersPayloadAndPaddingAcrossIpv6Frames) {
  server  = address(1, 3478, true);
  relayed = address(2, 5000, true);
  mapped  = address(3, 6000, true);
  peer    = address(4, 7000, true);
  start(xRtcTurnTransport_Stream);
  ASSERT_NO_FATAL_FAILURE(challenge());
  const Bytes ok = allocation(600);
  for (uint8_t byte : ok)
    feed({byte});
  event(xRtcTurnState_Allocated);
  uint16_t channel = 0;
  ASSERT_NO_FATAL_FAILURE(bind(channel));
  const Bytes payload = {1, 2, 3, 4, 5};
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &peer, payload.data(), payload.size()));
  ASSERT_NO_FATAL_FAILURE(submit());
  EXPECT_EQ(channel_data(channel, payload, true), wire);
  auto other = peer;
  ++other.port;
  Bytes frames = wire;
  append(frames, indication(other, {0x80}));
  append(frames, channel_data(channel, {}, true));
  for (size_t split = 1; split < frames.size(); ++split) {
    ASSERT_EQ(xErrno_Ok, xRtcTurnHandleRead(turn, now, frames.data(), split));
    ASSERT_EQ(xErrno_Ok,
              xRtcTurnHandleRead(turn, now, frames.data() + split, frames.size() - split));
    ASSERT_NO_FATAL_FAILURE(read(peer, payload));
    ASSERT_NO_FATAL_FAILURE(read(other, {0x80}));
    ASSERT_NO_FATAL_FAILURE(read(peer, {}));
  }
}

TEST_F(TurnTest, StreamBoundsEachFrameInsteadOfTheReadBatch) {
  start(xRtcTurnTransport_Stream);
  ASSERT_NO_FATAL_FAILURE(allocate());
  uint16_t channel = 0;
  ASSERT_NO_FATAL_FAILURE(bind(channel));
  Bytes first(49001, 0x35), second(43000, 0x72);
  Bytes frames = channel_data(channel, first, true);
  append(frames, indication(peer, second));
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleRead(turn, now, frames.data(), 39000));
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleRead(turn, now, frames.data() + 39000, frames.size() - 39000));
  read(peer, first);
  read(peer, second);
  feed(frames);
  read(peer, first);
  read(peer, second);
}

TEST_F(TurnTest, BackpressureKeepsOrderAcrossWritableAndRejectsOversize) {
  start(xRtcTurnTransport_Stream, 2);
  ASSERT_NO_FATAL_FAILURE(allocate());
  ASSERT_NO_FATAL_FAILURE(permit(peer));
  uint8_t value = 42;
  EXPECT_EQ(xErrno_InvalidArg, xRtcTurnHandleWrite(turn, now, &peer, &value, SIZE_MAX));
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &peer, &value, 1));
  value = 9;
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &peer, &value, 1));
  EXPECT_EQ(xErrno_Again, xRtcTurnWriteReady(turn, now, &peer));
  EXPECT_EQ(xErrno_Again, xRtcTurnHandleWrite(turn, now, &peer, nullptr, 0));
  ASSERT_NO_FATAL_FAILURE(submit(xErrno_Again));
  const Bytes blocked = wire;
  idle();
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWritable(turn, now));
  ASSERT_NO_FATAL_FAILURE(request(0x0016, false));
  EXPECT_EQ(blocked, wire);
  attribute(kData, {42});
  EXPECT_EQ(xErrno_Ok, xRtcTurnWriteReady(turn, now, &peer));
  ASSERT_NO_FATAL_FAILURE(request(0x0016, false));
  attribute(kData, {9});
  idle();
}

TEST_F(TurnTest, WaitingPeerRequestsResumeAndAllocationRefreshHasReservedCapacity) {
  start(xRtcTurnTransport_Stream, 1);
  ASSERT_NO_FATAL_FAILURE(allocate(10));
  auto next = address(5, 7001);
  auto last = address(6, 7002);
  EXPECT_EQ(xErrno_Again, xRtcTurnHandlePermission(turn, now, &peer));
  EXPECT_EQ(xErrno_Again, xRtcTurnHandlePermission(turn, now, &next));
  EXPECT_EQ(xErrno_Again, xRtcTurnHandleChannelBind(turn, now, &last));
  ASSERT_NO_FATAL_FAILURE(request(kPermission));
  destination(peer);
  const auto first = wire;
  idle();
  deadline(8 * kSecond);
  tick(8 * kSecond);
  ASSERT_NO_FATAL_FAILURE(request(kRefresh));
  attribute(kLifetime, number(10));
  feed(Message(0x0104, wire).add(kLifetime, number(120)).signed_bytes());
  idle();
  feed(Message(0x0108, first).signed_bytes());
  ASSERT_NO_FATAL_FAILURE(request(kPermission));
  destination(next);
  feed(Message(0x0108, wire).signed_bytes());
  ASSERT_NO_FATAL_FAILURE(request(kBind));
  destination(last);
  feed(Message(0x0109, wire).signed_bytes());
  EXPECT_EQ(xErrno_Ok, xRtcTurnPermissionReady(turn, now, &last));
  idle();
}

TEST_F(TurnTest, FullPeerTableAdmitsTheLastCandidateAsTransactionsComplete) {
  start();
  ASSERT_NO_FATAL_FAILURE(allocate());
  ASSERT_GT(XRTC_TURN_PERMISSIONS, 32);
  std::vector<Bytes> requests;
  for (unsigned i = 0; i < XRTC_TURN_PERMISSIONS; ++i) {
    const auto addr = address(static_cast<uint8_t>(10 + i), 5000);
    ASSERT_EQ(xErrno_Again, xRtcTurnHandlePermission(turn, now, &addr));
  }
  const auto extra = address(200, 5000);
  EXPECT_EQ(xErrno_NoMemory, xRtcTurnHandlePermission(turn, now, &extra));
  for (unsigned i = 0; i < XRTC_TURN_PERMISSIONS; ++i) {
    if (i >= XRTC_TURN_QUEUE_CAPACITY) {
      idle();
      feed(Message(0x0108, requests[i - XRTC_TURN_QUEUE_CAPACITY]).signed_bytes());
    }
    ASSERT_NO_FATAL_FAILURE(request(kPermission));
    destination(address(static_cast<uint8_t>(10 + i), 5000));
    requests.push_back(wire);
  }
  feed(Message(0x0108, wire).signed_bytes());
  const auto last = address(9 + XRTC_TURN_PERMISSIONS, 5000);
  EXPECT_EQ(xErrno_Ok, xRtcTurnWriteReady(turn, now, &last));
  EXPECT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &last, nullptr, 0));
  ASSERT_NO_FATAL_FAILURE(request(0x0016, false));
  destination(last);
  feed(Message(0x0118, requests[requests.size() - 2])
         .add(RTC_ERROR_CODE, {0, 0, 4, 3})
         .signed_bytes());
  ASSERT_NO_FATAL_FAILURE(permit(extra));
}

TEST_F(TurnTest, DeniedPermissionReportsFailureOnceAndAllowsExplicitRetry) {
  start();
  ASSERT_NO_FATAL_FAILURE(allocate());
  ASSERT_EQ(xErrno_Again, xRtcTurnHandlePermission(turn, now, &peer));
  ASSERT_NO_FATAL_FAILURE(request(kPermission));
  feed(Message(0x0118, wire).add(RTC_ERROR_CODE, {0, 0, 4, 3}).signed_bytes());
  EXPECT_EQ(xErrno_SysError, xRtcTurnHandlePermission(turn, now, &peer));
  idle();
  ASSERT_NO_FATAL_FAILURE(permit(peer));
}

TEST_F(TurnTest, StaleNonceOnPermissionReusesItsSlotAndUpdatesDeferredRequests) {
  start(xRtcTurnTransport_UDP, 1);
  ASSERT_NO_FATAL_FAILURE(allocate());
  auto other = address(5, 8111);
  ASSERT_EQ(xErrno_Again, xRtcTurnHandlePermission(turn, now, &peer));
  ASSERT_EQ(xErrno_Again, xRtcTurnHandlePermission(turn, now, &other));
  ASSERT_NO_FATAL_FAILURE(request(kPermission));
  const Bytes old = wire;
  feed(Message(0x0118, old)
         .add(RTC_ERROR_CODE, {0, 0, 4, 38})
         .add(kRealm, text("example.test"))
         .add(kNonce, text("next"))
         .signed_bytes());
  ASSERT_NO_FATAL_FAILURE(request(kPermission));
  destination(peer);
  attribute(kNonce, text("next"));
  feed(Message(0x0108, old).signed_bytes());
  EXPECT_EQ(xErrno_Again, xRtcTurnPermissionReady(turn, now, &peer));
  feed(Message(0x0108, wire).signed_bytes());
  ASSERT_NO_FATAL_FAILURE(request(kPermission));
  destination(other);
  attribute(kNonce, text("next"));
  feed(Message(0x0108, wire).signed_bytes());
  idle();
}

TEST_F(TurnTest, ChannelCapacityIsReleasedOnPermanentSubmissionFailure) {
  start();
  ASSERT_NO_FATAL_FAILURE(allocate());
  for (unsigned i = 0; i < XRTC_TURN_CHANNELS; ++i) {
    ++peer.port;
    EXPECT_EQ(xErrno_Again, xRtcTurnHandleChannelBind(turn, now, &peer));
  }
  ++peer.port;
  EXPECT_EQ(xErrno_NoMemory, xRtcTurnHandleChannelBind(turn, now, &peer));
  ASSERT_NO_FATAL_FAILURE(submit(xErrno_Cancelled));
  EXPECT_EQ(xErrno_Again, xRtcTurnHandleChannelBind(turn, now, &peer));
  for (unsigned i = 0; i < XRTC_TURN_CHANNELS; ++i) {
    ASSERT_NO_FATAL_FAILURE(request(kBind));
    feed(Message(0x0109, wire).signed_bytes());
  }
  destination(peer);
  EXPECT_EQ(xErrno_Ok, xRtcTurnHandleChannelBind(turn, now, &peer));
  idle();
}

TEST_F(TurnTest, FullReadAndWriteQueuesStillProcessRefresh) {
  start(xRtcTurnTransport_Stream, 1);
  ASSERT_NO_FATAL_FAILURE(allocate(10));
  ASSERT_NO_FATAL_FAILURE(permit(peer));
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &peer, nullptr, 0));
  tick(8 * kSecond);
  ASSERT_NO_FATAL_FAILURE(request(kRefresh));
  Bytes frames = indication(peer, {1});
  append(frames, indication(peer, {2}));
  append(frames, Message(0x0104, wire).add(kLifetime, number(100)).signed_bytes());
  feed(frames);
  read(peer, {1});
  uint32_t lifetime = 0;
  ASSERT_EQ(xErrno_Ok, xRtcTurnGetState(turn, nullptr, nullptr, &lifetime));
  EXPECT_EQ(100u, lifetime);
  ASSERT_NO_FATAL_FAILURE(request(0x0016, false));
  idle();
}

TEST_F(TurnTest, ChannelBindSupersedesPendingPermissionAndRenewsBoth) {
  start();
  ASSERT_NO_FATAL_FAILURE(allocate());
  ASSERT_EQ(xErrno_Again, xRtcTurnHandlePermission(turn, now, &peer));
  ASSERT_NO_FATAL_FAILURE(request(kPermission));
  const auto old     = wire;
  uint16_t   channel = 0;
  ASSERT_NO_FATAL_FAILURE(bind(channel));
  feed(Message(0x0118, old).add(RTC_ERROR_CODE, {0, 0, 4, 3}).signed_bytes());
  deadline(30 * kSecond);
  tick(30 * kSecond);
  ASSERT_NO_FATAL_FAILURE(request(kBind));
  attribute(kChannel, number(static_cast<uint32_t>(channel) << 16));
  idle();
  feed(Message(0x0109, wire).signed_bytes());
  bool     ready;
  uint64_t expires;
  ASSERT_EQ(xErrno_Ok, xRtcTurnPermissionState(turn, now, &peer, &ready, &expires));
  EXPECT_TRUE(ready);
  EXPECT_EQ(now + 300 * kSecond, expires);
  deadline(60 * kSecond);
}

TEST_F(TurnTest, FailedChannelRenewalFallsBackToIndications) {
  start();
  ASSERT_NO_FATAL_FAILURE(allocate());
  uint16_t channel = 0;
  ASSERT_NO_FATAL_FAILURE(bind(channel));
  tick(30 * kSecond);
  ASSERT_NO_FATAL_FAILURE(request(kBind));
  feed(Message(0x0119, wire).add(RTC_ERROR_CODE, {0, 0, 4, 3}).signed_bytes());
  ASSERT_NO_FATAL_FAILURE(request(kPermission));
  feed(Message(0x0108, wire).signed_bytes());
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &peer, nullptr, 0));
  ASSERT_NO_FATAL_FAILURE(request(0x0016, false));
  feed(channel_data(channel, {1}, false));
  xRtcTurnRead data;
  EXPECT_EQ(xErrno_Again, xRtcTurnPollRead(turn, &data));
}

TEST_F(TurnTest, FailedPermissionRenewalEndsOnlyThatHost) {
  start();
  ASSERT_NO_FATAL_FAILURE(allocate());
  ASSERT_NO_FATAL_FAILURE(permit(peer));
  now              = kSecond;
  const auto other = address(5, 8000);
  ASSERT_NO_FATAL_FAILURE(permit(other));
  tick(30 * kSecond);
  ASSERT_NO_FATAL_FAILURE(request(kPermission));
  feed(Message(0x0118, wire).add(RTC_ERROR_CODE, {0, 0, 4, 3}).signed_bytes());
  EXPECT_EQ(xErrno_Again, xRtcTurnPermissionReady(turn, now, &peer));
  EXPECT_EQ(xErrno_Ok, xRtcTurnPermissionReady(turn, now, &other));
  deadline(31 * kSecond);
  idle();
}

TEST_F(TurnTest, ExpiryDropsBlockedPayloadEvenIfPermissionIsGrantedAgain) {
  start(xRtcTurnTransport_Stream, 1, 600000);
  ASSERT_NO_FATAL_FAILURE(allocate());
  ASSERT_NO_FATAL_FAILURE(permit(peer));
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &peer, nullptr, 0));
  ASSERT_NO_FATAL_FAILURE(submit(xErrno_Again));
  deadline(240 * kSecond);
  tick(240 * kSecond);
  idle();
  deadline(300 * kSecond);
  tick(300 * kSecond);
  EXPECT_EQ(xErrno_Again, xRtcTurnPermissionReady(turn, now, &peer));
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWritable(turn, now));
  ASSERT_NO_FATAL_FAILURE(request(kPermission));
  feed(Message(0x0108, wire).signed_bytes());
  idle();
  EXPECT_EQ(xErrno_Ok, xRtcTurnWriteReady(turn, now, &peer));
}

TEST_F(TurnTest, RefreshErrorEndsAllocationAndClearsTraffic) {
  start();
  ASSERT_NO_FATAL_FAILURE(allocate(10));
  ASSERT_NO_FATAL_FAILURE(permit(peer));
  tick(8 * kSecond);
  ASSERT_NO_FATAL_FAILURE(request(kRefresh));
  feed(indication(peer, {1}));
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &peer, nullptr, 0));
  feed(Message(0x0114, wire).add(RTC_ERROR_CODE, {0, 0, 4, 37}).signed_bytes());
  event(xRtcTurnState_Failed, xErrno_NotFound);
  drained();
}

TEST_F(TurnTest, LateRefreshCannotReviveExpiredAllocation) {
  start(xRtcTurnTransport_Stream);
  ASSERT_NO_FATAL_FAILURE(allocate(10));
  tick(8 * kSecond);
  ASSERT_NO_FATAL_FAILURE(request(kRefresh));
  deadline(10 * kSecond);
  now = 10 * kSecond;
  feed(Message(0x0104, wire).add(kLifetime, number(600)).signed_bytes());
  event(xRtcTurnState_Failed, xErrno_Timeout);
  drained();
}

TEST_F(TurnTest, SilentStreamRefreshTimesOutBeforeTheOldAllocationExpires) {
  start(xRtcTurnTransport_Stream);
  ASSERT_NO_FATAL_FAILURE(allocate());
  tick(480 * kSecond);
  ASSERT_NO_FATAL_FAILURE(request(kRefresh));
  const uint64_t due = now + kTimeout;
  deadline(due);
  tick(due - 1);
  idle();
  tick(due);
  feed(Message(0x0104, wire).add(kLifetime, number(600)).signed_bytes());
  event(xRtcTurnState_Failed, xErrno_Timeout);
  drained();
}

TEST_F(TurnTest, ExpiredTransactionIgnoresResponseBeforeNextTimerCall) {
  start();
  ASSERT_NO_FATAL_FAILURE(challenge());
  now = kTimeout;
  feed(allocation(600));
  event(xRtcTurnState_Failed, xErrno_Timeout);
  drained();
}

TEST_F(TurnTest, PermanentTransportFailureEndsAttemptOnce) {
  start();
  ASSERT_NO_FATAL_FAILURE(submit(xErrno_SysError));
  event(xRtcTurnState_Failed, xErrno_SysError);
  tick(kTimeout);
  drained();
}

TEST_F(TurnTest, CloseReplacesSaturatedQueuesWithOneAuthenticatedRelease) {
  start(xRtcTurnTransport_UDP, 1);
  ASSERT_NO_FATAL_FAILURE(allocate());
  ASSERT_NO_FATAL_FAILURE(permit(peer));
  feed(indication(peer, {1}));
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWrite(turn, now, &peer, nullptr, 0));
  ASSERT_EQ(xErrno_Again, xRtcTurnHandleChannelBind(turn, now, &peer));
  ASSERT_EQ(xErrno_Ok, xRtcTurnClose(turn, now));
  ASSERT_EQ(xErrno_Ok, xRtcTurnClose(turn, now));
  event(xRtcTurnState_Closed);
  ASSERT_NO_FATAL_FAILURE(submit(xErrno_Again));
  const Bytes release = wire;
  idle();
  ASSERT_EQ(xErrno_Ok, xRtcTurnHandleWritable(turn, now));
  ASSERT_NO_FATAL_FAILURE(request(kRefresh));
  EXPECT_EQ(release, wire);
  attribute(kLifetime, number(0));
  tick(kTimeout);
  feed(Message(0x0104, wire).add(kLifetime, number(0)).signed_bytes());
  ASSERT_EQ(xErrno_Ok, xRtcTurnClose(turn, now));
  drained();
}

TEST_F(TurnTest, CloseBeforeAnyAcceptedWriteNeedsNoRelease) {
  start();
  ASSERT_NO_FATAL_FAILURE(submit(xErrno_Again));
  ASSERT_EQ(xErrno_Ok, xRtcTurnClose(turn, now));
  event(xRtcTurnState_Closed);
  drained();
}

TEST_F(TurnTest, CloseWithAllocateInFlightReleasesOnceAndIgnoresLateSuccess) {
  start();
  ASSERT_NO_FATAL_FAILURE(challenge());
  ASSERT_EQ(xErrno_Ok, xRtcTurnClose(turn, now));
  feed(allocation(600));
  event(xRtcTurnState_Closed);
  ASSERT_NO_FATAL_FAILURE(request(kRefresh));
  attribute(kLifetime, number(0));
  drained();
}

TEST_F(TurnTest, UnchallengedAllocationReleasesOnlyWhileLive) {
  start();
  ASSERT_NO_FATAL_FAILURE(request(kAllocate, false));
  feed(Message(0x0103, wire)
         .endpoint(kRelayed, relayed)
         .endpoint(RTC_XOR_MAPPED, mapped)
         .add(kLifetime, number(10))
         .bytes);
  event(xRtcTurnState_Allocated, xErrno_Ok, 10);
  tick(8 * kSecond);
  ASSERT_NO_FATAL_FAILURE(request(kRefresh, false));
  feed(Message(0x0104, wire).add(kLifetime, number(5)).bytes);
  deadline(12 * kSecond);
  now = 13 * kSecond;
  ASSERT_EQ(xErrno_Ok, xRtcTurnClose(turn, now));
  event(xRtcTurnState_Closed);
  drained();
}
} // namespace
