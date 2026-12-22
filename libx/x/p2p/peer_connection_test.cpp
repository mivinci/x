/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "peer_connection.h"

#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <x/base/event.h>

namespace {

struct Message {
  xDataChannelMsgType  type;
  std::vector<uint8_t> data;
};

struct Peer {
  xPeerConnection      pc       = nullptr;
  xDataChannel         outgoing = nullptr;
  xDataChannel         incoming = nullptr;
  int                  closes   = 0;
  std::vector<Message> messages;

  void create() {
    xPeerConnectionConf conf = {};
    conf.ctx                 = this;
    conf.on_datachannel      = [](xPeerConnection, xDataChannel channel, void *arg) {
      static_cast<Peer *>(arg)->incoming = channel;
    };
    conf.on_dc_open = [](xDataChannel channel, void *arg) {
      auto &peer = *static_cast<Peer *>(arg);
      if (channel != peer.incoming) peer.outgoing = channel;
    };
    conf.on_dc_message = [](xDataChannel, xDataChannelMsgType type, const uint8_t *data, size_t len,
                            void *arg) {
      Message message{type, {}};
      if (len) message.data.assign(data, data + len);
      static_cast<Peer *>(arg)->messages.push_back(std::move(message));
    };
    conf.on_dc_close = [](xDataChannel channel, void *arg) {
      auto &peer = *static_cast<Peer *>(arg);
      EXPECT_EQ(xDataChannelGetState(channel), xDataChannelState_Closed);
      if (peer.outgoing == channel) peer.outgoing = nullptr;
      if (peer.incoming == channel) peer.incoming = nullptr;
      ++peer.closes;
    };
    pc = xPeerConnectionCreate(&conf);
  }

  xDataChannel open(const char *label) {
    xDataChannelConf conf = {};
    strncpy(conf.label, label, sizeof(conf.label) - 1);
    conf.ordered = true;
    return xPeerConnectionCreateDataChannel(pc, &conf);
  }
};

class PeerConnectionTest : public ::testing::Test {
protected:
  void SetUp() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    a.create();
    b.create();
    ASSERT_NE(a.pc, nullptr);
    ASSERT_NE(b.pc, nullptr);
  }

  void TearDown() override {
    xPeerConnectionDestroy(a.pc);
    xPeerConnectionDestroy(b.pc);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
  }

  template <class Condition> bool wait_until(Condition ready) {
    bool expired = false;
    auto deadline =
      xTimerStart([](void *arg) { *static_cast<bool *>(arg) = true; }, &expired, nullptr, 10000, 0);
    if (!deadline) return false;
    while (!expired && !ready())
      xEventLoopRun(loop, X_RUN_ONCE);
    if (!expired) xTimerStop(deadline);
    return ready();
  }

  void exchange(bool corrupt_answer = false, const char *receive_limit = nullptr) {
    char *offer = xPeerConnectionCreateOffer(a.pc);
    ASSERT_NE(offer, nullptr);
    auto rc = xPeerConnectionSetRemoteDescription(b.pc, offer);
    free(offer);
    ASSERT_EQ(rc, xErrno_Ok);
    char *answer = xPeerConnectionCreateAnswer(b.pc);
    ASSERT_NE(answer, nullptr);
    std::string sdp(answer);
    free(answer);
    if (receive_limit) {
      const std::string field = "a=max-message-size:";
      const auto        pos   = sdp.find(field);
      ASSERT_NE(pos, std::string::npos);
      auto first = pos + field.size();
      sdp.replace(first, sdp.find('\r', first) - first, receive_limit);
    }
    if (corrupt_answer) {
      const std::string prefix = "a=fingerprint:sha-256 ";
      const auto        pos    = sdp.find(prefix);
      ASSERT_NE(pos, std::string::npos);
      auto &digit = sdp[pos + prefix.size()];
      digit       = digit == '0' ? '1' : '0';
    }
    ASSERT_EQ(xPeerConnectionSetRemoteDescription(a.pc, sdp.c_str()), xErrno_Ok);
  }

  xEventLoop loop = nullptr;
  Peer       a, b;
};

TEST_F(PeerConnectionTest, LoopbackOfferAnswerMessagesAndStreamParity) {
  EXPECT_EQ(a.open("offer-to-answer"), nullptr);
  ASSERT_NO_FATAL_FAILURE(exchange());
  ASSERT_TRUE(wait_until([&] { return a.outgoing && b.incoming; }));
  EXPECT_EQ(xDtlsTransportGetRole(xPeerConnectionGetDtlsTransport(a.pc)), xDtlsRole_Passive);
  EXPECT_EQ(xDtlsTransportGetRole(xPeerConnectionGetDtlsTransport(b.pc)), xDtlsRole_Active);
  EXPECT_EQ(xDataChannelGetStreamId(a.outgoing) & 1, 1);
  EXPECT_EQ(xDataChannelGetStreamId(a.outgoing), xDataChannelGetStreamId(b.incoming));
  EXPECT_STREQ(xDataChannelGetLabel(b.incoming), "offer-to-answer");

  auto reverse = b.open("answer-to-offer");
  ASSERT_NE(reverse, nullptr);
  ASSERT_TRUE(wait_until([&] { return b.outgoing && a.incoming; }));
  EXPECT_EQ(b.outgoing, reverse);
  EXPECT_EQ(xDataChannelGetStreamId(b.outgoing) & 1, 0);
  EXPECT_EQ(xDataChannelGetStreamId(b.outgoing), xDataChannelGetStreamId(a.incoming));
  EXPECT_STREQ(xDataChannelGetLabel(a.incoming), "answer-to-offer");

  std::vector<uint8_t> binary(65536);
  for (size_t i = 0; i < binary.size(); ++i)
    binary[i] = static_cast<uint8_t>(i * 37 + i / 251);
  for (auto channel : {a.outgoing, b.outgoing}) {
    ASSERT_EQ(xDataChannelSendString(channel, "", 0), xErrno_Ok);
    ASSERT_EQ(xDataChannelSendBinary(channel, nullptr, 0), xErrno_Ok);
    ASSERT_EQ(xDataChannelSendString(channel, "a\0b", 3), xErrno_Ok);
    ASSERT_EQ(xDataChannelSendBinary(channel, binary.data(), binary.size()), xErrno_Ok);
  }
  ASSERT_TRUE(wait_until([&] {
    return a.messages.size() >= 4 && b.messages.size() >= 4 &&
           !xDataChannelGetBufferedAmount(a.outgoing) && !xDataChannelGetBufferedAmount(b.outgoing);
  }));
  for (auto peer : {&a, &b}) {
    const auto &messages = peer->messages;
    ASSERT_EQ(messages.size(), 4u);
    EXPECT_EQ(messages[0].type, xDataChannelMsgType_String);
    EXPECT_TRUE(messages[0].data.empty());
    EXPECT_EQ(messages[1].type, xDataChannelMsgType_Binary);
    EXPECT_TRUE(messages[1].data.empty());
    EXPECT_EQ(messages[2].type, xDataChannelMsgType_String);
    EXPECT_EQ(messages[2].data, (std::vector<uint8_t>{'a', 0, 'b'}));
    EXPECT_EQ(messages[3].type, xDataChannelMsgType_Binary);
    EXPECT_EQ(messages[3].data, binary);
  }
  xDataChannelClose(a.outgoing);
  ASSERT_TRUE(wait_until([&] { return a.closes && b.closes; }));
  EXPECT_EQ(a.outgoing, nullptr);
  EXPECT_EQ(b.incoming, nullptr);
  EXPECT_EQ(xDataChannelGetState(b.outgoing), xDataChannelState_Open);
  EXPECT_EQ(xDataChannelGetState(a.incoming), xDataChannelState_Open);
}

TEST_F(PeerConnectionTest, WrongFingerprintIsRejectedWithoutOpeningChannel) {
  EXPECT_EQ(a.open("must-not-open"), nullptr);
  ASSERT_NO_FATAL_FAILURE(exchange(true));
  ASSERT_TRUE(
    wait_until([&] { return xPeerConnectionGetState(a.pc) == xPeerConnectionState_Failed; }));
  EXPECT_EQ(xDtlsTransportGetState(xPeerConnectionGetDtlsTransport(a.pc)), xDtlsState_Failed);
  EXPECT_EQ(a.outgoing, nullptr);
  EXPECT_EQ(b.incoming, nullptr);
}

TEST_F(PeerConnectionTest, PeerReceiveLimitAppliesToTextAndBinaryInOneDirection) {
  ASSERT_NO_FATAL_FAILURE(exchange(false, "4"));
  EXPECT_EQ(xPeerConnectionGetMaxMessageSize(a.pc), 4u);
  EXPECT_EQ(xPeerConnectionGetMaxMessageSize(b.pc), 65536u);
  ASSERT_TRUE(
    wait_until([&] { return xPeerConnectionGetState(a.pc) == xPeerConnectionState_Connected; }));
  ASSERT_NE(a.open("a label longer than four bytes"), nullptr);
  ASSERT_TRUE(wait_until([&] { return a.outgoing && b.incoming; }));
  const uint8_t data[] = {1, 2, 3, 4, 5};
  EXPECT_EQ(xDataChannelSendString(a.outgoing, "12345", 5), xErrno_InvalidArg);
  EXPECT_EQ(xDataChannelSendBinary(a.outgoing, data, 5), xErrno_InvalidArg);
  EXPECT_EQ(xDataChannelGetBufferedAmount(a.outgoing), 0u);
  ASSERT_EQ(xDataChannelSendString(a.outgoing, "1234", 4), xErrno_Ok);
  ASSERT_EQ(xDataChannelSendBinary(b.incoming, data, 5), xErrno_Ok);
  ASSERT_TRUE(wait_until([&] { return !a.messages.empty() && !b.messages.empty(); }));
  EXPECT_EQ(a.messages.front().data.size(), 5u);
  EXPECT_EQ(b.messages.front().data.size(), 4u);
}

TEST_F(PeerConnectionTest, InvalidSdpAndNegotiationOrdering) {
  EXPECT_EQ(xPeerConnectionCreateAnswer(a.pc), nullptr);
  EXPECT_NE(xPeerConnectionSetRemoteDescription(a.pc, "not an SDP"), xErrno_Ok);
  EXPECT_NE(xPeerConnectionSetRemoteDescription(a.pc, "v=0\r\ns=-\r\nt=0 0\r\n"), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(exchange());
  EXPECT_EQ(xPeerConnectionCreateOffer(b.pc), nullptr);
  EXPECT_EQ(xPeerConnectionSetRemoteDescription(a.pc, "duplicate"), xErrno_InvalidState);
  EXPECT_EQ(xPeerConnectionCreateAnswer(a.pc), nullptr);
}

} // namespace
