/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * datachannel_test.cpp - Integration tests for WebRTC DataChannel stack
 *
 * Tests the full pipeline: DCEP encoding/decoding, SDP WebRTC format,
 * and DataChannel manager lifecycle.
 */

#include "datachannel.h"
#include "sdp.h"

#include <string.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <x/base/event.h>
#include <x/base/test_helper.h>

/* ═══════════════════════════════════════════════════════════
 *  DCEP Encoding / Decoding Tests
 * ═══════════════════════════════════════════════════════════ */

class DcepTest : public ::testing::Test {};

TEST_F(DcepTest, OpenMessageRoundTrip) {
  /* Create a DataChannel config */
  xDataChannelConf conf;
  memset(&conf, 0, sizeof(conf));
  strncpy(conf.label, "test-channel", XDC_MAX_LABEL_LEN - 1);
  strncpy(conf.protocol, "", XDC_MAX_PROTOCOL_LEN - 1);
  conf.ordered = true;

  /* Encode OPEN message manually via the internal DCEP format:
   * byte 0: message type (0x03 = DATA_CHANNEL_OPEN)
   * byte 1: channel type
   * bytes 2-3: priority
   * bytes 4-7: reliability parameter
   * bytes 8-9: label length
   * bytes 10-11: protocol length
   * bytes 12+: label + protocol */
  uint8_t buf[512];
  size_t  label_len = strlen(conf.label);

  buf[0]  = XDCEP_DATA_CHANNEL_OPEN;
  buf[1]  = XDCEP_CHANNEL_RELIABLE; /* ordered, reliable */
  buf[2]  = 0;
  buf[3]  = 0;
  buf[4]  = 0;
  buf[5]  = 0;
  buf[6]  = 0;
  buf[7]  = 0;
  buf[8]  = static_cast<uint8_t>(label_len >> 8);
  buf[9]  = static_cast<uint8_t>(label_len);
  buf[10] = 0;
  buf[11] = 0;
  memcpy(buf + 12, conf.label, label_len);

  size_t total = 12 + label_len;

  /* Verify the message type */
  EXPECT_EQ(buf[0], XDCEP_DATA_CHANNEL_OPEN);
  EXPECT_EQ(buf[1], XDCEP_CHANNEL_RELIABLE);
  EXPECT_EQ(total, 12 + strlen("test-channel"));
}

TEST_F(DcepTest, AckMessage) {
  uint8_t ack = XDCEP_DATA_CHANNEL_ACK;
  EXPECT_EQ(ack, 0x02);
}

TEST_F(DcepTest, ChannelTypeUnordered) {
  /* Unordered reliable = 0x80 */
  EXPECT_EQ(XDCEP_CHANNEL_RELIABLE_UNORDERED, 0x80);
}

TEST_F(DcepTest, ChannelTypePartialRetransmit) {
  EXPECT_EQ(XDCEP_CHANNEL_PARTIAL_RTXS, 0x01);
  EXPECT_EQ(XDCEP_CHANNEL_PARTIAL_RTXS_UNORDERED, 0x81);
}

TEST_F(DcepTest, ChannelTypePartialTime) {
  EXPECT_EQ(XDCEP_CHANNEL_PARTIAL_TIME, 0x02);
  EXPECT_EQ(XDCEP_CHANNEL_PARTIAL_TIME_UNORDERED, 0x82);
}

/* ═══════════════════════════════════════════════════════════
 *  WebRTC SDP Encoding / Decoding Tests
 * ═══════════════════════════════════════════════════════════ */

class WebRTCSdpTest : public ::testing::Test {};

TEST_F(WebRTCSdpTest, EncodeWebRTCSdp) {
  char buf[XSDP_MAX_SIZE];
  int  len = xIceSdpEncodeWebRTC("user1234", "pass5678", NULL, 0, true,
                                 "sha-256 AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
                                  "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99",
                                 xIceSdpSetup_Actpass, "0", 5000, buf, sizeof(buf));

  ASSERT_GT(len, 0);
  buf[len] = '\0';

  /* Verify required WebRTC SDP fields */
  EXPECT_NE(strstr(buf, "v=0"), nullptr);
  EXPECT_NE(strstr(buf, "a=group:BUNDLE 0"), nullptr);
  EXPECT_NE(strstr(buf, "m=application 9 UDP/DTLS/SCTP webrtc-datachannel"), nullptr);
  EXPECT_NE(strstr(buf, "a=mid:0"), nullptr);
  EXPECT_NE(strstr(buf, "a=ice-ufrag:user1234"), nullptr);
  EXPECT_NE(strstr(buf, "a=ice-pwd:pass5678"), nullptr);
  EXPECT_NE(strstr(buf, "a=fingerprint:sha-256 AA:BB:CC"), nullptr);
  EXPECT_NE(strstr(buf, "a=setup:actpass"), nullptr);
  EXPECT_NE(strstr(buf, "a=sctp-port:5000"), nullptr);
  EXPECT_NE(strstr(buf, "a=ice-options:trickle"), nullptr);
}

TEST_F(WebRTCSdpTest, DecodeWebRTCSdp) {
  const char *sdp = "v=0\r\n"
                    "o=- 0 0 IN IP4 0.0.0.0\r\n"
                    "s=-\r\n"
                    "t=0 0\r\n"
                    "a=group:BUNDLE 0\r\n"
                    "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                    "c=IN IP4 0.0.0.0\r\n"
                    "a=mid:0\r\n"
                    "a=ice-ufrag:testufrag\r\n"
                    "a=ice-pwd:testpassword\r\n"
                    "a=fingerprint:sha-256 AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
                    "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
                    "a=setup:active\r\n"
                    "a=sctp-port:5000\r\n"
                    "a=ice-options:trickle\r\n";

  xIceSdp parsed;
  xErrno  err = xIceSdpDecode(sdp, strlen(sdp), &parsed);
  ASSERT_EQ(err, xErrno_Ok);

  EXPECT_STREQ(parsed.ice_ufrag, "testufrag");
  EXPECT_STREQ(parsed.ice_pwd, "testpassword");
  EXPECT_TRUE(parsed.is_webrtc);
  EXPECT_TRUE(parsed.trickle);
  EXPECT_NE(strstr(parsed.fingerprint, "sha-256 AA:BB:CC"), nullptr);
  EXPECT_EQ(parsed.setup, xIceSdpSetup_Active);
  EXPECT_STREQ(parsed.mid, "0");
  EXPECT_EQ(parsed.sctp_port, 5000);
}

TEST_F(WebRTCSdpTest, DecodeWebRTCSdpMissingFingerprint) {
  const char *sdp = "v=0\r\n"
                    "o=- 0 0 IN IP4 0.0.0.0\r\n"
                    "s=-\r\n"
                    "t=0 0\r\n"
                    "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                    "c=IN IP4 0.0.0.0\r\n"
                    "a=ice-ufrag:testufrag\r\n"
                    "a=ice-pwd:testpassword\r\n"
                    "a=setup:active\r\n";

  xIceSdp parsed;
  xErrno  err = xIceSdpDecode(sdp, strlen(sdp), &parsed);

  /* WebRTC SDP without fingerprint should fail */
  EXPECT_EQ(err, xErrno_InvalidArg);
}

TEST_F(WebRTCSdpTest, DecodePureIceSdpBackwardCompat) {
  const char *sdp = "v=0\r\n"
                    "o=- 0 0 IN IP4 0.0.0.0\r\n"
                    "s=-\r\n"
                    "t=0 0\r\n"
                    "m=application 9 UDP/ICE 0\r\n"
                    "c=IN IP4 0.0.0.0\r\n"
                    "a=ice-ufrag:pureice\r\n"
                    "a=ice-pwd:pureicepwd\r\n"
                    "a=ice-options:trickle\r\n";

  xIceSdp parsed;
  xErrno  err = xIceSdpDecode(sdp, strlen(sdp), &parsed);
  ASSERT_EQ(err, xErrno_Ok);

  /* Pure ICE SDP should parse fine without fingerprint */
  EXPECT_FALSE(parsed.is_webrtc);
  EXPECT_STREQ(parsed.ice_ufrag, "pureice");
  EXPECT_STREQ(parsed.ice_pwd, "pureicepwd");
  EXPECT_TRUE(parsed.trickle);
}

TEST_F(WebRTCSdpTest, EncodeDecodeRoundTrip) {
  char buf[XSDP_MAX_SIZE];
  int  len = xIceSdpEncodeWebRTC("roundtrip_ufrag", "roundtrip_pwd", NULL, 0, true,
                                 "sha-256 01:02:03:04:05:06:07:08:09:0A:0B:0C:0D:0E:0F:10:"
                                  "11:12:13:14:15:16:17:18:19:1A:1B:1C:1D:1E:1F:20",
                                 xIceSdpSetup_Passive, "data", 5000, buf, sizeof(buf));

  ASSERT_GT(len, 0);
  buf[len] = '\0';

  xIceSdp parsed;
  xErrno  err = xIceSdpDecode(buf, static_cast<size_t>(len), &parsed);
  ASSERT_EQ(err, xErrno_Ok);

  EXPECT_STREQ(parsed.ice_ufrag, "roundtrip_ufrag");
  EXPECT_STREQ(parsed.ice_pwd, "roundtrip_pwd");
  EXPECT_TRUE(parsed.is_webrtc);
  EXPECT_EQ(parsed.setup, xIceSdpSetup_Passive);
  EXPECT_STREQ(parsed.mid, "data");
  EXPECT_EQ(parsed.sctp_port, 5000);
}

/* ═══════════════════════════════════════════════════════════
 *  DataChannel Manager Tests
 * ═══════════════════════════════════════════════════════════ */

/* These tests verify the DataChannel manager's state machine
 * without a real SCTP transport (SCTP calls will fail gracefully). */

class DataChannelMgrTest : public ::testing::Test {};

TEST_F(DataChannelMgrTest, CreateManagerNullSctp) {
  xDataChannelMgrConf conf;
  memset(&conf, 0, sizeof(conf));
  conf.sctp = NULL;

  xDataChannelMgr mgr = xDataChannelMgrCreate(&conf);
  EXPECT_EQ(mgr, nullptr);
}

TEST_F(DataChannelMgrTest, DestroyNull) {
  /* Should not crash */
  xDataChannelMgrDestroy(NULL);
}

TEST_F(DataChannelMgrTest, OnDataNull) {
  /* Should not crash */
  xDataChannelMgrOnData(NULL, 0, 0, NULL, 0);
}

TEST_F(DataChannelMgrTest, OnStreamCloseNull) {
  /* Should not crash */
  xDataChannelMgrOnStreamClose(NULL, 0);
}

TEST_F(DataChannelMgrTest, SetRoleNull) {
  /* Should not crash */
  xDataChannelMgrSetRole(NULL, true);
}

TEST_F(DataChannelMgrTest, SetCallbacksNull) {
  xDataChannelConf conf;
  memset(&conf, 0, sizeof(conf));
  /* Both calls should be harmless */
  xDataChannelSetCallbacks(NULL, &conf);
  xDataChannelSetCallbacks(NULL, NULL);
}

TEST_F(DataChannelMgrTest, OnDataEmptyPayloadDoesNotCrash) {
  xDataChannelMgrOnData(NULL, 1, XSCTP_PPID_STRING_EMPTY, NULL, 0);
}

/* ═══════════════════════════════════════════════════════════
 *  DataChannel API Tests
 * ═══════════════════════════════════════════════════════════ */

TEST(DataChannelApiTest, SendStringNull) {
  xErrno err = xDataChannelSendString(NULL, "hello", 5);
  EXPECT_EQ(err, xErrno_InvalidArg);
}

TEST(DataChannelApiTest, SendBinaryNull) {
  uint8_t data[] = {1, 2, 3};
  xErrno  err    = xDataChannelSendBinary(NULL, data, sizeof(data));
  EXPECT_EQ(err, xErrno_InvalidArg);
}

TEST(DataChannelApiTest, CloseNull) {
  /* Should not crash */
  xDataChannelClose(NULL);
}

TEST(DataChannelApiTest, GetLabelNull) {
  const char *label = xDataChannelGetLabel(NULL);
  EXPECT_STREQ(label, "");
}

TEST(DataChannelApiTest, GetStateNull) {
  xDataChannelState state = xDataChannelGetState(NULL);
  EXPECT_EQ(state, xDataChannelState_Closed);
}

TEST(DataChannelApiTest, GetStreamIdNull) {
  uint16_t id = xDataChannelGetStreamId(NULL);
  EXPECT_EQ(id, 0);
}

/* ═══════════════════════════════════════════════════════════
 *  SCTP PPID Constants Tests
 * ═══════════════════════════════════════════════════════════ */

TEST(SctpPpidTest, PpidValues) {
  EXPECT_EQ(XSCTP_PPID_DCEP, 50);
  EXPECT_EQ(XSCTP_PPID_STRING, 51);
  EXPECT_EQ(XSCTP_PPID_BINARY, 53);
  EXPECT_EQ(XSCTP_PPID_STRING_EMPTY, 56);
  EXPECT_EQ(XSCTP_PPID_BINARY_EMPTY, 57);
}

/* ═══════════════════════════════════════════════════════════
 *  Real SCTP-backed DataChannel State-Machine Tests
 * ═══════════════════════════════════════════════════════════ */

namespace {

struct RawMessage {
  uint16_t             stream_id = 0;
  uint32_t             ppid      = 0;
  std::vector<uint8_t> data;
};

struct ChannelMessage {
  xDataChannelMsgType  type = xDataChannelMsgType_String;
  std::vector<uint8_t> data;
};

struct Side {
  xEventLoop      loop           = nullptr;
  xDtlsTransport  dtls           = nullptr;
  xSctpTransport  sctp           = nullptr;
  xDataChannelMgr mgr            = nullptr;
  xDtlsState      dtls_state     = xDtlsState_New;
  bool            sctp_connected = false;
  bool            is_client      = false;
  Side           *peer           = nullptr;

  std::vector<RawMessage>     raw_messages;
  std::vector<ChannelMessage> messages;
  std::vector<xDataChannel>   remote_channels;
  xDataChannel                local_channel  = nullptr;
  xDataChannel                remote_channel = nullptr;

  int               open_calls          = 0;
  int               remote_open_calls   = 0;
  int               close_calls         = 0;
  int               low_calls           = 0;
  void             *last_open_ctx       = nullptr;
  void             *last_message_ctx    = nullptr;
  void             *last_close_ctx      = nullptr;
  void             *last_low_ctx        = nullptr;
  xDataChannel      last_closed_channel = nullptr;
  xDataChannel      last_low_channel    = nullptr;
  xDataChannelState state_during_close  = xDataChannelState_Connecting;
  uint16_t          stream_during_close = 0;
  std::string       label_during_close;

  static Side *from(void *arg) {
    return static_cast<Side *>(arg);
  }

  static xErrno dtls_send(const uint8_t *data, size_t len, void *arg) {
    Side *self = from(arg);
    if (self->peer && self->peer->dtls) {
      xDtlsTransportFeedInput(self->peer->dtls, data, len);
    }
    return xErrno_Ok;
  }

  static void dtls_state_cb(xDtlsTransport, xDtlsState state, void *arg) {
    Side *self       = from(arg);
    self->dtls_state = state;
  }

  static void dtls_data_cb(xDtlsTransport, const uint8_t *data, size_t len, void *arg) {
    Side *self = from(arg);
    if (self->sctp) xSctpTransportFeedInput(self->sctp, data, len);
  }

  static void sctp_state_cb(xSctpTransport, bool connected, void *arg) {
    Side *self           = from(arg);
    self->sctp_connected = connected;
  }

  static void sctp_data_cb(xSctpTransport, uint16_t stream_id, uint32_t ppid, const uint8_t *data,
                           size_t len, void *arg) {
    Side      *self = from(arg);
    RawMessage message;
    message.stream_id = stream_id;
    message.ppid      = ppid;
    if (len) message.data.assign(data, data + len);
    self->raw_messages.push_back(message);
    if (self->mgr) xDataChannelMgrOnData(self->mgr, stream_id, ppid, data, len);
  }

  static void sctp_close_cb(xSctpTransport, uint16_t stream_id, void *arg) {
    Side *self = from(arg);
    if (self->mgr) xDataChannelMgrOnStreamClose(self->mgr, stream_id);
  }

  static void sctp_low_cb(xSctpTransport, void *arg) {
    Side *self = from(arg);
    if (self->mgr) xDataChannelMgrOnBufferedAmountLow(self->mgr);
  }

  static void on_open(xDataChannel channel, void *arg) {
    Side *self = from(arg);
    self->open_calls++;
    self->last_open_ctx = arg;
    if (!self->local_channel) self->local_channel = channel;
  }

  static void on_remote_open(xDataChannelMgr, xDataChannel channel, void *arg) {
    Side *self = from(arg);
    self->remote_open_calls++;
    self->remote_channel = channel;
    self->remote_channels.push_back(channel);
  }

  static void on_message(xDataChannel, xDataChannelMsgType type, const uint8_t *data, size_t len,
                         void *arg) {
    Side *self             = from(arg);
    self->last_message_ctx = arg;
    ChannelMessage message;
    message.type = type;
    if (len) message.data.assign(data, data + len);
    self->messages.push_back(message);
  }

  static void on_close(xDataChannel channel, void *arg) {
    Side *self = from(arg);
    self->close_calls++;
    self->last_close_ctx      = arg;
    self->last_closed_channel = channel;
    self->state_during_close  = xDataChannelGetState(channel);
    self->stream_during_close = xDataChannelGetStreamId(channel);
    self->label_during_close  = xDataChannelGetLabel(channel);
    xDataChannelSetCallbacks(channel, NULL);
  }

  static void on_low(xDataChannel channel, void *arg) {
    Side *self = from(arg);
    self->low_calls++;
    self->last_low_ctx     = arg;
    self->last_low_channel = channel;
  }
};

class DataChannelLoopbackTest : public ::testing::Test {
protected:
  Side sides_[2];

  void SetUp() override {
    xEventLoop loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    for (int i = 0; i < 2; ++i) {
      sides_[i].loop = loop;
      xDtlsTransportConf conf;
      memset(&conf, 0, sizeof(conf));
      conf.loop            = loop;
      conf.role            = i == 0 ? xDtlsRole_Active : xDtlsRole_Passive;
      conf.send_fn         = Side::dtls_send;
      conf.send_arg        = &sides_[i];
      conf.on_state_change = Side::dtls_state_cb;
      conf.on_data         = Side::dtls_data_cb;
      conf.ctx             = &sides_[i];
      sides_[i].dtls       = xDtlsTransportCreate(&conf);
      ASSERT_NE(sides_[i].dtls, nullptr);
    }
    sides_[0].peer      = &sides_[1];
    sides_[1].peer      = &sides_[0];
    sides_[0].is_client = true;
    sides_[1].is_client = false;

    for (int i = 0; i < 2; ++i) {
      xSctpTransportConf conf;
      memset(&conf, 0, sizeof(conf));
      conf.loop                   = loop;
      conf.dtls                   = sides_[i].dtls;
      conf.on_state_change        = Side::sctp_state_cb;
      conf.on_data                = Side::sctp_data_cb;
      conf.on_stream_close        = Side::sctp_close_cb;
      conf.on_buffered_amount_low = Side::sctp_low_cb;
      conf.ctx                    = &sides_[i];
      sides_[i].sctp              = xSctpTransportCreate(&conf);
      ASSERT_NE(sides_[i].sctp, nullptr);
    }

    ASSERT_EQ(xDtlsTransportStart(sides_[0].dtls), xErrno_Ok);
    ASSERT_EQ(xDtlsTransportStart(sides_[1].dtls), xErrno_Ok);

    wait_for_state(5000, [this] {
      return sides_[0].dtls_state == xDtlsState_Connected &&
             sides_[1].dtls_state == xDtlsState_Connected;
    });
    ASSERT_EQ(sides_[0].dtls_state, xDtlsState_Connected);
    ASSERT_EQ(sides_[1].dtls_state, xDtlsState_Connected);

    ASSERT_EQ(xSctpTransportStart(sides_[0].sctp), xErrno_Ok);
    ASSERT_EQ(xSctpTransportStart(sides_[1].sctp), xErrno_Ok);
    wait_for_state(5000, [this] { return sides_[0].sctp_connected && sides_[1].sctp_connected; });
    ASSERT_TRUE(sides_[0].sctp_connected);
    ASSERT_TRUE(sides_[1].sctp_connected);
  }

  void TearDown() override {
    for (int i = 0; i < 2; ++i) {
      if (sides_[i].mgr) xDataChannelMgrDestroy(sides_[i].mgr);
      sides_[i].mgr = nullptr;
    }
    for (int i = 0; i < 2; ++i) {
      if (sides_[i].sctp) xSctpTransportDestroy(sides_[i].sctp);
      sides_[i].sctp = nullptr;
    }
    for (int i = 0; i < 2; ++i) {
      if (sides_[i].dtls) xDtlsTransportDestroy(sides_[i].dtls);
      sides_[i].dtls = nullptr;
    }
    xEventLoopLeave();
    if (sides_[0].loop) xEventLoopDestroy(sides_[0].loop);
  }

  template <typename Predicate> bool wait_for_state(int timeout_ms, Predicate predicate) {
    struct Context {
      xEventLoop loop;
      bool       done;
      Predicate  predicate;
    } context{sides_[0].loop, false, predicate};
    xTimer checker = xTimerStart(
      [](void *arg) {
        auto *ctx = static_cast<Context *>(arg);
        if (ctx->predicate()) {
          ctx->done = true;
          xEventLoopStop(ctx->loop);
        }
      },
      &context, NULL, 5, 5);
    xTimer watchdog = xTimerStart([](void *arg) { xEventLoopStop(static_cast<xEventLoop>(arg)); },
                                  sides_[0].loop, NULL, static_cast<uint64_t>(timeout_ms), 0);
    xEventLoopRun(sides_[0].loop, X_RUN_DEFAULT);
    if (checker) xTimerStop(checker);
    if (watchdog) xTimerStop(watchdog);
    return context.done;
  }

  void create_managers() {
    for (int i = 0; i < 2; ++i) {
      xDataChannelMgrConf conf;
      memset(&conf, 0, sizeof(conf));
      conf.sctp           = sides_[i].sctp;
      conf.on_remote_open = Side::on_remote_open;
      conf.on_close       = Side::on_close;
      conf.ctx            = &sides_[i];
      sides_[i].mgr       = xDataChannelMgrCreate(&conf);
      ASSERT_NE(sides_[i].mgr, nullptr);
      xDataChannelMgrSetRole(sides_[i].mgr, sides_[i].is_client);
    }
  }

  xDataChannel create_channel(int side, const char *label) {
    xDataChannel channel = create_channel_raw(side, label);
    EXPECT_NE(channel, nullptr);
    return channel;
  }

  xDataChannel create_channel_raw(int side, const char *label) {
    xDataChannelConf conf;
    memset(&conf, 0, sizeof(conf));
    strncpy(conf.label, label, sizeof(conf.label) - 1);
    conf.ordered                = true;
    conf.on_open                = Side::on_open;
    conf.on_message             = Side::on_message;
    conf.on_close               = Side::on_close;
    conf.on_buffered_amount_low = Side::on_low;
    conf.ctx                    = &sides_[side];
    return xDataChannelCreate(sides_[side].mgr, &conf);
  }

  bool pump_until(int timeout_ms, std::function<bool()> predicate) {
    return wait_for_state(timeout_ms, [&predicate] { return predicate(); });
  }

  bool pump_until_channel_open(int side) {
    int peer = 1 - side;
    return pump_until(5000, [this, side, peer] {
      return sides_[side].local_channel &&
             xDataChannelGetState(sides_[side].local_channel) == xDataChannelState_Open &&
             sides_[peer].remote_channel &&
             xDataChannelGetState(sides_[peer].remote_channel) == xDataChannelState_Open;
    });
  }
};

struct CallbackState {
  int                         open_calls    = 0;
  int                         message_calls = 0;
  int                         close_calls   = 0;
  int                         low_calls     = 0;
  std::vector<ChannelMessage> messages;
  xDataChannel                last_message_channel = nullptr;
  xDataChannel                last_low_channel     = nullptr;
  xDataChannel                last_close_channel   = nullptr;
  xDataChannelMgr             mgr                  = nullptr;
  xDataChannel                other_to_close       = nullptr;
  Side                       *side                 = nullptr;
  xDataChannelState           state_during_close   = xDataChannelState_Connecting;

  static void on_open(xDataChannel channel, void *arg) {
    auto *state = static_cast<CallbackState *>(arg);
    state->open_calls++;
  }

  static void on_remote_open(xDataChannelMgr, xDataChannel channel, void *arg) {
    auto *state = static_cast<CallbackState *>(arg);
    if (state->side) state->side->remote_channel = channel;
  }

  static void on_message(xDataChannel channel, xDataChannelMsgType type, const uint8_t *data,
                         size_t len, void *arg) {
    auto *state = static_cast<CallbackState *>(arg);
    state->message_calls++;
    state->last_message_channel = channel;
    ChannelMessage message;
    message.type = type;
    if (len) message.data.assign(data, data + len);
    state->messages.push_back(message);
  }

  static void on_close(xDataChannel channel, void *arg) {
    auto *state = static_cast<CallbackState *>(arg);
    state->close_calls++;
    state->last_close_channel = channel;
    state->state_during_close = xDataChannelGetState(channel);
  }

  static void on_low(xDataChannel channel, void *arg) {
    auto *state = static_cast<CallbackState *>(arg);
    state->low_calls++;
    state->last_low_channel = channel;
    if (state->other_to_close) {
      xDataChannel to_close = state->other_to_close;
      state->other_to_close = nullptr;
      if (state->mgr) {
        xDataChannelMgrOnStreamClose(state->mgr, xDataChannelGetStreamId(to_close));
      }
    }
  }
};

struct CloseInRemoteOpen {
  xDataChannelMgr mgr     = nullptr;
  xDataChannel    channel = nullptr;

  static void on_remote_open(xDataChannelMgr mgr, xDataChannel channel, void *arg) {
    auto *self    = static_cast<CloseInRemoteOpen *>(arg);
    self->channel = channel;
    xDataChannelMgrOnStreamClose(mgr, xDataChannelGetStreamId(channel));
  }

  static void on_open(xDataChannel, void *) {}
};

int encode_dcep_open(const char *label, uint8_t *buf, size_t cap) {
  size_t label_len = strlen(label);
  if (12 + label_len > cap) return -1;
  memset(buf, 0, 12 + label_len);
  buf[0] = XDCEP_DATA_CHANNEL_OPEN;
  buf[1] = XDCEP_CHANNEL_RELIABLE;
  buf[8] = static_cast<uint8_t>(label_len >> 8);
  buf[9] = static_cast<uint8_t>(label_len);
  memcpy(buf + 12, label, label_len);
  return static_cast<int>(12 + label_len);
}

} // namespace

TEST_F(DataChannelLoopbackTest, RoleStreamParityAndReuse) {
  create_managers();
  xDataChannel client_a = create_channel(0, "client-a");
  xDataChannel client_b = create_channel(0, "client-b");
  xDataChannel server_a = create_channel(1, "server-a");
  xDataChannel server_b = create_channel(1, "server-b");
  ASSERT_NE(client_a, nullptr);
  ASSERT_NE(server_a, nullptr);

  EXPECT_EQ(xDataChannelGetStreamId(client_a) & 1u, 0u);
  EXPECT_EQ(xDataChannelGetStreamId(server_a) & 1u, 1u);
  EXPECT_EQ(xDataChannelGetStreamId(client_a), 0u);
  EXPECT_EQ(xDataChannelGetStreamId(server_a), 1u);
  EXPECT_EQ(xDataChannelGetStreamId(client_b), 2u);
  EXPECT_EQ(xDataChannelGetStreamId(server_b), 3u);

  ASSERT_TRUE(pump_until_channel_open(0));
  ASSERT_TRUE(pump_until(5000, [this] {
    return sides_[0].remote_channels.size() == 2 && sides_[1].remote_channels.size() == 2;
  }));

  xDataChannel wrong_parity = create_channel(1, "wrong-parity");
  ASSERT_NE(wrong_parity, nullptr);
  uint8_t open_buf[128];
  int     open_len = encode_dcep_open("must-reject", open_buf, sizeof(open_buf));
  ASSERT_GT(open_len, 0);
  size_t before = sides_[0].remote_channels.size();
  xDataChannelMgrOnData(sides_[0].mgr, 1, XSCTP_PPID_DCEP, open_buf, static_cast<size_t>(open_len));
  EXPECT_EQ(sides_[0].remote_channels.size(), before);

  xDataChannelClose(client_a);
  ASSERT_TRUE(
    pump_until(5000, [this] { return sides_[0].close_calls == 1 && sides_[1].close_calls == 1; }));
  xDataChannel reused = create_channel(0, "client-reused");
  ASSERT_NE(reused, nullptr);
  EXPECT_EQ(xDataChannelGetStreamId(reused), 0u);
}

TEST_F(DataChannelLoopbackTest, PartialReliabilityFieldsAreMutuallyExclusive) {
  create_managers();
  xDataChannelConf conf;
  memset(&conf, 0, sizeof(conf));
  strncpy(conf.label, "invalid-reliability", sizeof(conf.label) - 1);
  conf.ordered              = true;
  conf.max_retransmits      = 3;
  conf.max_packet_life_time = 100;
  EXPECT_EQ(xDataChannelCreate(sides_[0].mgr, &conf), nullptr);

  memset(&conf.max_packet_life_time, 0, sizeof(conf.max_packet_life_time));
  xDataChannel channel = xDataChannelCreate(sides_[0].mgr, &conf);
  ASSERT_NE(channel, nullptr);
  EXPECT_EQ(xDataChannelGetStreamId(channel), 0u);
}

TEST_F(DataChannelLoopbackTest, BoundedChannelsReuseSlotsAcrossCycles) {
  create_managers();
  std::vector<xDataChannel> channels;
  for (int i = 0; i < XDC_MAX_CHANNELS; ++i) {
    SCOPED_TRACE(::testing::Message() << "channel " << i);
    xDataChannel channel = create_channel(0, "full");
    ASSERT_NE(channel, nullptr);
    channels.push_back(channel);
    EXPECT_EQ(xDataChannelGetStreamId(channel), static_cast<uint16_t>(i * 2));
  }
  EXPECT_EQ(create_channel_raw(0, "overflow"), nullptr);
  for (size_t i = 0; i < channels.size(); ++i) {
    uint16_t stream_id = xDataChannelGetStreamId(channels[i]);
    xDataChannelMgrOnStreamClose(sides_[0].mgr, stream_id);
    if (i == 0) xDataChannelMgrOnStreamClose(sides_[0].mgr, stream_id);
  }
  EXPECT_EQ(sides_[0].close_calls, static_cast<int>(XDC_MAX_CHANNELS));

  for (int i = 0; i < 80; ++i) {
    xDataChannel channel = create_channel(0, "cycle");
    ASSERT_NE(channel, nullptr);
    EXPECT_EQ(xDataChannelGetStreamId(channel), 0u);
    xDataChannelMgrOnStreamClose(sides_[0].mgr, 0);
    EXPECT_EQ(sides_[0].close_calls, XDC_MAX_CHANNELS + i + 1);
  }
}

TEST_F(DataChannelLoopbackTest, RemoteMetadataAndIndependentCallbacks) {
  create_managers();
  xDataChannel local = create_channel(0, "remote-label");
  ASSERT_NE(local, nullptr);
  ASSERT_TRUE(pump_until_channel_open(0));
  ASSERT_TRUE(pump_until(5000, [this] { return sides_[1].remote_channel != nullptr; }));

  xDataChannel remote = sides_[1].remote_channel;
  EXPECT_STREQ(xDataChannelGetLabel(remote), "remote-label");
  EXPECT_EQ(xDataChannelGetStreamId(remote), xDataChannelGetStreamId(local));
  int remote_opens_before = sides_[1].remote_open_calls;

  CallbackState    callbacks;
  xDataChannelConf override_conf;
  memset(&override_conf, 0, sizeof(override_conf));
  override_conf.on_open                = CallbackState::on_open;
  override_conf.on_message             = CallbackState::on_message;
  override_conf.on_close               = CallbackState::on_close;
  override_conf.on_buffered_amount_low = CallbackState::on_low;
  override_conf.ctx                    = &callbacks;
  xDataChannelSetCallbacks(remote, &override_conf);

  EXPECT_STREQ(xDataChannelGetLabel(remote), "remote-label");
  EXPECT_EQ(xDataChannelGetState(remote), xDataChannelState_Open);
  EXPECT_EQ(xDataChannelGetStreamId(remote), xDataChannelGetStreamId(local));
  EXPECT_EQ(sides_[1].remote_open_calls, remote_opens_before);

  const uint8_t payload[] = {0xde, 0xad, 0xbe, 0xef};
  ASSERT_EQ(xDataChannelSendBinary(local, payload, sizeof(payload)), xErrno_Ok);
  ASSERT_TRUE(pump_until(5000, [&callbacks] { return callbacks.messages.size() == 1; }));
  EXPECT_EQ(callbacks.messages[0].type, xDataChannelMsgType_Binary);
  EXPECT_EQ(callbacks.messages[0].data, std::vector<uint8_t>(payload, payload + sizeof(payload)));
  EXPECT_EQ(callbacks.last_message_channel, remote);
  EXPECT_EQ(sides_[1].messages.size(), 0u);

  xDataChannelSetCallbacks(remote, NULL);
  ASSERT_EQ(xDataChannelSendString(local, "ignored", 7), xErrno_Ok);
  run_for(sides_[0].loop, 50);
  EXPECT_EQ(callbacks.messages.size(), 1u);

  xDataChannelSetCallbacks(remote, &override_conf);
  xDataChannelMgrOnStreamClose(sides_[1].mgr, xDataChannelGetStreamId(remote));
  EXPECT_EQ(callbacks.close_calls, 1);
  EXPECT_EQ(callbacks.state_during_close, xDataChannelState_Closed);
  EXPECT_EQ(callbacks.last_close_channel, remote);
  EXPECT_EQ(sides_[1].close_calls, 0);
}

TEST_F(DataChannelLoopbackTest, LocalCallbacksDoNotUseManagerFallback) {
  create_managers();
  xDataChannelMgrDestroy(sides_[0].mgr);
  xDataChannelMgrConf manager_conf;
  memset(&manager_conf, 0, sizeof(manager_conf));
  manager_conf.sctp           = sides_[0].sctp;
  manager_conf.on_remote_open = Side::on_remote_open;
  manager_conf.on_open        = Side::on_open;
  manager_conf.on_message     = Side::on_message;
  manager_conf.on_close       = Side::on_close;
  manager_conf.ctx            = &sides_[0];
  sides_[0].mgr               = xDataChannelMgrCreate(&manager_conf);
  ASSERT_NE(sides_[0].mgr, nullptr);
  xDataChannelMgrSetRole(sides_[0].mgr, true);

  CallbackState    local_callbacks;
  xDataChannelConf local_conf;
  memset(&local_conf, 0, sizeof(local_conf));
  strncpy(local_conf.label, "local-callbacks", sizeof(local_conf.label) - 1);
  local_conf.ordered    = true;
  local_conf.on_open    = CallbackState::on_open;
  local_conf.on_message = CallbackState::on_message;
  local_conf.on_close   = CallbackState::on_close;
  local_conf.ctx        = &local_callbacks;
  xDataChannel local    = xDataChannelCreate(sides_[0].mgr, &local_conf);
  ASSERT_NE(local, nullptr);
  ASSERT_TRUE(pump_until(5000, [this, local] {
    return xDataChannelGetState(local) == xDataChannelState_Open && sides_[1].remote_channel &&
           xDataChannelGetState(sides_[1].remote_channel) == xDataChannelState_Open;
  }));

  const uint8_t byte = 0x42;
  ASSERT_EQ(xDataChannelSendBinary(sides_[1].remote_channel, &byte, 1), xErrno_Ok);
  ASSERT_TRUE(
    pump_until(5000, [&local_callbacks] { return local_callbacks.messages.size() == 1; }));
  EXPECT_EQ(local_callbacks.messages[0].data, std::vector<uint8_t>(1, byte));
  EXPECT_EQ(local_callbacks.last_message_channel, local);
  EXPECT_TRUE(sides_[0].messages.empty());
  EXPECT_EQ(sides_[0].last_message_ctx, nullptr);
}

TEST_F(DataChannelLoopbackTest, EmptyMessagesSendEmptyPpidAndPlaceholderByte) {
  create_managers();
  xDataChannel local = create_channel(0, "empty");
  ASSERT_NE(local, nullptr);
  ASSERT_TRUE(pump_until_channel_open(0));
  ASSERT_TRUE(pump_until(5000, [this] { return sides_[1].remote_channel != nullptr; }));

  CallbackState    callbacks;
  xDataChannelConf conf;
  memset(&conf, 0, sizeof(conf));
  conf.on_message = CallbackState::on_message;
  conf.ctx        = &callbacks;
  xDataChannelSetCallbacks(sides_[1].remote_channel, &conf);

  ASSERT_EQ(xDataChannelSendString(local, NULL, 0), xErrno_Ok);
  ASSERT_EQ(xDataChannelSendBinary(local, NULL, 0), xErrno_Ok);
  ASSERT_EQ(xDataChannelSendString(local, "", 0), xErrno_Ok);
  ASSERT_EQ(xDataChannelSendBinary(local, static_cast<const uint8_t *>(nullptr), 0), xErrno_Ok);
  ASSERT_TRUE(pump_until(5000, [&callbacks] { return callbacks.messages.size() == 4; }));

  ASSERT_EQ(sides_[1].raw_messages.size(), 5u);
  ASSERT_EQ(sides_[1].raw_messages[1].ppid, XSCTP_PPID_STRING_EMPTY);
  ASSERT_EQ(sides_[1].raw_messages[2].ppid, XSCTP_PPID_BINARY_EMPTY);
  ASSERT_EQ(sides_[1].raw_messages[1].data.size(), 1u);
  ASSERT_EQ(sides_[1].raw_messages[2].data.size(), 1u);
  for (const ChannelMessage &message : callbacks.messages) {
    EXPECT_TRUE(message.data.empty());
  }
  EXPECT_EQ(callbacks.messages[0].type, xDataChannelMsgType_String);
  EXPECT_EQ(callbacks.messages[1].type, xDataChannelMsgType_Binary);
}

TEST_F(DataChannelLoopbackTest, UnifiedBufferedAccountingAndThresholdCrossing) {
  create_managers();
  xDataChannel local = create_channel(0, "buffer");
  ASSERT_NE(local, nullptr);
  ASSERT_TRUE(pump_until_channel_open(0));
  ASSERT_TRUE(pump_until(5000, [this] { return sides_[1].remote_channel != nullptr; }));
  ASSERT_TRUE(pump_until(5000, [this] {
    xDataChannel remote = sides_[1].remote_channel;
    return remote && xDataChannelGetState(remote) == xDataChannelState_Open;
  }));

  CallbackState    callbacks;
  xDataChannelConf conf;
  memset(&conf, 0, sizeof(conf));
  conf.on_buffered_amount_low = CallbackState::on_low;
  conf.ctx                    = &callbacks;
  xDataChannelSetCallbacks(local, &conf);
  xDataChannelSetBufferedAmountLowThreshold(local, 5);

  uint8_t bytes[10] = {0};
  ASSERT_EQ(xDataChannelSendString(local, reinterpret_cast<const char *>(bytes), 10), xErrno_Ok);
  EXPECT_EQ(xDataChannelGetBufferedAmount(local), 10u);
  ASSERT_EQ(xDataChannelSendBinary(local, bytes, 5), xErrno_Ok);
  EXPECT_EQ(xDataChannelGetBufferedAmount(local), 15u);
  ASSERT_TRUE(pump_until(5000, [&callbacks] { return callbacks.low_calls == 1; }));
  EXPECT_EQ(xDataChannelGetBufferedAmount(local), 0u);

  ASSERT_EQ(xDataChannelSendBinary(local, bytes, 3), xErrno_Ok);
  EXPECT_EQ(xDataChannelGetBufferedAmount(local), 3u);
  run_for(sides_[0].loop, 40);
  EXPECT_EQ(callbacks.low_calls, 1);

  ASSERT_EQ(xDataChannelSendString(local, reinterpret_cast<const char *>(bytes), 6), xErrno_Ok);
  EXPECT_EQ(xDataChannelGetBufferedAmount(local), 9u);
  ASSERT_TRUE(pump_until(5000, [&callbacks] { return callbacks.low_calls == 2; }));
  EXPECT_EQ(xDataChannelGetBufferedAmount(local), 0u);

  xDataChannelSendBinary(local, NULL, 0);
  EXPECT_EQ(xDataChannelGetBufferedAmount(local), 0u);
}

TEST_F(DataChannelLoopbackTest, BlockedChannelIsNotifiedOnDrain) {
  create_managers();
  xDataChannel flood = create_channel(0, "flood");
  xDataChannel quiet = create_channel(0, "quiet");
  ASSERT_NE(flood, nullptr);
  ASSERT_NE(quiet, nullptr);
  ASSERT_TRUE(pump_until_channel_open(0));
  ASSERT_TRUE(pump_until(5000, [this] { return sides_[1].remote_channels.size() == 2; }));

  CallbackState    quiet_callbacks;
  xDataChannelConf quiet_conf;
  memset(&quiet_conf, 0, sizeof(quiet_conf));
  quiet_conf.on_buffered_amount_low = CallbackState::on_low;
  quiet_conf.ctx                    = &quiet_callbacks;
  xDataChannelSetCallbacks(quiet, &quiet_conf);
  xDataChannelSetBufferedAmountLowThreshold(quiet, 0);

  const std::vector<uint8_t> payload(64 * 1024, 0x5a);
  xErrno                     err     = xErrno_Ok;
  bool                       blocked = false;
  for (int i = 0; i < 512; ++i) {
    err = xDataChannelSendBinary(flood, payload.data(), payload.size());
    if (err == xErrno_Again) {
      blocked = true;
      break;
    }
    ASSERT_EQ(err, xErrno_Ok);
  }
  ASSERT_TRUE(blocked) << "SCTP association did not apply backpressure";

  xErrno quiet_err = xDataChannelSendBinary(quiet, payload.data(), 1);
  ASSERT_EQ(quiet_err, xErrno_Again);
  EXPECT_EQ(xDataChannelGetBufferedAmount(quiet), 0u);

  ASSERT_TRUE(pump_until(15000, [&quiet_callbacks] { return quiet_callbacks.low_calls >= 1; }));
  EXPECT_EQ(quiet_callbacks.low_calls, 1);
  EXPECT_EQ(xDataChannelGetBufferedAmount(quiet), 0u);
}

TEST_F(DataChannelLoopbackTest, LowWaterCallbackCanCloseAnotherChannel) {
  create_managers();
  xDataChannel first  = create_channel(0, "first");
  xDataChannel second = create_channel(0, "second");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  ASSERT_TRUE(pump_until_channel_open(0));
  ASSERT_TRUE(pump_until(5000, [this] { return sides_[1].remote_channels.size() == 2; }));

  CallbackState callbacks;
  callbacks.mgr            = sides_[0].mgr;
  callbacks.other_to_close = second;
  xDataChannelConf conf;
  memset(&conf, 0, sizeof(conf));
  conf.on_buffered_amount_low = CallbackState::on_low;
  conf.ctx                    = &callbacks;
  xDataChannelSetCallbacks(first, &conf);
  xDataChannelSetBufferedAmountLowThreshold(first, 0);
  xDataChannelSetBufferedAmountLowThreshold(second, 0);

  uint8_t byte = 1;
  ASSERT_EQ(xDataChannelSendBinary(first, &byte, 1), xErrno_Ok);
  ASSERT_EQ(xDataChannelSendBinary(second, &byte, 1), xErrno_Ok);
  xDataChannelMgrOnBufferedAmountLow(sides_[0].mgr);
  EXPECT_EQ(callbacks.low_calls, 1);
  EXPECT_EQ(callbacks.last_low_channel, first);
  EXPECT_EQ(sides_[0].close_calls, 1);
  EXPECT_EQ(sides_[0].last_closed_channel, second);
  EXPECT_EQ(xDataChannelGetBufferedAmount(first), 0u);

  run_for(sides_[0].loop, 50);
  EXPECT_EQ(callbacks.low_calls, 1);
}

TEST_F(DataChannelLoopbackTest, OnBufferedAmountLowSurvivesReentrantClose) {
  create_managers();
  xDataChannel first  = create_channel(0, "first");
  xDataChannel second = create_channel(0, "second");
  xDataChannel third  = create_channel(0, "third");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  ASSERT_NE(third, nullptr);
  ASSERT_TRUE(pump_until_channel_open(0));
  ASSERT_TRUE(pump_until(5000, [this] { return sides_[1].remote_channels.size() == 3; }));

  CallbackState callbacks;
  callbacks.mgr            = sides_[0].mgr;
  callbacks.other_to_close = second;
  callbacks.side           = &sides_[0];
  xDataChannelConf conf;
  memset(&conf, 0, sizeof(conf));
  conf.on_buffered_amount_low = CallbackState::on_low;
  conf.ctx                    = &callbacks;
  xDataChannelSetCallbacks(first, &conf);
  xDataChannelSetBufferedAmountLowThreshold(first, 0);
  xDataChannelSetBufferedAmountLowThreshold(second, 0);
  xDataChannelSetBufferedAmountLowThreshold(third, 0);

  const uint8_t byte = 7;
  ASSERT_EQ(xDataChannelSendBinary(first, &byte, 1), xErrno_Ok);
  ASSERT_EQ(xDataChannelSendBinary(second, &byte, 1), xErrno_Ok);
  ASSERT_EQ(xDataChannelSendBinary(third, &byte, 1), xErrno_Ok);
  xDataChannelMgrOnBufferedAmountLow(sides_[0].mgr);
  EXPECT_EQ(callbacks.low_calls, 1);
  EXPECT_EQ(sides_[0].close_calls, 1);
  ASSERT_TRUE(pump_until(
    5000, [this] { return sides_[0].low_calls >= 1 && sides_[1].remote_channels.size() == 3; }));
  EXPECT_GE(sides_[0].low_calls, 1);
  EXPECT_EQ(xDataChannelGetBufferedAmount(first), 0u);
  EXPECT_EQ(xDataChannelGetBufferedAmount(third), 0u);
}

TEST_F(DataChannelLoopbackTest, CloseDeduplicatesAndPreservesHandleDuringCallback) {
  create_managers();
  xDataChannel local = create_channel(0, "close");
  ASSERT_NE(local, nullptr);
  ASSERT_TRUE(pump_until_channel_open(0));
  ASSERT_TRUE(pump_until(5000, [this] { return sides_[1].remote_channel != nullptr; }));

  EXPECT_EQ(xDataChannelGetStreamId(local), 0u);
  EXPECT_STREQ(xDataChannelGetLabel(local), "close");
  xDataChannelClose(local);
  xDataChannelClose(local);
  EXPECT_EQ(xDataChannelGetState(local), xDataChannelState_Closing);

  ASSERT_TRUE(
    pump_until(5000, [this] { return sides_[0].close_calls == 1 && sides_[1].close_calls == 1; }));
  EXPECT_EQ(sides_[0].state_during_close, xDataChannelState_Closed);
  EXPECT_EQ(sides_[1].state_during_close, xDataChannelState_Closed);
  EXPECT_EQ(sides_[0].stream_during_close, 0u);
  EXPECT_STREQ(sides_[0].label_during_close.c_str(), "close");
  EXPECT_EQ(sides_[0].last_close_ctx, &sides_[0]);
  EXPECT_EQ(sides_[1].last_close_ctx, &sides_[1]);
}

TEST_F(DataChannelLoopbackTest, RemoteCloseDoesNotResetPeerAndNotifiesOnce) {
  create_managers();
  xDataChannel local = create_channel(0, "remote-close");
  ASSERT_NE(local, nullptr);
  ASSERT_TRUE(pump_until_channel_open(0));
  ASSERT_TRUE(pump_until(5000, [this] { return sides_[1].remote_channel != nullptr; }));

  xDataChannel remote    = sides_[1].remote_channel;
  uint16_t     stream_id = xDataChannelGetStreamId(remote);
  xDataChannelMgrOnStreamClose(sides_[1].mgr, stream_id);
  xDataChannelMgrOnStreamClose(sides_[1].mgr, stream_id);
  EXPECT_EQ(sides_[1].close_calls, 1);
  EXPECT_EQ(xDataChannelGetState(local), xDataChannelState_Open);
  EXPECT_EQ(sides_[0].close_calls, 0);
}

TEST_F(DataChannelLoopbackTest, RemoteOpenCallbackCanCloseChannelSafely) {
  create_managers();
  CloseInRemoteOpen remote_hook;
  xDataChannelMgrDestroy(sides_[1].mgr);
  xDataChannelMgrConf conf;
  memset(&conf, 0, sizeof(conf));
  conf.sctp           = sides_[1].sctp;
  conf.on_remote_open = CloseInRemoteOpen::on_remote_open;
  conf.on_open        = CloseInRemoteOpen::on_open;
  conf.ctx            = &remote_hook;
  sides_[1].mgr       = xDataChannelMgrCreate(&conf);
  ASSERT_NE(sides_[1].mgr, nullptr);
  xDataChannelMgrSetRole(sides_[1].mgr, false);
  remote_hook.mgr = sides_[1].mgr;

  xDataChannelConf local_conf;
  memset(&local_conf, 0, sizeof(local_conf));
  strncpy(local_conf.label, "close-in-remote-open", sizeof(local_conf.label) - 1);
  local_conf.ordered = true;
  xDataChannel local = xDataChannelCreate(sides_[0].mgr, &local_conf);
  ASSERT_NE(local, nullptr);

  ASSERT_TRUE(pump_until(5000, [&remote_hook] { return remote_hook.channel != nullptr; }));
  EXPECT_EQ(xDataChannelGetState(local), xDataChannelState_Open);
  run_for(sides_[0].loop, 50);
  EXPECT_EQ(xDataChannelGetState(local), xDataChannelState_Open);
}

TEST_F(DataChannelLoopbackTest, RemoteOpenCanReleaseManagerBeforeDefaultOpen) {
  create_managers();
  xDataChannelMgrDestroy(sides_[1].mgr);
  xDataChannelMgrConf conf = {};
  conf.sctp                = sides_[1].sctp;
  conf.ctx                 = &sides_[1].mgr;
  conf.on_remote_open      = [](xDataChannelMgr mgr, xDataChannel, void *arg) {
    *static_cast<xDataChannelMgr *>(arg) = nullptr;
    xDataChannelMgrDestroy(mgr);
  };
  conf.on_open  = [](xDataChannel, void *) { ADD_FAILURE() << "Manager was released"; };
  sides_[1].mgr = xDataChannelMgrCreate(&conf);
  ASSERT_TRUE(sides_[1].mgr);
  xDataChannelMgrSetRole(sides_[1].mgr, false);
  ASSERT_TRUE(create_channel(0, "release"));
  ASSERT_TRUE(pump_until(5000, [this] { return !sides_[1].mgr; }));
}

TEST_F(DataChannelLoopbackTest, LowWaterCallbackCanReleaseManagerWithMoreChannelsPending) {
  create_managers();
  auto first  = create_channel(0, "first");
  auto second = create_channel(0, "second");
  ASSERT_TRUE(first && second);
  ASSERT_TRUE(pump_until(5000, [=] {
    return xDataChannelGetState(first) == xDataChannelState_Open &&
           xDataChannelGetState(second) == xDataChannelState_Open;
  }));
  xDataChannelConf callbacks       = {};
  callbacks.ctx                    = &sides_[0].mgr;
  callbacks.on_buffered_amount_low = [](xDataChannel, void *arg) {
    auto &mgr = *static_cast<xDataChannelMgr *>(arg);
    ASSERT_TRUE(mgr);
    xDataChannelMgrDestroy(mgr);
    mgr = nullptr;
  };
  for (auto channel : {first, second}) {
    xDataChannelSetCallbacks(channel, &callbacks);
    ASSERT_EQ(xDataChannelSendString(channel, "x", 1), xErrno_Ok);
  }
  xDataChannelMgrOnBufferedAmountLow(sides_[0].mgr);
  EXPECT_EQ(sides_[0].mgr, nullptr);
}
