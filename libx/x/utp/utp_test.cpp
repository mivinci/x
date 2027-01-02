/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <xpp/test.h>

#include <x/utp/utp.h>

namespace {

constexpr size_t kPayload = 256;
constexpr size_t kHeader  = 20;
constexpr size_t kMaxSack = 2 + 32;

// The socket lends each datagram only until the write result. Keep a copy
// for reordering and retransmission checks, including the extension header.
struct Packet {
  uint8_t data[kHeader + kMaxSack + kPayload] = {};
  size_t  len                                 = 0;
  Packet()                                    = default;
  explicit Packet(const xUtpWrite &out) {
    EXPECT_LE(out.len, sizeof(data));
    if (out.len > sizeof(data)) return;
    std::memcpy(data, out.data, out.len);
    len = out.len;
  }
  bool empty() const {
    return len == 0;
  }
  bool operator==(const Packet &other) const {
    return len == other.len && !std::memcmp(data, other.data, len);
  }
};

struct Socket {
  xUtpSocket value = nullptr;
  ~Socket() {
    xUtpDestroy(value);
  }
  Packet packet(uint64_t now) {
    xUtpWrite out;
    if (xUtpPollWrite(value, now, &out)) return {};
    Packet bytes(out);
    EXPECT_EQ(xUtpHandleWriteResult(value, now, xErrno_Ok), xErrno_Ok);
    return bytes;
  }
  void input(const Packet &bytes, uint64_t now) {
    ASSERT_FALSE(bytes.empty());
    ASSERT_EQ(xUtpHandleDatagram(value, now, bytes.data, bytes.len), xErrno_Ok);
  }
  xUtpStats stats() const {
    xUtpStats result;
    EXPECT_EQ(xUtpGetStats(value, &result), xErrno_Ok);
    return result;
  }
};

class Utp : public xpp::test::Fixture {
protected:
  void set_up() override {
    xUtpConfig config;
    xUtpConfigInit(&config);
    config.connection_id    = 65535;
    config.initial_sequence = 65534;
    config.max_payload      = kPayload;
    config.receive_bytes    = 3 * kPayload;
    ASSERT_EQ(xUtpConnect(&config, 0, &client.value), xErrno_Ok);
    auto syn = client.packet(0);
    ASSERT_EQ(syn.len, kHeader);
    ASSERT_EQ(xUtpAccept(&config, 0, syn.data, syn.len, &server.value), xErrno_Ok);
    EXPECT_EQ(server.stats().receive_id, 0u);
    client.input(server.packet(1), 2);
    EXPECT_EQ(client.stats().state, xUtpState_Connected);
    for (size_t i = 0; i < sizeof(data); ++i)
      data[i] = static_cast<uint8_t>(i / 7);
    size_t sent = 0;
    ASSERT_EQ(xUtpSend(client.value, data, sizeof(data), &sent), xErrno_Ok);
    EXPECT_EQ(sent, sizeof(data));
  }
  Socket  client, server;
  uint8_t data[6 * kPayload];
};

TEST_F(Utp, ReorderingSelectiveAckLossAndWrap) {
  auto lost   = client.packet(3);
  auto second = client.packet(4);
  ASSERT_FALSE(second.empty());
  server.input(second, 5);
  server.input(second, 6);
  auto sack = server.packet(7);
  ASSERT_GE(sack.len, 26u);
  ASSERT_EQ(sack.data[1], 1u);
  EXPECT_EQ(sack.data[22], 1u);
  client.input(sack, 8);
  EXPECT_EQ(server.stats().readable, 0u);
  uint64_t deadline = 0;
  ASSERT_EQ(xUtpPollTimeout(client.value, &deadline), xErrno_Ok);
  ASSERT_EQ(xUtpHandleTimeout(client.value, deadline), xErrno_Ok);
  auto resend = client.packet(deadline);
  ASSERT_EQ(resend.len, lost.len);
  ASSERT_GE(resend.len, 16u);
  EXPECT_EQ(std::memcmp(resend.data + 16, lost.data + 16, resend.len - 16), 0);
  EXPECT_EQ(client.stats().retransmits, 1u);
  server.input(resend, deadline);
  client.input(server.packet(deadline), deadline);
  uint8_t buffer[sizeof(data)] = {};
  size_t  n                    = 0;
  ASSERT_EQ(xUtpRead(server.value, buffer, sizeof(buffer), &n), xErrno_Ok);
  ASSERT_EQ(n, 2 * kPayload);
  EXPECT_EQ(std::memcmp(buffer, data, n), 0);
}

TEST_F(Utp, LostWindowUpdateIsRecoveredWithoutApplicationTraffic) {
  uint64_t now = 3;
  for (unsigned i = 0; i < 3; ++i) {
    server.input(client.packet(now), now);
    client.input(server.packet(now), now);
    ++now;
  }
  ASSERT_EQ(client.stats().remote_window, 0u);
  ASSERT_TRUE(client.packet(now).empty());
  uint8_t buffer[sizeof(data)] = {};
  size_t  n                    = 0;
  ASSERT_EQ(xUtpRead(server.value, buffer, sizeof(buffer), &n), xErrno_Ok);
  ASSERT_EQ(n, 3 * kPayload);
  ASSERT_FALSE(server.packet(now).empty()); // Lose the sole window update.
  uint64_t deadline = 0;
  ASSERT_EQ(xUtpPollTimeout(client.value, &deadline), xErrno_Ok);
  ASSERT_EQ(xUtpHandleTimeout(client.value, deadline), xErrno_Ok);
  server.input(client.packet(deadline), deadline);
  auto update = server.packet(deadline);
  ASSERT_FALSE(update.empty());
  client.input(update, deadline);
  EXPECT_GT(client.stats().remote_window, 0u);
  for (unsigned i = 0; i < 8 && client.stats().queued; ++i) {
    server.input(client.packet(deadline), deadline);
    client.input(server.packet(deadline), deadline);
  }
  size_t tail = 0;
  ASSERT_EQ(xUtpRead(server.value, buffer + n, sizeof(buffer) - n, &tail), xErrno_Ok);
  EXPECT_EQ(n + tail, sizeof(data));
  EXPECT_EQ(std::memcmp(buffer, data, sizeof(data)), 0);
}

TEST_F(Utp, AtomicRetryWindowRecoveryAndOrderedFin) {
  xUtpWrite out;
  ASSERT_EQ(xUtpPollWrite(client.value, 3, &out), xErrno_Ok);
  Packet first(out);
  EXPECT_EQ(xUtpHandleWriteResult(client.value, 3, xErrno_Again), xErrno_Ok);
  EXPECT_EQ(client.stats().in_flight, 0u);
  EXPECT_EQ(client.packet(3), first);
  server.input(first, 4);
  uint64_t now = 5;
  for (unsigned i = 0; i < 10 && client.stats().remote_window; ++i) {
    client.input(server.packet(now), now);
    if (client.stats().remote_window) server.input(client.packet(now), now);
    ++now;
  }
  EXPECT_EQ(client.stats().remote_window, 0u);
  EXPECT_TRUE(client.packet(now).empty());
  uint8_t buffer[sizeof(data)] = {};
  size_t  offset               = 0;
  ASSERT_EQ(xUtpRead(server.value, buffer, sizeof(buffer), &offset), xErrno_Ok);
  EXPECT_EQ(offset, 3 * kPayload);
  ASSERT_EQ(xUtpClose(client.value), xErrno_Ok);
  for (unsigned i = 0; i < 40 && client.stats().state != xUtpState_Closed; ++i) {
    auto ack = server.packet(now);
    if (!ack.empty()) client.input(ack, now);
    auto part = client.packet(now);
    if (!part.empty()) server.input(part, now);
    ++now;
  }
  EXPECT_EQ(client.stats().state, xUtpState_Closed);
  EXPECT_TRUE(server.stats().eof);
  size_t n;
  ASSERT_EQ(xUtpRead(server.value, buffer + offset, sizeof(buffer) - offset, &n), xErrno_Ok);
  ASSERT_EQ(n + offset, sizeof(data));
  EXPECT_EQ(std::memcmp(buffer, data, sizeof(data)), 0);
  ASSERT_EQ(xUtpRead(server.value, buffer, 1, &n), xErrno_Ok);
  EXPECT_EQ(n, 0u);
}
} // namespace
