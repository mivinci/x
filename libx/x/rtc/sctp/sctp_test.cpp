/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sctp_private.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <vector>

#include <gtest/gtest.h>

namespace {

constexpr uint64_t kMs = 1000000;
using Bytes            = std::vector<uint8_t>;
using Filter           = std::function<bool(bool, const Bytes &)>;

uint16_t get16(const Bytes &p, size_t i) {
  return static_cast<uint16_t>((p[i] << 8) | p[i + 1]);
}

uint32_t get32(const Bytes &p, size_t i) {
  return (static_cast<uint32_t>(get16(p, i)) << 16) | get16(p, i + 2);
}

void checksum(Bytes &p) {
  std::fill(p.begin() + 8, p.begin() + 12, 0);
  uint32_t crc = UINT32_MAX;
  for (uint8_t byte : p) {
    crc ^= byte;
    for (int i = 0; i < 8; ++i)
      crc = (crc >> 1) ^ ((crc & 1) ? 0x82f63b78U : 0);
  }
  for (int i = 0; i < 4; ++i)
    p[8 + i] = static_cast<uint8_t>(~crc >> (8 * i));
}

Bytes payload(size_t size) {
  Bytes data(size);
  for (size_t i = 0; i < size; ++i)
    data[i] = static_cast<uint8_t>(i * 197 + i / 257);
  return data;
}

struct Endpoint {
  xRtcSctp handle = nullptr;
  uint64_t now    = 0;

  Endpoint()                            = default;
  Endpoint(const Endpoint &)            = delete;
  Endpoint &operator=(const Endpoint &) = delete;
  ~Endpoint() {
    xRtcSctpDestroy(handle);
  }

  void start(uint8_t seed, const xRtcSctpConfig &config = {}) {
    std::array<uint8_t, XRTC_SCTP_SEED_SIZE> nonce;
    nonce.fill(seed);
    nonce[4] = nonce[5] = nonce[6] = 0xff;
    nonce[7]                       = 0xfe;
    ASSERT_EQ(xRtcSctpCreate(&config, &handle), xErrno_Ok);
    ASSERT_EQ(xRtcSctpStart(handle, now, nonce.data()), xErrno_Ok);
  }

  xRtcSctpStats stats() const {
    xRtcSctpStats result{};
    EXPECT_EQ(xRtcSctpGetStats(handle, &result), xErrno_Ok);
    return result;
  }

  uint64_t due() const {
    uint64_t deadline = UINT64_MAX;
    xErrno   result   = xRtcSctpPollTimeout(handle, &deadline);
    EXPECT_TRUE(result == xErrno_Ok || result == xErrno_Again);
    return result == xErrno_Ok ? deadline : UINT64_MAX;
  }

  void tick(uint64_t time) {
    now = time;
    ASSERT_EQ(xRtcSctpHandleTimeout(handle, now), xErrno_Ok);
  }

  Bytes take(xErrno result = xErrno_Ok, uint64_t *id = nullptr) {
    xRtcSctpWrite w{};
    xErrno        status = xRtcSctpPollWrite(handle, now, &w);
    if (status == xErrno_Again) return {};
    EXPECT_EQ(status, xErrno_Ok);
    if (status) return {};
    if (id) *id = w.id;
    Bytes p(w.data, w.data + w.size);
    EXPECT_EQ(xRtcSctpHandleWriteResult(handle, now, w.id, result), xErrno_Ok);
    return p;
  }

  void input(const Bytes &packet) {
    ASSERT_FALSE(packet.empty());
    ASSERT_EQ(xRtcSctpHandleRead(handle, now, packet.data(), packet.size()), xErrno_Ok);
  }

  xErrno send(const Bytes &data, uint16_t stream = 0, bool ordered = true,
              xRtcSctpReliability policy = xRtcSctpReliability_Reliable, uint32_t limit = 0,
              uint32_t ppid = 53) {
    xRtcSctpMessage m{stream, ppid, ordered, policy, limit, data.data(), data.size()};
    return xRtcSctpHandleWrite(handle, now, &m);
  }

  void expectRead(const Bytes &data, uint16_t stream = 0, uint16_t generation = 0,
                  uint32_t ppid = 53, bool unordered = false) {
    xRtcSctpRead read{};
    ASSERT_EQ(xRtcSctpPollRead(handle, &read), xErrno_Ok);
    EXPECT_EQ(read.stream, stream);
    EXPECT_EQ(read.stream_generation, generation);
    EXPECT_EQ(read.ppid, ppid);
    EXPECT_EQ(read.unordered, unordered);
    EXPECT_EQ(Bytes(read.data, read.data + read.size), data);
    xRtcSctpReadRelease(&read);
  }

  void empty() {
    xRtcSctpRead read{};
    EXPECT_EQ(xRtcSctpPollRead(handle, &read), xErrno_Again);
    xRtcSctpReadRelease(&read);
  }

  std::vector<xRtcSctpEvent> events(xRtcSctpEventKind kind) {
    std::vector<xRtcSctpEvent> items;
    xRtcSctpEvent              event{};
    while (xRtcSctpPollEvent(handle, &event) == xErrno_Ok)
      if (event.kind == kind) items.push_back(event);
    return items;
  }

  void expectReset(uint32_t generation, uint16_t stream = 0) {
    auto resets = events(xRtcSctpEventKind_StreamReset);
    ASSERT_EQ(resets.size(), 1U);
    EXPECT_EQ(resets[0].stream, stream);
    EXPECT_EQ(resets[0].stream_generation, generation);
  }
};

struct Pair {
  Endpoint a;
  Endpoint b;

  void drain(const Filter &drop = {}) {
    for (size_t i = 0; i < 4096; ++i) {
      auto left  = a.take();
      auto right = b.take();
      if (left.empty() && right.empty()) return;
      if (!left.empty() && (!drop || !drop(true, left))) b.input(left);
      if (!right.empty() && (!drop || !drop(false, right))) a.input(right);
    }
    FAIL() << "SCTP output did not quiesce";
  }

  void settle(const Filter &drop = {}) {
    for (size_t i = 0; i < 64; ++i) {
      drain(drop);
      uint64_t time = std::min(a.due(), b.due());
      if (time == UINT64_MAX) return;
      a.tick(time);
      b.tick(time);
    }
    FAIL() << "SCTP timers did not quiesce";
  }

  void connect(const xRtcSctpConfig &left = {}, const xRtcSctpConfig &right = {}) {
    a.start(0x15, left);
    b.start(0x64, right);
    auto init = a.take();
    auto peer = b.take();
    ASSERT_GE(init.size(), 32U);
    ASSERT_GE(peer.size(), 32U);
    ASSERT_EQ(init[12], 1);
    ASSERT_EQ(peer[12], 1);
    EXPECT_NE(get32(init, 16), get32(peer, 16));
    a.input(peer);
    b.input(init);
    drain();
    ASSERT_EQ(a.stats().state, xRtcSctpState_Established);
    ASSERT_EQ(b.stats().state, xRtcSctpState_Established);
    EXPECT_EQ(a.events(xRtcSctpEventKind_Connected).size(), 1U);
    EXPECT_EQ(b.events(xRtcSctpEventKind_Connected).size(), 1U);
    EXPECT_EQ(a.due(), UINT64_MAX);
    EXPECT_EQ(b.due(), UINT64_MAX);
  }
};

TEST(RtcSctp, PacketIntegrityAndCookieRetry) {
  Pair p;
  p.a.start(1);
  p.b.start(2);
  auto init = p.a.take();
  ASSERT_GE(init.size(), 32U);
  auto valid = init;
  checksum(valid);
  EXPECT_EQ(init, valid);
  EXPECT_EQ(get32(init, 4), 0U);
  EXPECT_EQ(get32(init, 28), 0xfffffffeU);
  ASSERT_FALSE(p.b.take().empty());
  valid[18] ^= 1;
  p.b.input(valid);
  valid = init;
  valid[3] ^= 1;
  checksum(valid);
  p.b.input(valid);
  valid     = init;
  valid[15] = 3;
  checksum(valid);
  p.b.input(valid);
  EXPECT_EQ(p.b.stats().packets_dropped, 3U);
  EXPECT_TRUE(p.b.take().empty());
  p.b.input(init);
  p.a.input(p.b.take());
  auto echo = p.a.take();
  ASSERT_GT(echo.size(), 16U);
  EXPECT_EQ(echo[12], 10);
  echo[16] ^= 0x80;
  checksum(echo);
  p.b.input(echo);
  EXPECT_TRUE(p.b.take().empty());
  EXPECT_EQ(p.b.stats().state, xRtcSctpState_Connecting);
  p.a.tick(p.a.due());
  p.b.input(p.a.take());
  auto ack = p.b.take();
  ASSERT_GE(ack.size(), 16U);
  EXPECT_EQ(ack[12], 11);
  p.a.tick(p.a.due());
  p.b.input(p.a.take());
  p.a.input(p.b.take());
  EXPECT_EQ(p.a.events(xRtcSctpEventKind_Connected).size(), 1U);
  EXPECT_EQ(p.b.events(xRtcSctpEventKind_Connected).size(), 1U);
}

TEST(RtcSctp, IndependentClocksAndHandshakeBackoff) {
  Endpoint a, b;
  a.start(1);
  b.start(2);
  auto init = a.take();
  ASSERT_FALSE(init.empty());
  ASSERT_FALSE(b.take().empty());
  ASSERT_EQ(a.due(), 1000 * kMs);
  a.tick(a.due() - 1);
  EXPECT_TRUE(a.take().empty());
  a.tick(a.due());
  a.tick(a.now);
  EXPECT_EQ(a.stats().timeouts, 1U);
  EXPECT_EQ(a.take(), init);
  EXPECT_EQ(a.due(), 3000 * kMs);
  EXPECT_EQ(xRtcSctpHandleTimeout(a.handle, a.now - 1), xErrno_InvalidArg);
  for (int i = 0; i < 16 && a.due() != UINT64_MAX; ++i) {
    a.tick(a.due());
    a.take();
  }
  EXPECT_EQ(a.stats().state, xRtcSctpState_Failed);
  EXPECT_EQ(a.due(), UINT64_MAX);
  auto failed = a.events(xRtcSctpEventKind_Failed);
  ASSERT_EQ(failed.size(), 1U);
  EXPECT_EQ(failed.front().error, xErrno_Timeout);
  EXPECT_EQ(b.due(), 1000 * kMs);
  EXPECT_EQ(b.stats().timeouts, 0U);
}

TEST(RtcSctp, FastRecoveryAcrossTsnWrapAndBidirectionalEcho) {
  Pair p;
  p.connect();
  auto big  = payload(16384);
  auto next = payload(12);
  ASSERT_EQ(p.a.send(big), xErrno_Ok);
  ASSERT_EQ(p.a.send(next), xErrno_Ok);
  auto lost = p.a.take();
  ASSERT_GT(lost.size(), 28U);
  EXPECT_EQ(get32(lost, 16), 0xfffffffeU);
  EXPECT_EQ(get16(lost, 14), lost.size() - 12);
  EXPECT_EQ(lost[13], 2);
  auto second = p.a.take();
  p.b.input(second);
  auto gap = p.b.take();
  ASSERT_GE(gap.size(), 32U);
  EXPECT_EQ(get16(gap, 24), 1);
  EXPECT_EQ(get16(gap, 28), 2);
  for (int i = 0; i < 4; ++i)
    p.a.input(gap);
  p.b.empty();
  int retries = 0;
  p.settle([&](bool from_a, const Bytes &packet) {
    if (from_a && packet == lost) ++retries;
    return false;
  });
  EXPECT_EQ(retries, 1);
  EXPECT_EQ(p.a.stats().fast_retransmissions, 1U);
  EXPECT_EQ(p.a.stats().timeouts, 0U);
  EXPECT_EQ(p.a.stats().data_released, 16396U);
  p.b.input(lost);
  p.b.input(second);
  p.b.expectRead(big);
  p.b.expectRead(next);
  p.b.empty();
  ASSERT_EQ(p.b.send(big), xErrno_Ok);
  p.settle();
  p.a.expectRead(big);
  p.a.empty();
  EXPECT_EQ(p.b.stats().data_released, big.size());
}

TEST(RtcSctp, TimedRetransmitAndWriteBackpressure) {
  Pair p;
  p.connect();
  auto data = payload(100);
  ASSERT_EQ(p.a.send(data, 3, true, xRtcSctpReliability_MaxRetransmits, 1), xErrno_Ok);
  uint64_t first_id = 0;
  auto     first    = p.a.take(xErrno_Again, &first_id);
  EXPECT_TRUE(p.a.take().empty());
  EXPECT_EQ(p.a.due(), UINT64_MAX);
  ASSERT_EQ(xRtcSctpHandleWritable(p.a.handle, 0), xErrno_Ok);
  uint64_t id = 0;
  EXPECT_EQ(p.a.take(xErrno_Ok, &id), first);
  EXPECT_EQ(id, first_id);
  EXPECT_EQ(xRtcSctpHandleWriteResult(p.a.handle, 0, id, xErrno_Ok), xErrno_InvalidState);
  size_t initial = p.a.stats().cwnd;
  p.a.tick(p.a.due());
  EXPECT_LT(p.a.stats().cwnd, initial);
  EXPECT_EQ(p.a.take(xErrno_Again, &id), first);
  p.a.tick(p.a.now + 3000 * kMs);
  EXPECT_EQ(p.a.stats().retransmissions, 0U);
  ASSERT_EQ(xRtcSctpHandleWritable(p.a.handle, p.a.now), xErrno_Ok);
  uint64_t retry_id = 0;
  auto     retry    = p.a.take(xErrno_Ok, &retry_id);
  EXPECT_EQ(retry_id, id);
  EXPECT_EQ(retry, first);
  EXPECT_EQ(p.a.due(), p.a.now + 2000 * kMs);
  p.b.tick(p.a.now);
  p.b.input(retry);
  p.settle();
  p.b.expectRead(data, 3);
  EXPECT_EQ(p.a.stats().retransmissions, 1U);
  EXPECT_EQ(p.a.stats().data_released, data.size());
}

TEST(RtcSctp, PartialReliabilityAndForwardRetry) {
  for (bool timed : {false, true}) {
    Pair p;
    p.connect();
    auto mode = timed ? xRtcSctpReliability_MaxLifetimeMs : xRtcSctpReliability_MaxRetransmits;
    ASSERT_EQ(p.a.send(payload(16384), 1, true, mode, timed ? 50 : 0), xErrno_Ok);
    ASSERT_EQ(p.a.send(payload(12), 1), xErrno_Ok);
    auto lost = p.a.take();
    ASSERT_FALSE(lost.empty());
    if (timed) {
      while (true) {
        auto data = p.a.take();
        if (data.empty()) break;
        p.b.input(data);
      }
      ASSERT_EQ(p.a.due(), 50 * kMs);
      p.a.tick(50 * kMs);
      p.b.tick(50 * kMs);
    }
    int forwards = 0;
    p.settle([&](bool from_a, const Bytes &packet) {
      EXPECT_NE(packet, lost);
      return from_a && packet[12] == 192 && ++forwards == 1;
    });
    EXPECT_GE(forwards, 2);
    EXPECT_EQ(p.a.stats().retransmissions, 0U);
    p.b.input(lost);
    p.b.expectRead(payload(12), 1);
    p.b.empty();
    auto events = p.a.events(xRtcSctpEventKind_StreamReleased);
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[0].stream, 1);
    EXPECT_EQ(events[0].reliability, mode);
    EXPECT_EQ(events[0].value, 16384U);
    EXPECT_EQ(events[1].value, 12U);
    EXPECT_EQ(p.a.stats().data_released, 16396U);
  }
}

TEST(RtcSctp, LifetimeIncludesBlockedWriteAndAcknowledgedPrefix) {
  for (bool prefix : {false, true}) {
    Pair p;
    p.connect();
    ASSERT_EQ(p.a.send(payload(16384), 0, true, xRtcSctpReliability_MaxLifetimeMs, 10), xErrno_Ok);
    if (prefix) {
      p.b.input(p.a.take());
      p.a.input(p.b.take());
    }
    ASSERT_FALSE(p.a.take(xErrno_Again).empty());
    p.a.tick(10 * kMs);
    p.b.tick(10 * kMs);
    ASSERT_EQ(p.a.stats().data_released, 16384U);
    EXPECT_TRUE(p.a.take().empty());
    ASSERT_EQ(xRtcSctpHandleWritable(p.a.handle, p.a.now), xErrno_Ok);
    ASSERT_EQ(p.a.send({9}), xErrno_Ok);
    int forwards = 0;
    p.settle([&](bool from_a, const Bytes &packet) {
      if (from_a && packet[12] == 192) ++forwards;
      return false;
    });
    EXPECT_EQ(forwards, prefix ? 1 : 0);
    p.b.expectRead({9});
    p.b.empty();
    EXPECT_EQ(p.a.stats().data_released, 16385U);
  }
}

TEST(RtcSctp, StreamsUnorderedReassemblyAndBoundedSend) {
  Pair           p;
  xRtcSctpConfig c{};
  c.queue_capacity   = 3;
  c.send_buffer_size = 5000;
  c.outbound_streams = 5;
  c.inbound_streams  = 4;
  p.connect(c, c);
  EXPECT_EQ(p.a.stats().outbound_streams, 4);
  EXPECT_EQ(p.a.send({0}, 4), xErrno_InvalidArg);
  ASSERT_EQ(p.a.send({1}, 1), xErrno_Ok);
  ASSERT_EQ(p.a.send({2}, 1), xErrno_Ok);
  ASSERT_EQ(p.a.send(payload(3000), 3, false), xErrno_Ok);
  EXPECT_EQ(p.a.send({4}, 2), xErrno_Again);
  auto first  = p.a.take();
  auto head   = p.a.take();
  auto middle = p.a.take();
  auto tail   = p.a.take();
  auto second = p.a.take();
  ASSERT_GE(head.size(), 28U);
  EXPECT_EQ(get16(head, 20), 3);
  EXPECT_EQ(head[13], 6);
  p.b.input(tail);
  p.b.input(head);
  p.b.input(head);
  p.b.input(second);
  p.b.empty();
  p.b.input(middle);
  p.b.expectRead(payload(3000), 3, 0, 53, true);
  p.b.empty();
  p.b.input(first);
  p.settle();
  p.b.expectRead({1}, 1);
  p.b.expectRead({2}, 1);
  auto   events     = p.a.events(xRtcSctpEventKind_StreamReleased);
  size_t lengths[4] = {};
  for (const auto &e : events) {
    ASSERT_LT(e.stream, 4);
    lengths[e.stream] += e.value;
  }
  EXPECT_EQ(lengths[1], 2U);
  EXPECT_EQ(lengths[3], 3000U);
  EXPECT_EQ(p.a.send(payload(4500), 3), xErrno_Ok);
  EXPECT_EQ(p.a.send(payload(501), 1), xErrno_Again);
  EXPECT_EQ(p.a.send(payload(500), 1), xErrno_Ok);
}

TEST(RtcSctp, DataChannelPpidWirePaddingAndRelease) {
  Pair p;
  p.connect();
  ASSERT_EQ(p.a.send({3, 0}, 2, false, xRtcSctpReliability_MaxRetransmits, 0, 50), xErrno_Ok);
  ASSERT_EQ(p.a.send({}, 2, true, xRtcSctpReliability_Reliable, 0, 51), xErrno_Ok);
  ASSERT_EQ(p.a.send({0}, 2, true, xRtcSctpReliability_Reliable, 0, 57), xErrno_Ok);
  ASSERT_EQ(p.a.send({1, 2, 3}, 2), xErrno_Ok);
  EXPECT_EQ(p.a.send({0, 0}, 2, true, xRtcSctpReliability_Reliable, 0, 56), xErrno_InvalidArg);
  p.settle();
  p.b.expectRead({3, 0}, 2, 0, 50);
  p.b.expectRead({0}, 2, 0, 56);
  p.b.expectRead({0}, 2, 0, 57);
  p.b.expectRead({1, 2, 3}, 2);
  auto events = p.a.events(xRtcSctpEventKind_StreamReleased);
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events[0].stream, 2);
  EXPECT_EQ(events[0].value, 3U);
  EXPECT_EQ(p.a.stats().data_released, 3U);
}

TEST(RtcSctp, ZeroWindowRecoveryAndLargeMessageReserve) {
  Pair           p;
  xRtcSctpConfig config{};
  config.receive_buffer_size = 64;
  config.queue_capacity      = 1;
  p.connect({}, config);
  ASSERT_EQ(p.a.send(payload(64)), xErrno_Ok);
  p.drain();
  EXPECT_EQ(p.b.stats().rwnd, 0U);
  ASSERT_EQ(p.a.send(payload(16384)), xErrno_Ok);
  EXPECT_TRUE(p.a.take().empty());
  p.drain();
  EXPECT_NE(p.a.due(), UINT64_MAX);
  EXPECT_EQ(p.a.stats().data_released, 64U);
  p.b.expectRead(payload(64));
  EXPECT_EQ(p.b.stats().rwnd, 64U);
  p.settle();
  EXPECT_EQ(p.b.stats().rwnd, 0U);
  p.b.expectRead(payload(16384));
  p.settle();
  EXPECT_EQ(p.a.stats().data_released, 16448U);
  EXPECT_EQ(p.b.stats().rwnd, 64U);
}

TEST(RtcSctp, BacklogWindowUpdatesAccountForBytesAndMessageSlots) {
  Pair           p;
  xRtcSctpConfig config{};
  config.receive_buffer_size = 8;
  config.queue_capacity      = 2;
  p.connect({}, config);
  auto advertise = [&](size_t messages, uint64_t bytes, uint32_t credit) {
    xRtcSctpSetReceiveBacklog(p.b.handle, messages, bytes);
    EXPECT_EQ(credit, p.b.stats().rwnd);
    auto sack = p.b.take();
    ASSERT_GE(sack.size(), 28u);
    EXPECT_EQ(3, sack[12]);
    EXPECT_EQ(credit, get32(sack, 20));
    p.a.input(sack);
    EXPECT_TRUE(p.b.take().empty());
  };
  // Two one-byte empty messages exhaust the slots, even with six bytes free.
  ASSERT_NO_FATAL_FAILURE(advertise(2, 2, 0));
  ASSERT_NO_FATAL_FAILURE(advertise(1, 1, 7));
  ASSERT_NO_FATAL_FAILURE(advertise(1, 8, 0));
  ASSERT_NO_FATAL_FAILURE(advertise(0, 0, 8));
  ASSERT_EQ(xErrno_Ok, p.a.send(payload(5)));
  ASSERT_EQ(xErrno_Ok, p.a.send(payload(4)));
  auto first = p.a.take();
  ASSERT_FALSE(first.empty());
  // The remaining three bytes cannot accept another four-byte DATA chunk.
  EXPECT_TRUE(p.a.take().empty());
  p.b.input(first);
  p.b.expectRead(payload(5));
  p.settle();
  p.b.expectRead(payload(4));
  EXPECT_EQ(9u, p.a.stats().data_released);
}

TEST(RtcSctp, ResponsiveSlowReaderSurvivesRepeatedWindowProbes) {
  Pair           p;
  xRtcSctpConfig config{};
  config.receive_buffer_size = 4;
  p.connect({}, config);
  xRtcSctpSetReceiveBacklog(p.b.handle, 1, 3);
  ASSERT_EQ(xErrno_Ok, p.a.send(payload(4)));
  p.drain();
  auto initial = p.a.stats().cwnd;
  // The receiver replies to every probe. A window smaller than one DATA
  // chunk has the same effect as a zero window for this message.
  for (int i = 0; i < 12; ++i) {
    SCOPED_TRACE(i);
    uint64_t due = p.a.due();
    ASSERT_NE(UINT64_MAX, due);
    p.a.tick(due);
    p.b.tick(due);
    p.drain();
    ASSERT_EQ(xRtcSctpState_Established, p.a.stats().state);
    p.b.empty();
  }
  EXPECT_EQ(initial, p.a.stats().cwnd);
  xRtcSctpSetReceiveBacklog(p.b.handle, 0, 0);
  auto update = p.b.take();
  ASSERT_GE(update.size(), 28u);
  EXPECT_EQ(4u, get32(update, 20));
  p.a.input(update);
  // Do not wait through the last backed-off probe interval after the
  // window reopens. The update itself permits another transmission.
  p.drain();
  p.b.expectRead(payload(4));
  p.settle();
  EXPECT_EQ(4u, p.a.stats().data_released);
  ASSERT_EQ(xErrno_Ok, p.a.send({1}));
  ASSERT_FALSE(p.a.take().empty());
  EXPECT_EQ(p.a.now + XRTC_SCTP_RTO_INITIAL_MS * kMs, p.a.due());
}

TEST(RtcSctp, BlockedWindowUpdateUsesLatestCreditOnRetry) {
  Pair           p;
  xRtcSctpConfig config{};
  config.receive_buffer_size = 8;
  p.connect({}, config);
  xRtcSctpSetReceiveBacklog(p.b.handle, 1, 8);
  auto blocked = p.b.take(xErrno_Again);
  ASSERT_GE(blocked.size(), 28u);
  EXPECT_EQ(0u, get32(blocked, 20));
  xRtcSctpSetReceiveBacklog(p.b.handle, 1, 1);
  EXPECT_TRUE(p.b.take().empty());
  ASSERT_EQ(xErrno_Ok, xRtcSctpHandleWritable(p.b.handle, p.b.now));
  auto retry = p.b.take();
  ASSERT_GE(retry.size(), 28u);
  EXPECT_EQ(3u, retry[12]);
  EXPECT_EQ(get32(blocked, 16), get32(retry, 16));
  EXPECT_EQ(7u, get32(retry, 20));
  EXPECT_TRUE(p.b.take().empty());
}

TEST(RtcSctp, DelayedAckAndMtuProbe) {
  Pair p;
  p.connect();
  ASSERT_EQ(p.a.send({1}), xErrno_Ok);
  p.drain();
  p.b.expectRead({1});
  ASSERT_EQ(p.a.send({2}), xErrno_Ok);
  p.drain();
  EXPECT_EQ(p.b.due(), 200 * kMs);
  p.b.tick(199 * kMs);
  EXPECT_TRUE(p.b.take().empty());
  p.b.tick(200 * kMs);
  p.a.tick(200 * kMs);
  p.a.input(p.b.take());
  p.b.expectRead({2});
  ASSERT_EQ(xRtcSctpUpdateMtu(p.a.handle, p.a.now, 800), xErrno_Ok);
  auto probe = p.a.take();
  ASSERT_EQ(probe.size(), 800U);
  EXPECT_EQ(probe[12], 4);
  p.b.input(probe);
  auto old = p.b.take();
  ASSERT_EQ(xRtcSctpUpdateMtu(p.a.handle, p.a.now, 1000), xErrno_Ok);
  p.a.input(old);
  EXPECT_TRUE(p.a.events(xRtcSctpEventKind_MtuProbe).empty());
  EXPECT_EQ(p.a.take().size(), 1000U);
  p.settle();
  auto events = p.a.events(xRtcSctpEventKind_MtuProbe);
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events[0].value, 1000U);
  ASSERT_EQ(p.a.send(payload(3000)), xErrno_Ok);
  auto data = p.a.take();
  EXPECT_EQ(data.size(), 1000U);
  EXPECT_EQ(xRtcSctpUpdateMtu(p.a.handle, p.a.now, 900), xErrno_Again);
  p.b.input(data);
  p.settle();
  p.b.expectRead(payload(3000));
  EXPECT_EQ(xRtcSctpUpdateMtu(p.a.handle, p.a.now, 900), xErrno_Ok);
  p.settle();
}

TEST(RtcSctp, LostResetResponseDuringImmediateReuse) {
  Pair p;
  p.connect();
  ASSERT_EQ(p.a.send({1}), xErrno_Ok);
  p.settle();
  p.b.expectRead({1});
  uint32_t old = 0;
  ASSERT_EQ(xRtcSctpResetStream(p.a.handle, p.a.now, 0, &old), xErrno_Ok);
  EXPECT_EQ(p.a.send({2}), xErrno_InvalidState);
  Bytes lost;
  p.drain([&](bool from_a, const Bytes &packet) {
    if (!from_a || packet[12] != 130 || get16(packet, 16) != 16) return false;
    lost = packet;
    return true;
  });
  ASSERT_FALSE(lost.empty());
  p.a.expectReset(0);
  EXPECT_TRUE(p.b.events(xRtcSctpEventKind_StreamReset).empty());
  ASSERT_EQ(p.a.send({2}), xErrno_Ok);
  p.drain();
  p.b.empty();
  uint32_t next = 0;
  ASSERT_EQ(xRtcSctpResetStream(p.a.handle, p.a.now, 0, &next), xErrno_Ok);
  EXPECT_EQ(next, old + 1);
  p.drain();
  // A delayed SACK for the reopened stream can precede the old reset timer.
  for (int i = 0; i < 3 && !p.b.stats().timeouts; ++i) {
    const uint64_t due = std::min(p.a.due(), p.b.due());
    ASSERT_NE(due, UINT64_MAX);
    p.a.tick(due);
    p.b.tick(due);
    p.drain();
  }
  ASSERT_EQ(p.b.stats().timeouts, 1U);
  p.b.expectReset(0);
  p.b.expectRead({2}, 0, 1);
  p.b.input(lost);
  p.settle();
  p.a.expectReset(1);
  p.b.expectReset(1);
  p.b.input(lost);
  ASSERT_EQ(p.a.send({3}), xErrno_Ok);
  p.settle();
  p.b.expectRead({3}, 0, 2);
  auto events = p.a.events(xRtcSctpEventKind_StreamReleased);
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events[0].stream_generation, 2U);
}

TEST(RtcSctp, DrainBeforeSimultaneousResetAndShutdown) {
  Pair p;
  p.connect();
  uint32_t id = 0;
  ASSERT_EQ(p.a.send(payload(16000), 1), xErrno_Ok);
  ASSERT_EQ(xRtcSctpResetStream(p.a.handle, p.a.now, 1, &id), xErrno_Ok);
  ASSERT_EQ(xRtcSctpResetStream(p.b.handle, p.b.now, 1, &id), xErrno_Ok);
  p.drain();
  p.b.expectRead(payload(16000), 1);
  p.settle();
  p.a.expectReset(0, 1);
  p.b.expectReset(0, 1);
  ASSERT_EQ(p.b.send({4}, 1), xErrno_Ok);
  ASSERT_EQ(xRtcSctpClose(p.b.handle, p.b.now), xErrno_Ok);
  EXPECT_EQ(p.b.send({5}, 1), xErrno_InvalidState);
  int complete = 0;
  p.settle([&](bool, const Bytes &packet) { return packet[12] == 14 && ++complete == 1; });
  EXPECT_EQ(complete, 2);
  p.a.expectRead({4}, 1, 1);
  for (Endpoint *endpoint : {&p.a, &p.b}) {
    EXPECT_EQ(xRtcSctpClose(endpoint->handle, endpoint->now), xErrno_Ok);
    EXPECT_EQ(endpoint->stats().state, xRtcSctpState_Closed);
    EXPECT_EQ(endpoint->events(xRtcSctpEventKind_Closed).size(), 1U);
    EXPECT_EQ(endpoint->due(), UINT64_MAX);
    EXPECT_TRUE(endpoint->take().empty());
  }
}

TEST(RtcSctp, OrderedSequenceWrap) {
  Pair p;
  p.connect();
  for (uint32_t i = 0; i <= 65536; ++i) {
    Bytes data{static_cast<uint8_t>(i)};
    ASSERT_EQ(p.a.send(data), xErrno_Ok);
    auto packet = p.a.take();
    ASSERT_GE(packet.size(), 28U);
    ASSERT_EQ(get16(packet, 22), static_cast<uint16_t>(i));
    p.b.input(packet);
    p.b.expectRead(data);
    p.drain();
    p.a.events(xRtcSctpEventKind_StreamReleased);
  }
  p.settle();
  EXPECT_EQ(p.a.stats().data_released, 65537U);
}

} // namespace
