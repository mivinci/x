/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "datachannel_private.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

xRtcDcChannelOptions options(const char *label = "chat") {
  xRtcDcChannelOptions value = {};
  value.ordered              = true;
  std::strcpy(value.label, label);
  return value;
}

struct Wire {
  xRtcDcOutgoing       meta = {};
  std::vector<uint8_t> bytes;
};

struct Manager {
  xRtcDcManager dc = nullptr;

  explicit Manager(const xRtcDcConfig &config = {}) {
    EXPECT_EQ(xErrno_Ok, xRtcDcCreate(&config, &dc));
  }
  ~Manager() {
    xRtcDcDestroy(dc);
  }
  Manager(const Manager &)            = delete;
  Manager &operator=(const Manager &) = delete;

  uint64_t create(const xRtcDcChannelOptions &opts = options()) {
    uint64_t id = 0;
    EXPECT_EQ(xErrno_Ok, xRtcDcCreateChannel(dc, &opts, &id));
    EXPECT_NE(0u, id);
    return id;
  }

  void ready(xRtcDcRole role, uint32_t count = 0) {
    xRtcDcInput input = {};
    input.kind        = xRtcDcInputKind_Ready;
    input.role        = role;
    input.max_streams = count;
    ASSERT_EQ(xErrno_Ok, xRtcDcHandleInput(dc, 0, &input));
  }

  void writable() {
    xRtcDcInput input = {};
    input.kind        = xRtcDcInputKind_Writable;
    ASSERT_EQ(xErrno_Ok, xRtcDcHandleInput(dc, 0, &input));
  }

  void state(uint64_t id, xRtcDcState expected, int stream) {
    xRtcDcState state;
    uint16_t    number;
    bool        assigned;
    ASSERT_EQ(xErrno_Ok, xRtcDcChannelState(dc, id, &state, &number, &assigned));
    EXPECT_EQ(expected, state);
    EXPECT_EQ(stream >= 0, assigned);
    if (assigned) EXPECT_EQ(stream, number);
  }

  void buffered(uint64_t id, size_t bytes, size_t messages) {
    size_t actual_bytes, actual_messages;
    ASSERT_EQ(xErrno_Ok, xRtcDcGetBuffered(dc, id, &actual_bytes, &actual_messages));
    EXPECT_EQ(bytes, actual_bytes);
    EXPECT_EQ(messages, actual_messages);
  }

  xRtcDcSendResult send(uint64_t id, const std::string &payload, bool text = false) {
    xRtcDcAppSend app = {};
    app.channel_id    = id;
    app.text          = text;
    app.size          = payload.size();
    app.data = payload.empty() ? nullptr : reinterpret_cast<const uint8_t *>(payload.data());
    xRtcDcSendResult result = {};
    xErrno           err    = xRtcDcHandleWrite(dc, 0, &app, &result);
    EXPECT_EQ(err, result.error);
    return result;
  }

  Wire take(xErrno result = xErrno_Ok) {
    Wire   wire;
    xErrno err = xRtcDcPollOutgoing(dc, 0, &wire.meta);
    EXPECT_EQ(xErrno_Ok, err);
    if (err) return wire;
    wire.bytes.assign(wire.meta.data, wire.meta.data + wire.meta.size);
    wire.meta.data = nullptr;
    EXPECT_EQ(xErrno_Ok, xRtcDcHandleWriteResult(dc, 0, wire.meta.id, result));
    return wire;
  }

  void idle() {
    xRtcDcOutgoing out;
    EXPECT_EQ(xErrno_Again, xRtcDcPollOutgoing(dc, 0, &out));
  }

  xErrno receive(const Wire &wire) {
    xRtcDcInput input       = {};
    input.kind              = xRtcDcInputKind_Data;
    input.stream            = wire.meta.stream;
    input.stream_generation = wire.meta.stream_generation;
    input.ppid              = wire.meta.ppid;
    input.data              = wire.bytes.data();
    input.size              = wire.bytes.size();
    return xRtcDcHandleInput(dc, 0, &input);
  }

  xErrno release(const Wire &wire, uint64_t bytes, uint64_t target = 0) {
    xRtcDcInput input       = {};
    input.kind              = xRtcDcInputKind_Released;
    input.stream            = wire.meta.stream;
    input.stream_generation = wire.meta.stream_generation;
    input.channel_id        = target;
    input.bytes             = bytes;
    return xRtcDcHandleInput(dc, 0, &input);
  }

  xRtcDcEvent event(xRtcDcEventKind kind, uint64_t id = 0) {
    xRtcDcEvent ev = {};
    EXPECT_EQ(xErrno_Ok, xRtcDcPollEvent(dc, &ev));
    EXPECT_EQ(kind, ev.kind);
    if (id) EXPECT_EQ(id, ev.channel_id);
    return ev;
  }

  void quiet() {
    xRtcDcEvent ev;
    EXPECT_EQ(xErrno_Again, xRtcDcPollEvent(dc, &ev));
  }

  void reset(uint16_t stream, uint32_t generation, uint64_t id = 0) {
    xRtcDcInput input       = {};
    input.kind              = xRtcDcInputKind_StreamReset;
    input.stream            = stream;
    input.stream_generation = generation;
    input.channel_id        = id;
    ASSERT_EQ(xErrno_Ok, xRtcDcHandleInput(dc, 0, &input));
  }

  void closed(uint64_t id, uint32_t generation) {
    auto close = event(xRtcDcEventKind_ChannelClose, id);
    EXPECT_EQ(xRtcDcState_Closed, close.state);
    EXPECT_EQ(generation, close.stream_generation);
    auto reset = event(xRtcDcEventKind_ResetComplete, id);
    EXPECT_EQ(generation, reset.stream_generation);
    quiet();
  }

  uint64_t open(Manager &peer, uint64_t id, uint16_t stream = 0, uint32_t generation = 0) {
    auto offer = take();
    EXPECT_EQ(id, offer.meta.channel_id);
    EXPECT_EQ(stream, offer.meta.stream);
    EXPECT_EQ(generation, offer.meta.stream_generation);
    EXPECT_EQ(XRTC_DC_PPID_DCEP, offer.meta.ppid);
    EXPECT_TRUE(offer.meta.ordered);
    EXPECT_EQ(xRtcDcReliability_Reliable, offer.meta.reliability);
    EXPECT_EQ(xErrno_Ok, peer.receive(offer));
    auto ack = peer.take();
    EXPECT_EQ(stream, ack.meta.stream);
    EXPECT_EQ(generation, ack.meta.stream_generation);
    EXPECT_EQ(std::vector<uint8_t>({2}), ack.bytes);
    EXPECT_EQ(XRTC_DC_PPID_DCEP, ack.meta.ppid);
    EXPECT_TRUE(ack.meta.ordered);
    EXPECT_EQ(xRtcDcReliability_Reliable, ack.meta.reliability);
    uint64_t incoming = peer.event(xRtcDcEventKind_IncomingChannel).channel_id;
    peer.event(xRtcDcEventKind_ChannelOpen, incoming);
    EXPECT_EQ(xErrno_Ok, receive(ack));
    event(xRtcDcEventKind_ChannelOpen, id);
    return incoming;
  }
};

TEST(RtcDcep, OpenWireEncodingAndUtf8) {
  auto opts = options("\xE9\x9B\xAA");
  std::strcpy(opts.protocol, "v1");
  opts.ordered                  = false;
  opts.reliability.mode         = xRtcDcReliability_MaxLifetimeMs;
  opts.reliability.value        = 0x01020304;
  std::vector<uint8_t> expected = {3, 0x82, 1, 0,    1,    2,    3,   4,  0,
                                   3, 0,    2, 0xe9, 0x9b, 0xaa, 'v', '1'};
  std::vector<uint8_t> wire(expected.size());
  size_t               size = 0;
  EXPECT_EQ(xErrno_Again, rtcDcepEncodeOpen(&opts, wire.data(), wire.size() - 1, &size));
  EXPECT_EQ(expected.size(), size);
  ASSERT_EQ(xErrno_Ok, rtcDcepEncodeOpen(&opts, wire.data(), wire.size(), &size));
  EXPECT_EQ(expected, wire);
  xRtcDcChannelOptions parsed;
  ASSERT_EQ(xErrno_Ok, rtcDcepDecodeOpen(wire.data(), size, &parsed));
  EXPECT_STREQ(opts.label, parsed.label);
  EXPECT_STREQ(opts.protocol, parsed.protocol);
  EXPECT_FALSE(parsed.ordered);
  EXPECT_EQ(opts.reliability.mode, parsed.reliability.mode);
  EXPECT_EQ(opts.reliability.value, parsed.reliability.value);
  for (size_t i = 0; i < size; ++i)
    EXPECT_EQ(xErrno_InvalidArg, rtcDcepDecodeOpen(wire.data(), i, &parsed));
  wire[1] = 3;
  EXPECT_EQ(xErrno_InvalidArg, rtcDcepDecodeOpen(wire.data(), size, &parsed));
  wire     = expected;
  wire[12] = 0;
  EXPECT_EQ(xErrno_InvalidArg, rtcDcepDecodeOpen(wire.data(), size, &parsed));
  wire[12] = 0xc0;
  EXPECT_EQ(xErrno_InvalidArg, rtcDcepDecodeOpen(wire.data(), size, &parsed));
  std::memset(opts.label, 'Z', sizeof(opts.label));
  EXPECT_EQ(xErrno_InvalidArg, rtcDcepEncodeOpen(&opts, wire.data(), wire.size(), &size));
}

TEST(RtcDc, CrossedOpenBeforeAndAfterReadyUsesOppositeParities) {
  Manager  client, server;
  auto     opts = options("same");
  uint64_t c0   = client.create(opts);
  uint64_t s1   = server.create(opts);
  opts.label[0] = 'X';
  client.state(c0, xRtcDcState_Connecting, -1);
  client.idle();
  EXPECT_EQ(xRtcDcSendStatus_Again, client.send(c0, "early").status);
  client.ready(xRtcDcRole_Client, 4);
  server.ready(xRtcDcRole_Server, 4);
  auto even = client.take();
  auto odd  = server.take();
  EXPECT_EQ(0, even.meta.stream);
  EXPECT_EQ(1, odd.meta.stream);
  ASSERT_EQ(xErrno_Ok, client.receive(odd));
  ASSERT_EQ(xErrno_Ok, server.receive(even));
  client.quiet();
  server.quiet();
  auto ack1 = client.take();
  auto ack0 = server.take();
  EXPECT_EQ(1, ack1.meta.stream);
  EXPECT_EQ(0, ack0.meta.stream);
  ASSERT_EQ(xErrno_Ok, client.receive(ack0));
  ASSERT_EQ(xErrno_Ok, server.receive(ack1));
  auto c1 = client.event(xRtcDcEventKind_IncomingChannel).channel_id;
  auto s0 = server.event(xRtcDcEventKind_IncomingChannel).channel_id;
  EXPECT_NE(c0, c1);
  EXPECT_NE(s1, s0);
  client.event(xRtcDcEventKind_ChannelOpen, c1);
  client.event(xRtcDcEventKind_ChannelOpen, c0);
  server.event(xRtcDcEventKind_ChannelOpen, s0);
  server.event(xRtcDcEventKind_ChannelOpen, s1);
  xRtcDcChannelOptions saved;
  ASSERT_EQ(xErrno_Ok, xRtcDcChannelOptionsOf(server.dc, s0, &saved));
  EXPECT_STREQ("same", saved.label);
  uint64_t c2 = client.create();
  client.open(server, c2, 2);
  uint64_t s3 = server.create();
  server.open(client, s3, 3);
  uint64_t extra;
  EXPECT_EQ(xErrno_Again, xRtcDcCreateChannel(server.dc, &opts, &extra));
  EXPECT_EQ(xErrno_Again, xRtcDcCreateChannel(client.dc, &opts, &extra));
  client.quiet();
  server.quiet();
}

TEST(RtcDc, ReadyConstrainsPendingChannelsAndRejectsBadStreams) {
  Manager  client, server;
  uint64_t first = client.create();
  uint64_t extra = client.create();
  client.ready(xRtcDcRole_Client, 2);
  client.state(first, xRtcDcState_Connecting, 0);
  auto failed = client.event(xRtcDcEventKind_Failed, extra);
  EXPECT_EQ(xErrno_Busy, failed.error);
  EXPECT_EQ(xRtcDcState_Failed, client.event(xRtcDcEventKind_ChannelClose, extra).state);
  server.ready(xRtcDcRole_Server, 2);
  auto wire        = client.take();
  wire.meta.stream = 2;
  EXPECT_EQ(xErrno_InvalidArg, server.receive(wire));
  wire.meta.stream = 1;
  EXPECT_EQ(xErrno_Ok, server.receive(wire));
  server.idle();
  server.quiet();
  wire.meta.stream = 0;
  wire.bytes.resize(1);
  EXPECT_EQ(xErrno_InvalidArg, server.receive(wire));
  server.idle();
}

TEST(RtcDc, AckSubmissionGatesEventsAndPreservesEarlyMessages) {
  Manager client, server;
  client.ready(xRtcDcRole_Client);
  server.ready(xRtcDcRole_Server);
  auto id   = client.create();
  auto open = client.take();
  ASSERT_EQ(xErrno_Ok, server.receive(open));
  ASSERT_EQ(xErrno_Ok, server.receive(open));
  auto blocked = server.take(xErrno_Again);
  server.idle();
  server.quiet();
  Wire data;
  data.meta.ppid = XRTC_DC_PPID_STRING;
  data.bytes     = {'o', 'n', 'e'};
  ASSERT_EQ(xErrno_Ok, server.receive(data));
  ASSERT_EQ(xErrno_Ok, client.receive(data));
  data.bytes[0] = 'X';
  server.quiet();
  client.quiet();
  for (auto *side : {&client, &server}) {
    auto held = xRtcDcGetBacklog(side->dc);
    EXPECT_EQ(1u, held.messages);
    EXPECT_EQ(3u, held.bytes);
  }
  server.writable();
  auto ack = server.take();
  EXPECT_NE(blocked.meta.id, ack.meta.id);
  EXPECT_EQ(blocked.bytes, ack.bytes);
  ASSERT_EQ(xErrno_Ok, client.receive(ack));
  auto remote = server.event(xRtcDcEventKind_IncomingChannel).channel_id;
  server.event(xRtcDcEventKind_ChannelOpen, remote);
  client.event(xRtcDcEventKind_ChannelOpen, id);
  for (auto *side : {&client, &server}) {
    EXPECT_EQ(3u, xRtcDcGetBacklog(side->dc).bytes);
    auto message = side->event(xRtcDcEventKind_Message);
    ASSERT_EQ(3u, message.size);
    EXPECT_EQ(0, std::memcmp(message.data, "one", 3));
    xRtcDcMessageRelease(side->dc, message.data);
    EXPECT_EQ(0u, xRtcDcGetBacklog(side->dc).messages);
    EXPECT_EQ(0u, xRtcDcGetBacklog(side->dc).bytes);
  }
  EXPECT_EQ(xErrno_Ok, server.receive(open));
  EXPECT_EQ(xErrno_Ok, client.receive(ack));
  server.idle();
  server.quiet();
  client.quiet();
}

TEST(RtcDc, ResetReturnsPreAckCreditAndRetractsPendingUpdates) {
  Manager client, server;
  client.ready(xRtcDcRole_Client);
  server.ready(xRtcDcRole_Server);
  auto old  = client.create();
  auto open = client.take();
  ASSERT_EQ(xErrno_Ok, server.receive(open));
  auto ack        = server.take(xErrno_Again);
  Wire empty      = open;
  empty.meta.ppid = XRTC_DC_PPID_STRING_EMPTY;
  empty.bytes     = {0};
  ASSERT_EQ(xErrno_Ok, server.receive(empty));
  EXPECT_EQ(1u, xRtcDcGetBacklog(server.dc).bytes);
  client.reset(0, 0);
  server.reset(0, 0);
  client.closed(old, 0);
  server.closed(ack.meta.channel_id, 0);
  EXPECT_EQ(0u, xRtcDcGetBacklog(server.dc).messages);
  EXPECT_EQ(0u, xRtcDcGetBacklog(server.dc).bytes);
  xRtcDcUpdate update = {};
  EXPECT_EQ(xErrno_Again, xRtcDcPollUpdate(client.dc, &update));
  EXPECT_EQ(xErrno_Again, xRtcDcPollUpdate(server.dc, &update));

  auto fresh  = client.create();
  auto remote = client.open(server, fresh, 0, 1);
  ASSERT_NE(old, fresh);
  ASSERT_EQ(xErrno_Ok, client.send(fresh, "abc").error);
  auto payload = client.take();
  ASSERT_EQ(xErrno_Ok, server.receive(payload));
  auto read = server.event(xRtcDcEventKind_Message, remote);
  xRtcDcMessageRelease(nullptr, read.data);
  ASSERT_EQ(xErrno_Ok, client.release(payload, 1));
  ASSERT_EQ(xErrno_Ok, xRtcDcPollUpdate(client.dc, &update));
  EXPECT_EQ(fresh, update.channel_id);
  EXPECT_EQ(xRtcDcState_Open, update.state);
  EXPECT_EQ(2u, update.buffered_bytes);
  EXPECT_FALSE(update.readable);
  EXPECT_EQ(xErrno_Again, xRtcDcPollUpdate(client.dc, &update));
  ASSERT_EQ(xErrno_Ok, xRtcDcPollUpdate(server.dc, &update));
  EXPECT_EQ(remote, update.channel_id);
  EXPECT_EQ(0u, update.buffered_bytes);
  EXPECT_TRUE(update.readable);
  EXPECT_EQ(xErrno_Again, xRtcDcPollUpdate(server.dc, &update));
}

TEST(RtcDc, ReliabilityAndEmptyPpidsInBothDirections) {
  Manager client, server;
  client.ready(xRtcDcRole_Client);
  server.ready(xRtcDcRole_Server);
  for (int policy = 0; policy < 3; ++policy) {
    auto opts              = options();
    opts.reliability.mode  = policy;
    opts.reliability.value = policy == xRtcDcReliability_MaxLifetimeMs ? 50 : 0;
    opts.ordered           = policy == xRtcDcReliability_Reliable;
    auto local             = client.create(opts);
    auto remote            = client.open(server, local, static_cast<uint16_t>(policy * 2));
    for (bool text : {false, true}) {
      Manager &sender   = text ? client : server;
      Manager &receiver = text ? server : client;
      uint64_t from     = text ? local : remote;
      uint64_t to       = text ? remote : local;
      for (bool empty : {true, false}) {
        std::string    content = empty ? "" : std::string("a\0b", 3);
        const uint32_t ppid    = text ? (empty ? 56 : 51) : (empty ? 57 : 53);
        auto           result  = sender.send(from, content, text);
        ASSERT_EQ(xRtcDcSendStatus_Ok, result.status);
        EXPECT_EQ(ppid, result.ppid);
        sender.buffered(from, content.size(), 1);
        auto wire = sender.take();
        EXPECT_EQ(ppid, wire.meta.ppid);
        EXPECT_EQ(opts.ordered, wire.meta.ordered);
        EXPECT_EQ(policy, wire.meta.reliability);
        EXPECT_EQ(0u, wire.meta.max_retransmits);
        EXPECT_EQ(opts.reliability.value, wire.meta.max_lifetime);
        if (empty) EXPECT_EQ(std::vector<uint8_t>({0}), wire.bytes);
        sender.buffered(from, content.size(), 0);
        ASSERT_EQ(xErrno_Ok, receiver.receive(wire));
        auto message = receiver.event(xRtcDcEventKind_Message, to);
        EXPECT_EQ(text, message.text);
        EXPECT_EQ(ppid, message.ppid);
        ASSERT_EQ(content.size(), message.size);
        if (empty) {
          EXPECT_EQ(nullptr, message.data);
          wire.bytes.push_back(0);
          EXPECT_EQ(xErrno_InvalidArg, receiver.receive(wire));
        } else {
          EXPECT_EQ(0, std::memcmp(message.data, content.data(), content.size()));
          EXPECT_EQ(xErrno_Ok, sender.release(wire, message.size));
        }
        xRtcDcMessageRelease(nullptr, message.data);
        sender.buffered(from, 0, 0);
      }
    }
  }
}

TEST(RtcDc, CanWritePredictsAdmissionWithoutConsumingCapacity) {
  xRtcDcConfig cfg       = {};
  cfg.max_message_size   = 3;
  cfg.max_buffered_bytes = 4;
  cfg.max_send_queue     = 1;
  Manager client(cfg), server;
  auto    local = client.create();
  EXPECT_EQ(xErrno_NotFound, xRtcDcCanWrite(client.dc, local + 1, 1));
  EXPECT_EQ(xErrno_Again, xRtcDcCanWrite(client.dc, local, 1));
  client.ready(xRtcDcRole_Client);
  server.ready(xRtcDcRole_Server);
  client.open(server, local);
  EXPECT_EQ(xErrno_InvalidArg, xRtcDcCanWrite(client.dc, local, 4));
  EXPECT_EQ(xErrno_Ok, xRtcDcCanWrite(client.dc, local, 3));
  EXPECT_EQ(xErrno_Ok, xRtcDcCanWrite(client.dc, local, 3));
  client.buffered(local, 0, 0);
  client.idle();
  ASSERT_EQ(xErrno_Ok, client.send(local, "abc").error);
  EXPECT_EQ(xErrno_Again, xRtcDcCanWrite(client.dc, local, 0));
  EXPECT_EQ(xErrno_Again, client.send(local, "").error);
  auto sent = client.take();
  EXPECT_EQ(xErrno_Again, xRtcDcCanWrite(client.dc, local, 2));
  EXPECT_EQ(xErrno_Again, client.send(local, "xy").error);
  EXPECT_EQ(xErrno_Ok, xRtcDcCanWrite(client.dc, local, 1));
  EXPECT_EQ(xErrno_Ok, client.release(sent, 1));
  EXPECT_EQ(xErrno_Ok, xRtcDcCanWrite(client.dc, local, 2));
  EXPECT_EQ(xErrno_Ok, client.send(local, "xy").error);
  EXPECT_EQ(xErrno_Ok, xRtcDcCloseChannel(client.dc, local));
  EXPECT_EQ(xErrno_InvalidState, xRtcDcCanWrite(client.dc, local, 0));
  EXPECT_EQ(xErrno_Ok, xRtcDcClose(client.dc, xErrno_Ok));
  EXPECT_EQ(xErrno_InvalidState, xRtcDcCanWrite(client.dc, local, 1));
}

TEST(RtcDc, QueueLimitsRetryAndExactReleaseAcrossChannels) {
  xRtcDcConfig config       = {};
  config.max_buffered_bytes = 6;
  config.max_send_queue     = 1;
  config.max_message_size   = 8;
  Manager client(config), server;
  client.ready(xRtcDcRole_Client);
  server.ready(xRtcDcRole_Server);
  auto first = client.create();
  client.open(server, first);
  auto second = client.create();
  client.open(server, second, 2);
  EXPECT_EQ(xRtcDcSendStatus_TooLarge, client.send(first, "1234567").status);
  EXPECT_EQ(xRtcDcSendStatus_Ok, client.send(second, "abcd").status);
  EXPECT_EQ(xRtcDcSendStatus_Again, client.send(second, "z").status);
  EXPECT_EQ(xRtcDcSendStatus_Again, client.send(first, "123").status);
  EXPECT_EQ(xRtcDcSendStatus_Ok, client.send(first, "12").status);

  auto retry = client.take(xErrno_Again);
  EXPECT_EQ(second, retry.meta.channel_id);
  client.buffered(second, 4, 1);
  client.idle();
  client.writable();
  xRtcDcOutgoing out = {};
  ASSERT_EQ(xErrno_Ok, xRtcDcPollOutgoing(client.dc, 0, &out));
  ASSERT_EQ(retry.bytes.size(), out.size);
  EXPECT_EQ(0, std::memcmp(retry.bytes.data(), out.data, out.size));
  EXPECT_NE(out.id, retry.meta.id);
  EXPECT_EQ(xErrno_NotFound, xRtcDcHandleWriteResult(client.dc, 0, retry.meta.id, xErrno_Ok));
  client.idle();
  ASSERT_EQ(xErrno_Ok, xRtcDcHandleWriteResult(client.dc, 0, out.id, xErrno_Ok));
  EXPECT_EQ(xErrno_NotFound, xRtcDcHandleWriteResult(client.dc, 0, out.id, xErrno_Ok));
  client.buffered(second, 4, 0);
  EXPECT_EQ(xRtcDcSendStatus_Again, client.send(second, "x").status);
  EXPECT_EQ(xErrno_Ok, client.release(retry, 4, first));
  EXPECT_EQ(xErrno_InvalidArg, client.release(retry, 5));
  client.buffered(second, 4, 0);
  EXPECT_EQ(xErrno_Ok, client.release(retry, 2));
  client.buffered(second, 2, 0);
  EXPECT_EQ(xRtcDcSendStatus_Ok, client.send(second, "xy").status);
  EXPECT_EQ(first, client.take(xErrno_SysError).meta.channel_id);
  EXPECT_EQ(xErrno_SysError, client.event(xRtcDcEventKind_Failed, first).error);
  EXPECT_EQ(xErrno_SysError, client.event(xRtcDcEventKind_ChannelClose, first).error);
  client.buffered(first, 0, 0);
  auto next = client.take();
  client.buffered(second, 4, 0);
  EXPECT_EQ(xErrno_Ok, client.release(next, 4));
  client.buffered(second, 0, 0);
  client.idle();
}

TEST(RtcDc, LifetimeStartsAtAdmissionAndIncludesBlockedSubmission) {
  Manager local, remote;
  local.ready(xRtcDcRole_Client);
  remote.ready(xRtcDcRole_Server);
  auto opts        = options();
  opts.reliability = {xRtcDcReliability_MaxLifetimeMs, 50};
  auto id          = local.create(opts);
  local.open(remote, id);
  ASSERT_EQ(xErrno_Ok, local.send(id, "timed").error);
  xRtcDcOutgoing out;
  ASSERT_EQ(xErrno_Ok, xRtcDcPollOutgoing(local.dc, 20000000, &out));
  EXPECT_EQ(30u, out.max_lifetime);
  ASSERT_EQ(xErrno_Ok, xRtcDcHandleWriteResult(local.dc, 20000000, out.id, xErrno_Again));
  xRtcDcInput writable = {};
  writable.kind        = xRtcDcInputKind_Writable;
  ASSERT_EQ(xErrno_Ok, xRtcDcHandleInput(local.dc, 60000000, &writable));
  ASSERT_EQ(xErrno_Ok, xRtcDcPollOutgoing(local.dc, 60000000, &out));
  EXPECT_EQ(0u, out.max_lifetime);
  ASSERT_EQ(xErrno_Ok, xRtcDcHandleWriteResult(local.dc, 60000000, out.id, xErrno_Ok));
}

TEST(RtcDc, ReceiveLimitRecoversOnPollAndOwnershipOutlivesManager) {
  xRtcDcEvent first = {}, second = {};
  {
    xRtcDcConfig cfg      = {};
    cfg.max_receive_queue = 1;
    Manager client, server(cfg);
    client.ready(xRtcDcRole_Client);
    server.ready(xRtcDcRole_Server);
    auto local  = client.create();
    auto remote = client.open(server, local);
    ASSERT_EQ(xRtcDcSendStatus_Ok, client.send(local, "first").status);
    ASSERT_EQ(xRtcDcSendStatus_Ok, client.send(local, "tail").status);
    auto wire = client.take();
    ASSERT_EQ(xErrno_Ok, server.receive(wire));
    wire = client.take();
    EXPECT_EQ(xErrno_Again, server.receive(wire));
    first = server.event(xRtcDcEventKind_Message, remote);
    EXPECT_EQ(xErrno_Ok, server.receive(wire));
    EXPECT_EQ(xErrno_Ok, xRtcDcClose(server.dc, xErrno_Ok));
    EXPECT_EQ(xErrno_Ok, xRtcDcClose(server.dc, xErrno_Ok));
    second = server.event(xRtcDcEventKind_Message, remote);
    server.event(xRtcDcEventKind_ChannelClose, remote);
    server.quiet();
    server.idle();
  }
  ASSERT_EQ(5u, first.size);
  ASSERT_EQ(4u, second.size);
  EXPECT_EQ(0, std::memcmp(first.data, "first", 5));
  EXPECT_EQ(0, std::memcmp(second.data, "tail", 4));
  xRtcDcMessageRelease(nullptr, second.data);
  xRtcDcMessageRelease(nullptr, first.data);
}

TEST(RtcDc, CloseDrainsTailAndWaitsForBidirectionalReset) {
  Manager client, server;
  client.ready(xRtcDcRole_Client, 2);
  server.ready(xRtcDcRole_Server, 2);
  auto local  = client.create();
  auto remote = client.open(server, local);
  ASSERT_EQ(xRtcDcSendStatus_Ok, client.send(local, "last").status);
  EXPECT_EQ(xErrno_Ok, xRtcDcCloseChannel(client.dc, local));
  EXPECT_EQ(xErrno_Ok, xRtcDcCloseChannel(client.dc, local));
  EXPECT_EQ(xRtcDcSendStatus_Closed, client.send(local, "late").status);
  xRtcDcResetRequest request;
  EXPECT_EQ(xErrno_Again, xRtcDcPollReset(client.dc, &request));
  auto tail = client.take();
  ASSERT_EQ(xErrno_Ok, server.receive(tail));
  ASSERT_EQ(xErrno_Ok, xRtcDcPollReset(client.dc, &request));
  EXPECT_TRUE(request.bidirectional);
  EXPECT_EQ(0, request.stream);
  EXPECT_EQ(0u, request.stream_generation);
  auto old_id = request.id;
  EXPECT_EQ(xErrno_Ok, xRtcDcHandleResetResult(client.dc, old_id, xErrno_Again));
  EXPECT_EQ(xErrno_Again, xRtcDcPollReset(client.dc, &request));
  client.writable();
  ASSERT_EQ(xErrno_Ok, xRtcDcPollReset(client.dc, &request));
  EXPECT_NE(old_id, request.id);
  EXPECT_EQ(xErrno_NotFound, xRtcDcHandleResetResult(client.dc, old_id, xErrno_Ok));
  EXPECT_EQ(xErrno_Ok, xRtcDcHandleResetResult(client.dc, request.id, xErrno_Ok));
  client.state(local, xRtcDcState_Closing, 0);
  client.quiet();
  uint64_t unused;
  auto     opts = options();
  EXPECT_EQ(xErrno_Again, xRtcDcCreateChannel(client.dc, &opts, &unused));
  client.reset(0, 0, local + 1);
  client.quiet();
  server.reset(0, 0);
  client.reset(0, 0, local);
  auto delivered = server.event(xRtcDcEventKind_Message, remote);
  EXPECT_EQ(4u, delivered.size);
  xRtcDcMessageRelease(nullptr, delivered.data);
  client.closed(local, 0);
  server.closed(remote, 0);
  EXPECT_EQ(xErrno_Again, xRtcDcPollReset(server.dc, &request));

  auto reopened = client.create();
  auto peer     = client.open(server, reopened, 0, 1);
  EXPECT_NE(local, reopened);
  EXPECT_NE(remote, peer);
  ASSERT_EQ(xRtcDcSendStatus_Ok, client.send(reopened, "new").status);
  auto sent = client.take();
  client.buffered(reopened, 3, 0);
  client.buffered(local, 4, 0);
  EXPECT_EQ(xErrno_Ok, client.release(tail, 4));
  client.buffered(local, 0, 0);
  client.buffered(reopened, 3, 0);
  EXPECT_EQ(xErrno_Ok, client.release(sent, 3));
  EXPECT_EQ(xErrno_Ok, server.receive(tail));
  client.reset(0, 0);
  server.reset(0, 0);
  EXPECT_EQ(xErrno_NotFound, xRtcDcHandleResetResult(client.dc, request.id, xErrno_Ok));
  client.state(reopened, xRtcDcState_Open, 0);
  server.state(peer, xRtcDcState_Open, 0);
  client.quiet();
  server.quiet();
}

TEST(RtcDc, RepeatedReuseAtCapacityIgnoresStaleOpenAckAndReset) {
  xRtcDcConfig config = {};
  config.max_channels = 1;
  config.max_streams  = 1;
  Manager client(config), server(config);
  client.ready(xRtcDcRole_Client);
  server.ready(xRtcDcRole_Server);
  Wire     old_open, old_ack;
  uint64_t previous = 0;
  for (uint32_t generation = 0; generation < 100; ++generation) {
    auto local = client.create();
    ASSERT_GT(local, previous);
    previous      = local;
    auto     opts = options();
    uint64_t extra;
    EXPECT_EQ(xErrno_Again, xRtcDcCreateChannel(client.dc, &opts, &extra));
    auto open = client.take();
    EXPECT_EQ(generation, open.meta.stream_generation);
    if (generation) {
      EXPECT_EQ(xErrno_Ok, server.receive(old_open));
      EXPECT_EQ(xErrno_Ok, client.receive(old_ack));
      client.reset(0, generation - 1);
      server.reset(0, generation - 1);
      server.idle();
      client.quiet();
      server.quiet();
    }
    ASSERT_EQ(xErrno_Ok, server.receive(open));
    auto ack = server.take();
    EXPECT_EQ(generation, ack.meta.stream_generation);
    ASSERT_EQ(xErrno_Ok, client.receive(ack));
    client.event(xRtcDcEventKind_ChannelOpen, local);
    uint64_t remote = server.event(xRtcDcEventKind_IncomingChannel).channel_id;
    server.event(xRtcDcEventKind_ChannelOpen, remote);
    EXPECT_EQ(xErrno_Ok, xRtcDcCloseChannel(server.dc, remote));
    xRtcDcResetRequest req;
    ASSERT_EQ(xErrno_Ok, xRtcDcPollReset(server.dc, &req));
    EXPECT_EQ(generation, req.stream_generation);
    EXPECT_EQ(xErrno_Ok, xRtcDcHandleResetResult(server.dc, req.id, xErrno_Ok));
    server.reset(0, generation);
    client.reset(0, generation);
    server.closed(remote, generation);
    client.closed(local, generation);
    old_open = open;
    old_ack  = ack;
  }
}

TEST(RtcDc, CancelUnsubmittedOpensAndRejectStaleResults) {
  Manager client;
  auto    id = client.create();
  EXPECT_EQ(xErrno_Ok, xRtcDcCloseChannel(client.dc, id));
  client.event(xRtcDcEventKind_ChannelClose, id);
  client.ready(xRtcDcRole_Client, 1);
  client.idle();
  auto next    = client.create();
  auto stopped = client.take(xErrno_Again);
  EXPECT_EQ(xErrno_Ok, xRtcDcCloseChannel(client.dc, next));
  client.event(xRtcDcEventKind_ChannelClose, next);
  client.writable();
  client.idle();
  auto current = client.create();
  auto open    = client.take();
  EXPECT_EQ(0u, open.meta.stream_generation);
  EXPECT_EQ(xErrno_NotFound, xRtcDcHandleWriteResult(client.dc, 0, stopped.meta.id, xErrno_Ok));
  EXPECT_EQ(xErrno_Ok, xRtcDcCloseChannel(client.dc, current));
  xRtcDcResetRequest req;
  ASSERT_EQ(xErrno_Ok, xRtcDcPollReset(client.dc, &req));
  client.reset(0, 0);
  client.closed(current, 0);
  EXPECT_EQ(xErrno_NotFound, xRtcDcHandleResetResult(client.dc, req.id, xErrno_Ok));
  client.quiet();
}

TEST(RtcDc, RetryPreservesHeadAcrossInterleavedChannelCreation) {
  Manager local, peer;
  local.ready(xRtcDcRole_Client);
  peer.ready(xRtcDcRole_Server);
  auto id = local.create();
  local.open(peer, id);
  ASSERT_EQ(xErrno_Ok, local.send(id, "held").error);
  auto original = local.take(xErrno_Again);
  auto other    = local.create();
  local.idle();
  local.writable();
  auto retried = local.take();
  EXPECT_EQ(original.bytes, retried.bytes);
  EXPECT_EQ(id, retried.meta.channel_id);
  EXPECT_EQ(other, local.take().meta.channel_id);
}

TEST(RtcDc, CancelledOpenDoesNotHideReleasesForSameEpoch) {
  Manager local, peer;
  local.ready(xRtcDcRole_Client, 1);
  peer.ready(xRtcDcRole_Server, 1);
  auto cancelled = local.create();
  ASSERT_EQ(xErrno_Ok, xRtcDcCloseChannel(local.dc, cancelled));
  auto next = local.create();
  local.event(xRtcDcEventKind_ChannelClose, cancelled);
  local.open(peer, next);
  ASSERT_EQ(xErrno_Ok, local.send(next, "new").error);
  auto data = local.take();
  ASSERT_EQ(xErrno_Ok, local.release(data, 3));
  local.buffered(next, 0, 0);
}

TEST(RtcDc, RemoteResetCancelsBlockedOutputAndRetainsIncomingTail) {
  xRtcDcConfig config       = {};
  config.max_buffered_bytes = 4;
  Manager client(config), server;
  client.ready(xRtcDcRole_Client, 2);
  server.ready(xRtcDcRole_Server, 2);
  auto local  = client.create();
  auto remote = client.open(server, local);
  ASSERT_EQ(xErrno_Ok, client.send(local, "held").error);
  client.take(xErrno_Again);
  ASSERT_EQ(xErrno_Ok, server.send(remote, "tail").error);
  ASSERT_EQ(xErrno_Ok, xRtcDcCloseChannel(client.dc, local));
  ASSERT_EQ(xErrno_Ok, client.receive(server.take()));
  client.reset(0, 0);
  auto tail = client.event(xRtcDcEventKind_Message, local);
  ASSERT_EQ(4u, tail.size);
  EXPECT_EQ(0, std::memcmp(tail.data, "tail", 4));
  xRtcDcMessageRelease(nullptr, tail.data);
  client.closed(local, 0);
  client.buffered(local, 0, 0);
  client.writable();
  client.idle();
  xRtcDcResetRequest request;
  EXPECT_EQ(xErrno_Again, xRtcDcPollReset(client.dc, &request));
}

TEST(RtcDc, RemoteOpenAtCapacityCanRetryWithoutDuplicateNotification) {
  xRtcDcConfig config = {};
  config.max_channels = 1;
  Manager client, server(config);
  client.ready(xRtcDcRole_Client);
  server.ready(xRtcDcRole_Server);
  auto occupied          = server.create();
  auto opts              = options();
  opts.ordered           = false;
  opts.reliability.mode  = xRtcDcReliability_MaxRetransmits;
  opts.reliability.value = 5;
  auto local             = client.create(opts);
  auto open              = client.take();
  ASSERT_EQ(xErrno_Again, server.receive(open));
  server.quiet();
  ASSERT_EQ(xErrno_Ok, xRtcDcCloseChannel(server.dc, occupied));
  server.event(xRtcDcEventKind_ChannelClose, occupied);
  ASSERT_EQ(xErrno_Ok, server.receive(open));
  ASSERT_EQ(xErrno_Ok, client.receive(server.take()));
  client.event(xRtcDcEventKind_ChannelOpen, local);
  auto id = server.event(xRtcDcEventKind_IncomingChannel).channel_id;
  server.event(xRtcDcEventKind_ChannelOpen, id);
  ASSERT_EQ(xErrno_Ok, server.send(id, "reply").error);
  auto reply = server.take();
  EXPECT_FALSE(reply.meta.ordered);
  EXPECT_EQ(xRtcDcReliability_MaxRetransmits, reply.meta.reliability);
  EXPECT_EQ(5u, reply.meta.max_retransmits);
  EXPECT_EQ(0u, reply.meta.max_lifetime);
  server.quiet();
}

TEST(RtcDc, FailedResetQuarantinesStreamUntilSctpCompletion) {
  Manager client, server;
  client.ready(xRtcDcRole_Client, 1);
  server.ready(xRtcDcRole_Server, 1);
  auto local  = client.create();
  auto remote = client.open(server, local);
  EXPECT_EQ(xErrno_Ok, xRtcDcCloseChannel(client.dc, local));
  xRtcDcResetRequest req;
  ASSERT_EQ(xErrno_Ok, xRtcDcPollReset(client.dc, &req));
  EXPECT_EQ(xErrno_Ok, xRtcDcHandleResetResult(client.dc, req.id, xErrno_SysError));
  EXPECT_EQ(xErrno_SysError, client.event(xRtcDcEventKind_Failed, local).error);
  client.event(xRtcDcEventKind_ChannelClose, local);
  auto     opts = options();
  uint64_t id;
  EXPECT_EQ(xErrno_Again, xRtcDcCreateChannel(client.dc, &opts, &id));
  client.reset(0, 0);
  client.quiet();
  server.reset(0, 0);
  server.closed(remote, 0);
  client.open(server, client.create(), 0, 1);
}

} // namespace
