/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * turn_test.cpp - Unit tests for TURN client and ChannelData
 */

#include "ice_private.h"
#include "stun_attr.h"
#include "stun_msg.h"
#include "turn_channel.h"
#include "turn_client.h"

#include <arpa/inet.h>

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <x/base/test_helper.h>
#include <x/crypto/md5.h>

/* ───────────────────── ChannelData Tests ───────────────────── */

TEST(TurnChannelTest, EncodeDecodeRoundTrip) {
  uint8_t data[] = {0x01, 0x02, 0x03, 0x04, 0x05};
  uint8_t buf[64];

  int encoded = xTurnChannelDataEncode(0x4001, data, 5, buf, sizeof(buf));
  ASSERT_GT(encoded, 0);
  /* 4 header + 5 data + 3 padding = 12 */
  EXPECT_EQ(encoded, 12);

  uint16_t       channel;
  const uint8_t *out_data;
  uint16_t       out_len;
  ASSERT_EQ(xTurnChannelDataDecode(buf, encoded, &channel, &out_data, &out_len), xErrno_Ok);
  EXPECT_EQ(channel, 0x4001);
  EXPECT_EQ(out_len, 5);
  EXPECT_EQ(memcmp(out_data, data, 5), 0);
}

TEST(TurnChannelTest, DecodeInvalidChannel) {
  uint8_t        buf[8] = {0x00, 0x01, 0x00, 0x01, 0xAA, 0, 0, 0};
  uint16_t       channel;
  const uint8_t *data;
  uint16_t       data_len;
  /* Channel 0x0001 is not in valid range */
  EXPECT_NE(xTurnChannelDataDecode(buf, sizeof(buf), &channel, &data, &data_len), xErrno_Ok);
}

TEST(TurnChannelTest, DecodeTooShort) {
  uint8_t        buf[2] = {0x40, 0x01};
  uint16_t       channel;
  const uint8_t *data;
  uint16_t       data_len;
  EXPECT_NE(xTurnChannelDataDecode(buf, sizeof(buf), &channel, &data, &data_len), xErrno_Ok);
}

TEST(TurnChannelTest, IsChannelData) {
  EXPECT_TRUE(xTurnIsChannelData(0x40));
  EXPECT_TRUE(xTurnIsChannelData(0x7F));
  EXPECT_FALSE(xTurnIsChannelData(0x00));
  EXPECT_FALSE(xTurnIsChannelData(0x80));
  EXPECT_FALSE(xTurnIsChannelData(0x3F));
}

TEST(TurnChannelTest, EncodeBufferTooSmall) {
  uint8_t data[10] = {};
  uint8_t buf[8]; /* Too small for 4 + 12 */
  int     encoded = xTurnChannelDataEncode(0x4001, data, 10, buf, sizeof(buf));
  EXPECT_EQ(encoded, -1);
}

/* ───────────────────── TURN Client Tests ───────────────────── */

struct TurnSendRecord {
  uint8_t                 data[XSTUN_MAX_MSG_SIZE];
  size_t                  len;
  struct sockaddr_storage dest;
  int                     call_count;
};

static TurnSendRecord              g_turn_send;
static std::vector<TurnSendRecord> g_turn_sends;
static bool                        g_turn_send_fail;
static int                         g_turn_send_attempts;

static xErrno turn_mock_send(const uint8_t *data, size_t len, const struct sockaddr *addr,
                             void *arg) {
  (void)arg;
  if (len > sizeof(g_turn_send.data)) return xErrno_NoMemory;
  g_turn_send_attempts++;
  if (g_turn_send_fail) return xErrno_SysError;
  memcpy(g_turn_send.data, data, len);
  g_turn_send.len = len;
  memset(&g_turn_send.dest, 0, sizeof(g_turn_send.dest));
  memcpy(&g_turn_send.dest, addr,
         addr->sa_family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in));
  g_turn_send.call_count++;

  TurnSendRecord record = g_turn_send;
  g_turn_sends.push_back(record);
  return xErrno_Ok;
}

struct TurnAllocResult {
  bool     allocated;
  bool     failed;
  int      failed_count;
  uint32_t lifetime;
};

static TurnAllocResult g_alloc_result;

static void turn_on_allocated(const struct sockaddr *relayed_addr,
                              const struct sockaddr *mapped_addr, uint32_t lifetime, void *arg) {
  (void)relayed_addr;
  (void)mapped_addr;
  (void)arg;
  g_alloc_result.allocated = true;
  g_alloc_result.lifetime  = lifetime;
}

static void turn_on_failed(xErrno err, void *arg) {
  (void)err;
  (void)arg;
  g_alloc_result.failed = true;
  g_alloc_result.failed_count++;
}

struct TurnReply {
  uint8_t data[XSTUN_MAX_MSG_SIZE];
};

static TurnReply make_turn_response(const xStunMsg &request, xStunMsgType response_type) {
  TurnReply reply{};
  xStunMsg  msg;
  xStunMsgInit(&msg, response_type, request.txn_id);
  EXPECT_GT(xStunMsgEncode(&msg, reply.data, sizeof(reply.data)), 0);
  return reply;
}

static TurnReply make_error_reply(const xStunMsg &request, xStunMsgType response_type, int code,
                                  const char *realm, const char *nonce) {
  TurnReply       reply = make_turn_response(request, response_type);
  xStunAttrWriter writer;
  xStunAttrWriterInit(&writer, reply.data + XSTUN_HEADER_SIZE,
                      sizeof(reply.data) - XSTUN_HEADER_SIZE);
  EXPECT_EQ(xStunAttrWriteErrorCode(&writer, code, code == 438 ? "Stale Nonce" : "Error"),
            xErrno_Ok);
  if (realm) {
    EXPECT_EQ(xStunAttrWriteRealm(&writer, realm), xErrno_Ok);
    if (nonce) EXPECT_EQ(xStunAttrWriteNonce(&writer, nonce), xErrno_Ok);
  }
  xWriteU16BE(reply.data + 2, static_cast<uint16_t>(writer.pos));
  return reply;
}

class TurnClientTest : public ::testing::Test {
protected:
  xEventLoop         loop;
  xTurnClient        client;
  struct sockaddr_in server;

  void SetUp() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);

    memset(&server, 0, sizeof(server));
    server.sin_family = AF_INET;
    server.sin_port   = htons(3478);
    inet_pton(AF_INET, "198.51.100.1", &server.sin_addr);

    xTurnConfig config;
    memset(&config, 0, sizeof(config));
    memcpy(&config.server, &server, sizeof(server));
    strncpy(config.username, "testuser", sizeof(config.username) - 1);
    strncpy(config.password, "testpass", sizeof(config.password) - 1);
    config.send_fn      = turn_mock_send;
    config.send_arg     = NULL;
    config.on_allocated = turn_on_allocated;
    config.on_failed    = turn_on_failed;
    config.ctx          = NULL;

    xTurnClientInit(&client, &config);

    memset(&g_turn_send, 0, sizeof(g_turn_send));
    memset(&g_alloc_result, 0, sizeof(g_alloc_result));
    g_turn_sends.clear();
    g_turn_send_fail     = false;
    g_turn_send_attempts = 0;
  }

  void TearDown() override {
    xTurnClientDestroy(&client);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
  }

  void Deliver(const TurnReply &reply) {
    // Decoded attributes borrow the wire bytes. Decode after any copies of the reply.
    const size_t len = XSTUN_HEADER_SIZE + xReadU16BE(reply.data + 2);
    ASSERT_LE(len, sizeof(reply.data));
    xStunMsg msg;
    ASSERT_EQ(xStunMsgDecode(&msg, reply.data, len), xErrno_Ok);
    xTurnClientOnMessage(&client, &msg, reply.data, len,
                         reinterpret_cast<struct sockaddr *>(&server));
  }

  static xStunMsg Request(size_t index) {
    xStunMsg msg = {};
    if (index >= g_turn_sends.size()) {
      ADD_FAILURE() << "Missing request " << index;
      return msg;
    }
    EXPECT_EQ(xStunMsgDecode(&msg, g_turn_sends[index].data, g_turn_sends[index].len), xErrno_Ok);
    return msg;
  }

  void RejectNonce(size_t index, xStunMsgType type, const char *nonce) {
    Deliver(make_error_reply(Request(index), type, 438, "example.org", nonce));
  }

  void Permit(const struct sockaddr_in &peer) {
    ASSERT_EQ(
      xTurnClientCreatePermission(&client, reinterpret_cast<const struct sockaddr *>(&peer)),
      xErrno_Ok);
  }

  void CompleteAllocation(uint32_t lifetime = 600) {
    ASSERT_EQ(xTurnClientAllocate(&client), xErrno_Ok);
    xStunMsg request;
    ASSERT_EQ(xStunMsgDecode(&request, g_turn_send.data, g_turn_send.len), xErrno_Ok);

    TurnReply       reply = make_turn_response(request, xStunMsgType_AllocateResponse);
    xStunAttrWriter writer;
    xStunAttrWriterInit(&writer, reply.data + XSTUN_HEADER_SIZE,
                        sizeof(reply.data) - XSTUN_HEADER_SIZE);
    struct sockaddr_in relay;
    memset(&relay, 0, sizeof(relay));
    relay.sin_family = AF_INET;
    relay.sin_port   = htons(49152);
    inet_pton(AF_INET, "198.51.100.1", &relay.sin_addr);
    ASSERT_EQ(xStunAttrWriteXorMappedAddress(&writer, reinterpret_cast<struct sockaddr *>(&relay),
                                             request.txn_id),
              xErrno_Ok);
    xWriteU16BE(reply.data + XSTUN_HEADER_SIZE,
                static_cast<uint16_t>(xStunAttrType_XorRelayedAddress));
    ASSERT_EQ(xStunAttrWriteLifetime(&writer, lifetime), xErrno_Ok);
    xWriteU16BE(reply.data + 2, static_cast<uint16_t>(writer.pos));
    Deliver(reply);
    ASSERT_EQ(client.state, xTurnState_Allocated);
    g_turn_sends.clear();
    g_turn_send.call_count = 0;
    g_turn_send_attempts   = 0;
  }

  static bool HasNonce(const xStunMsg &msg, const char *expected) {
    xStunAttrIter iter;
    xStunAttrIterInit(&iter, &msg);
    xStunAttr attr;
    while (xStunAttrIterNext(&iter, &attr)) {
      if (attr.type != xStunAttrType_Nonce) continue;
      std::string nonce(reinterpret_cast<const char *>(attr.value), attr.length);
      return nonce == expected;
    }
    return false;
  }

  void Authenticate() {
    client.realm[0] = '\0';
    client.nonce[0] = '\0';
    strncpy(client.realm, "example.org", sizeof(client.realm) - 1);
    strncpy(client.nonce, "initial-nonce", sizeof(client.nonce) - 1);
    client.has_credentials = true;
  }

  static struct sockaddr_in MakePeer(const char *ip, uint16_t port = 5000) {
    struct sockaddr_in peer;
    memset(&peer, 0, sizeof(peer));
    peer.sin_family = AF_INET;
    peer.sin_port   = htons(port);
    inet_pton(AF_INET, ip, &peer.sin_addr);
    return peer;
  }

  static size_t CountPeer(const struct sockaddr_in &peer) {
    size_t count = 0;
    for (size_t i = 0; i < g_turn_sends.size(); ++i) {
      if (RequestMatches(i, xStunMsgType_CreatePermissionRequest, peer)) ++count;
    }
    return count;
  }

  static bool RequestMatches(size_t index, xStunMsgType type, const struct sockaddr_in &peer,
                             const char *expected_nonce = nullptr) {
    if (index >= g_turn_sends.size()) return false;
    const TurnSendRecord &record = g_turn_sends[index];
    xStunMsg              msg;
    if (xStunMsgDecode(&msg, record.data, record.len) != xErrno_Ok) return false;
    if (msg.type != type) return false;
    if (expected_nonce && !HasNonce(msg, expected_nonce)) return false;

    xStunAttrIter iter;
    xStunAttrIterInit(&iter, &msg);
    xStunAttr attr;
    while (xStunAttrIterNext(&iter, &attr)) {
      if (attr.type != xStunAttrType_XorPeerAddress) continue;
      struct sockaddr_storage decoded;
      if (xStunAttrDecodeXorMappedAddress(&attr, msg.txn_id, &decoded) != xErrno_Ok) {
        return false;
      }
      const struct sockaddr_in *stored = reinterpret_cast<const struct sockaddr_in *>(&decoded);
      return stored->sin_family == peer.sin_family &&
             stored->sin_addr.s_addr == peer.sin_addr.s_addr;
    }
    return false;
  }
};

TEST_F(TurnClientTest, AllocateSendsRequest) {
  xErrno err = xTurnClientAllocate(&client);
  ASSERT_EQ(err, xErrno_Ok);
  EXPECT_EQ(g_turn_send.call_count, 1);
  EXPECT_TRUE(xStunMsgIsStun(g_turn_send.data, g_turn_send.len));

  /* Verify it's an Allocate Request */
  xStunMsg msg;
  ASSERT_EQ(xStunMsgDecode(&msg, g_turn_send.data, g_turn_send.len), xErrno_Ok);
  EXPECT_EQ(msg.type, xStunMsgType_AllocateRequest);

  /* Verify REQUESTED-TRANSPORT attribute */
  xStunAttrIter iter;
  xStunAttrIterInit(&iter, &msg);
  xStunAttr attr;
  bool      found_transport = false;
  while (xStunAttrIterNext(&iter, &attr)) {
    if (attr.type == xStunAttrType_RequestedTransport) {
      EXPECT_EQ(xReadU32BE(attr.value), XTURN_TRANSPORT_UDP);
      found_transport = true;
    }
  }
  EXPECT_TRUE(found_transport);
}

TEST_F(TurnClientTest, AllocateDoubleCallFails) {
  ASSERT_EQ(xTurnClientAllocate(&client), xErrno_Ok);
  EXPECT_NE(xTurnClientAllocate(&client), xErrno_Ok);
}

TEST_F(TurnClientTest, ChannelDataSendViaChannel) {
  /* Manually set state to Allocated */
  client.state = xTurnState_Allocated;

  struct sockaddr_in peer;
  memset(&peer, 0, sizeof(peer));
  peer.sin_family = AF_INET;
  peer.sin_port   = htons(5000);
  inet_pton(AF_INET, "10.0.0.1", &peer.sin_addr);

  /* Bind a channel */
  int ch = xTurnClientChannelBind(&client, reinterpret_cast<struct sockaddr *>(&peer));
  ASSERT_GE(ch, XTURN_CHANNEL_MIN);
  ASSERT_LE(ch, XTURN_CHANNEL_MAX);

  /* Reset send counter */
  g_turn_send.call_count = 0;

  /* Send data — should use ChannelData */
  uint8_t data[] = {0xDE, 0xAD, 0xBE, 0xEF};
  xErrno  err =
    xTurnClientSendData(&client, reinterpret_cast<struct sockaddr *>(&peer), data, sizeof(data));
  ASSERT_EQ(err, xErrno_Ok);
  EXPECT_EQ(g_turn_send.call_count, 1);

  /* Verify it's ChannelData (first byte in 0x40-0x7F range) */
  EXPECT_TRUE(xTurnIsChannelData(g_turn_send.data[0]));
}

TEST_F(TurnClientTest, SendDataFallbackToIndication) {
  client.state = xTurnState_Allocated;

  struct sockaddr_in peer;
  memset(&peer, 0, sizeof(peer));
  peer.sin_family = AF_INET;
  peer.sin_port   = htons(5000);
  inet_pton(AF_INET, "10.0.0.1", &peer.sin_addr);

  /* No channel bound — should use Send Indication */
  uint8_t data[] = {0x01, 0x02, 0x03};
  xErrno  err =
    xTurnClientSendData(&client, reinterpret_cast<struct sockaddr *>(&peer), data, sizeof(data));
  ASSERT_EQ(err, xErrno_Ok);

  /* Verify it's a STUN message (Send Indication) with a real transaction ID. */
  EXPECT_TRUE(xStunMsgIsStun(g_turn_send.data, g_turn_send.len));
  xStunMsg msg;
  ASSERT_EQ(xStunMsgDecode(&msg, g_turn_send.data, g_turn_send.len), xErrno_Ok);
  EXPECT_EQ(msg.type, xStunMsgType_SendIndication);
  const uint8_t zero_txn_id[XSTUN_TXN_ID_SIZE] = {};
  EXPECT_NE(memcmp(msg.txn_id, zero_txn_id, XSTUN_TXN_ID_SIZE), 0);
  EXPECT_EQ(client.txn_mgr.count, 0);
  EXPECT_EQ(g_turn_sends.size(), 1u);

  xStunAttrIter iter;
  xStunAttrIterInit(&iter, &msg);
  xStunAttr attr;
  bool      got_peer = false;
  bool      got_data = false;
  while (xStunAttrIterNext(&iter, &attr)) {
    if (attr.type == xStunAttrType_XorPeerAddress) {
      struct sockaddr_storage decoded;
      ASSERT_EQ(xStunAttrDecodeXorMappedAddress(&attr, msg.txn_id, &decoded), xErrno_Ok);
      const auto *stored = reinterpret_cast<const struct sockaddr_in *>(&decoded);
      EXPECT_EQ(stored->sin_family, peer.sin_family);
      EXPECT_EQ(stored->sin_port, peer.sin_port);
      EXPECT_EQ(stored->sin_addr.s_addr, peer.sin_addr.s_addr);
      got_peer = true;
    } else if (attr.type == xStunAttrType_Data) {
      EXPECT_EQ(attr.length, sizeof(data));
      EXPECT_EQ(memcmp(attr.value, data, sizeof(data)), 0);
      got_data = true;
    }
  }
  EXPECT_TRUE(got_peer);
  EXPECT_TRUE(got_data);
}

TEST_F(TurnClientTest, SendDataIndicationErrorsDoNotSendOrCreateTransaction) {
  client.state              = xTurnState_Allocated;
  struct sockaddr_in   peer = MakePeer("10.0.0.1");
  std::vector<uint8_t> max_data(XSTUN_MAX_MSG_SIZE, 0x5A);

  /* The attributes do not fit the STUN buffer, so encoding must be rejected
   * before calling send_fn or creating any transaction. */
  EXPECT_EQ(xTurnClientSendData(&client, reinterpret_cast<struct sockaddr *>(&peer),
                                max_data.data(), max_data.size()),
            xErrno_NoMemory);
  EXPECT_EQ(g_turn_send_attempts, 0);
  EXPECT_EQ(g_turn_sends.size(), 0u);
  EXPECT_EQ(client.txn_mgr.count, 0);

  /* Indications are sent directly; send_fn errors are returned as-is. */
  g_turn_send_fail     = true;
  const uint8_t data[] = {0x01};
  EXPECT_EQ(
    xTurnClientSendData(&client, reinterpret_cast<struct sockaddr *>(&peer), data, sizeof(data)),
    xErrno_SysError);
  EXPECT_EQ(g_turn_send_attempts, 1);
  EXPECT_EQ(g_turn_sends.size(), 0u);
  EXPECT_EQ(client.txn_mgr.count, 0);
}

TEST_F(TurnClientTest, AllocateWith401ThenRetryWithCredentials) {
  /*
   * Simulate the 401 Unauthorized flow:
   * 1. Client sends Allocate without credentials
   * 2. Server responds with 401 + realm + nonce
   * 3. Client retries with credentials (MESSAGE-INTEGRITY)
   */
  ASSERT_EQ(xTurnClientAllocate(&client), xErrno_Ok);
  EXPECT_EQ(g_turn_send.call_count, 1);

  /* Decode the first request to get txn_id */
  xStunMsg req1;
  ASSERT_EQ(xStunMsgDecode(&req1, g_turn_send.data, g_turn_send.len), xErrno_Ok);

  /* Build a 401 error response */
  uint8_t  resp_buf[512];
  xStunMsg resp;
  xStunMsgInit(&resp, xStunMsgType_AllocateErrorResponse, req1.txn_id);
  xStunMsgEncode(&resp, resp_buf, sizeof(resp_buf));

  xStunAttrWriter w;
  xStunAttrWriterInit(&w, resp_buf + XSTUN_HEADER_SIZE, sizeof(resp_buf) - XSTUN_HEADER_SIZE);
  xStunAttrWriteErrorCode(&w, 401, "Unauthorized");
  xStunAttrWriteRealm(&w, "example.org");
  xStunAttrWriteNonce(&w, "testnonce123");
  xWriteU16BE(resp_buf + 2, static_cast<uint16_t>(w.pos));
  size_t resp_len = XSTUN_HEADER_SIZE + w.pos;

  /* Feed the 401 response to the client */
  xStunMsg resp_decoded;
  ASSERT_EQ(xStunMsgDecode(&resp_decoded, resp_buf, resp_len), xErrno_Ok);
  xTurnClientOnMessage(&client, &resp_decoded, resp_buf, resp_len,
                       reinterpret_cast<struct sockaddr *>(&server));

  /* Client should have retried with credentials */
  EXPECT_EQ(g_turn_send.call_count, 2);

  /* Verify the retry has USERNAME, REALM, NONCE, MESSAGE-INTEGRITY */
  xStunMsg req2;
  ASSERT_EQ(xStunMsgDecode(&req2, g_turn_send.data, g_turn_send.len), xErrno_Ok);
  EXPECT_EQ(req2.type, xStunMsgType_AllocateRequest);

  xStunAttrIter iter;
  xStunAttrIterInit(&iter, &req2);
  xStunAttr attr;
  bool      has_username = false, has_realm = false;
  bool      has_nonce = false, has_integrity = false;
  while (xStunAttrIterNext(&iter, &attr)) {
    if (attr.type == xStunAttrType_Username) has_username = true;
    if (attr.type == xStunAttrType_Realm) has_realm = true;
    if (attr.type == xStunAttrType_Nonce) has_nonce = true;
    if (attr.type == xStunAttrType_MessageIntegrity) has_integrity = true;
  }
  EXPECT_TRUE(has_username);
  EXPECT_TRUE(has_realm);
  EXPECT_TRUE(has_nonce);
  EXPECT_TRUE(has_integrity);

  /* Verify realm and nonce were stored */
  EXPECT_STREQ(client.realm, "example.org");
  EXPECT_STREQ(client.nonce, "testnonce123");
  EXPECT_TRUE(client.has_credentials);
}

TEST_F(TurnClientTest, RefreshTimerScheduledOnAllocateSuccess) {
  /*
   * Simulate a successful Allocate response and verify
   * that the refresh timer is scheduled.
   */
  ASSERT_EQ(xTurnClientAllocate(&client), xErrno_Ok);

  /* Decode request for txn_id */
  xStunMsg req;
  ASSERT_EQ(xStunMsgDecode(&req, g_turn_send.data, g_turn_send.len), xErrno_Ok);

  /* Build a success response with RELAYED-ADDRESS and LIFETIME */
  uint8_t  resp_buf[512];
  xStunMsg resp;
  xStunMsgInit(&resp, xStunMsgType_AllocateResponse, req.txn_id);
  xStunMsgEncode(&resp, resp_buf, sizeof(resp_buf));

  xStunAttrWriter w;
  xStunAttrWriterInit(&w, resp_buf + XSTUN_HEADER_SIZE, sizeof(resp_buf) - XSTUN_HEADER_SIZE);

  /* XOR-RELAYED-ADDRESS */
  struct sockaddr_in relay;
  memset(&relay, 0, sizeof(relay));
  relay.sin_family = AF_INET;
  relay.sin_port   = htons(49152);
  inet_pton(AF_INET, "198.51.100.1", &relay.sin_addr);
  xStunAttrWriteXorMappedAddress(&w, reinterpret_cast<struct sockaddr *>(&relay), req.txn_id);
  /* Patch the type to XOR-RELAYED-ADDRESS (0x0016) */
  uint8_t *attr_start = resp_buf + XSTUN_HEADER_SIZE;
  xWriteU16BE(attr_start, static_cast<uint16_t>(xStunAttrType_XorRelayedAddress));

  /* LIFETIME = 600 seconds */
  xStunAttrWriteLifetime(&w, 600);

  xWriteU16BE(resp_buf + 2, static_cast<uint16_t>(w.pos));
  size_t resp_len = XSTUN_HEADER_SIZE + w.pos;

  /* Feed the success response */
  xStunMsg resp_decoded;
  ASSERT_EQ(xStunMsgDecode(&resp_decoded, resp_buf, resp_len), xErrno_Ok);
  xTurnClientOnMessage(&client, &resp_decoded, resp_buf, resp_len,
                       reinterpret_cast<struct sockaddr *>(&server));

  /* Verify allocation succeeded */
  EXPECT_TRUE(g_alloc_result.allocated);
  EXPECT_EQ(g_alloc_result.lifetime, 600u);
  EXPECT_EQ(client.state, xTurnState_Allocated);
  EXPECT_EQ(client.lifetime, 600u);

  /* Verify refresh timer was scheduled */
  EXPECT_NE(client.refresh_timer, nullptr);
}

TEST_F(TurnClientTest, StaleNonceRetriesEachPermissionOnceUntilItsNextRenewal) {
  CompleteAllocation();
  Authenticate();
  client.permission_refresh_ms = 100;
  const auto first             = MakePeer("10.0.0.1");
  const auto second            = MakePeer("10.0.0.2");
  Permit(first);
  Permit(second);
  EXPECT_TRUE(RequestMatches(0, xStunMsgType_CreatePermissionRequest, first, "initial-nonce"));
  EXPECT_TRUE(RequestMatches(1, xStunMsgType_CreatePermissionRequest, second, "initial-nonce"));

  RejectNonce(0, xStunMsgType_CreatePermissionErrorResponse, "nonce-1");
  RejectNonce(1, xStunMsgType_CreatePermissionErrorResponse, "nonce-1");
  ASSERT_EQ(g_turn_sends.size(), 4u);
  EXPECT_TRUE(RequestMatches(2, xStunMsgType_CreatePermissionRequest, first, "nonce-1"));
  EXPECT_TRUE(RequestMatches(3, xStunMsgType_CreatePermissionRequest, second, "nonce-1"));

  /* Another rejection waits for the timer instead of starting a send loop. */
  RejectNonce(2, xStunMsgType_CreatePermissionErrorResponse, "nonce-2");
  Deliver(make_turn_response(Request(3), xStunMsgType_CreatePermissionResponse));
  EXPECT_EQ(g_turn_sends.size(), 4u);
  EXPECT_EQ(client.state, xTurnState_Allocated);

  /* Unanswered renewals keep one transaction in flight per permission. The
   * two timers may fire in either order. */
  run_for(loop, 350);
  ASSERT_EQ(g_turn_sends.size(), 6u);
  EXPECT_EQ(CountPeer(first), 3u);
  EXPECT_EQ(CountPeer(second), 3u);
  EXPECT_TRUE(HasNonce(Request(4), "nonce-2"));

  /* The renewal has its own retry. */
  RejectNonce(4, xStunMsgType_CreatePermissionErrorResponse, "nonce-3");
  ASSERT_EQ(g_turn_sends.size(), 7u);
  EXPECT_TRUE(HasNonce(Request(6), "nonce-3"));
  EXPECT_EQ(g_alloc_result.failed_count, 0);
}

TEST_F(TurnClientTest, AddingPeersKeepsTheFirstRenewalDeadline) {
  CompleteAllocation();
  client.permission_refresh_ms = 300;
  const auto first             = MakePeer("10.0.0.1");
  Permit(first);
  Deliver(make_turn_response(Request(0), xStunMsgType_CreatePermissionResponse));

  /* A shared timer restarted by each addition would not fire before 500 ms. */
  run_for(loop, 200);
  Permit(MakePeer("10.0.0.2"));
  run_for(loop, 200);
  EXPECT_GE(CountPeer(first), 2u);
}

TEST_F(TurnClientTest, PortsOfOneAddressShareAPermission) {
  CompleteAllocation();
  Permit(MakePeer("10.0.0.1", 5000));
  Permit(MakePeer("10.0.0.1", 6000));
  EXPECT_EQ(client.permission_count, 1);
  EXPECT_EQ(g_turn_sends.size(), 1u);
}

TEST_F(TurnClientTest, RefreshRetriesAStaleNonceOnce) {
  CompleteAllocation(1);
  Authenticate();
  client.permission_refresh_ms = 1200;
  Permit(MakePeer("10.0.0.1"));
  Deliver(make_turn_response(Request(0), xStunMsgType_CreatePermissionResponse));
  g_turn_sends.clear();
  run_for(loop, 900); // Refresh runs at 80% of the one second lifetime.
  ASSERT_EQ(g_turn_sends.size(), 1u);
  EXPECT_EQ(Request(0).type, xStunMsgType_RefreshRequest);

  RejectNonce(0, xStunMsgType_RefreshErrorResponse, "nonce-1");
  ASSERT_EQ(g_turn_sends.size(), 2u);
  EXPECT_TRUE(HasNonce(Request(1), "nonce-1"));
  RejectNonce(1, xStunMsgType_RefreshErrorResponse, "nonce-2");
  EXPECT_EQ(client.state, xTurnState_Failed);
  EXPECT_EQ(g_alloc_result.failed_count, 1);
  EXPECT_EQ(client.txn_mgr.count, 0);

  /* Losing the allocation also ends its permission renewals. */
  run_for(loop, 500);
  EXPECT_EQ(g_turn_sends.size(), 2u);
}

TEST_F(TurnClientTest, PermissionSubmissionFailureCanRetryWithoutDanglingTimer) {
  CompleteAllocation();
  Authenticate();
  client.permission_refresh_ms = 50;
  const auto peer              = MakePeer("10.0.0.1");

  g_turn_send_fail = true;
  EXPECT_EQ(xTurnClientCreatePermission(&client, reinterpret_cast<const struct sockaddr *>(&peer)),
            xErrno_SysError);
  EXPECT_EQ(g_turn_sends.size(), 0u);
  EXPECT_EQ(client.permission_count, 0);
  EXPECT_EQ(client.txn_mgr.count, 0);
  EXPECT_EQ(client.permissions[0].timer, nullptr);
  EXPECT_FALSE(client.permissions[0].pending);

  /* The rejected attempt must not leave a timer that later renews the slot. */
  run_for(loop, 120);
  EXPECT_EQ(g_turn_sends.size(), 0u);

  g_turn_send_fail = false;
  ASSERT_EQ(xTurnClientCreatePermission(&client, reinterpret_cast<const struct sockaddr *>(&peer)),
            xErrno_Ok);
  EXPECT_EQ(client.permission_count, 1);
  EXPECT_NE(client.permissions[0].timer, nullptr);
  EXPECT_TRUE(client.permissions[0].pending);
  ASSERT_EQ(g_turn_sends.size(), 1u);
  Deliver(make_turn_response(Request(0), xStunMsgType_CreatePermissionResponse));

  /* The retried slot owns a working renewal timer. */
  run_for(loop, 100);
  EXPECT_GE(g_turn_sends.size(), 2u);
  EXPECT_EQ(client.txn_mgr.count, 1);
  EXPECT_EQ(g_alloc_result.failed_count, 0);
}

TEST_F(TurnClientTest, RefreshSubmissionFailureCanRetryWithoutDanglingTransaction) {
  CompleteAllocation(1);
  g_turn_send_fail = true;
  run_for(loop, 900);

  EXPECT_EQ(client.state, xTurnState_Allocated);
  EXPECT_EQ(client.txn_mgr.count, 0);
  EXPECT_EQ(g_turn_sends.size(), 0u);
  EXPECT_NE(client.refresh_timer, nullptr);

  g_turn_send_fail = false;
  run_for(loop, 1100);
  ASSERT_EQ(g_turn_sends.size(), 1u);
  EXPECT_EQ(Request(0).type, xStunMsgType_RefreshRequest);
  EXPECT_EQ(client.txn_mgr.count, 1);
  EXPECT_EQ(client.refresh_timer, nullptr);
  EXPECT_EQ(g_alloc_result.failed_count, 0);
}

TEST_F(TurnClientTest, DestroyCancelsPermissionsWithoutSendingAgain) {
  CompleteAllocation();
  Authenticate();
  client.permission_refresh_ms = 20;
  Permit(MakePeer("10.0.0.1"));
  Permit(MakePeer("10.0.0.2"));
  const TurnReply late = make_turn_response(Request(0), xStunMsgType_CreatePermissionResponse);
  xTurnClientDestroy(&client);
  EXPECT_EQ(client.txn_mgr.count, 0);
  Deliver(late);
  run_for(loop, 100);
  EXPECT_EQ(g_turn_sends.size(), 2u);
  EXPECT_EQ(g_alloc_result.failed_count, 0);
}

TEST_F(TurnClientTest, DestroyDuringAllocateDoesNotInvokeFailure) {
  ASSERT_EQ(xTurnClientAllocate(&client), xErrno_Ok);
  EXPECT_EQ(client.txn_mgr.count, 1);
  xTurnClientDestroy(&client);
  EXPECT_EQ(client.txn_mgr.count, 0);
  EXPECT_EQ(g_alloc_result.failed_count, 0);
}

TEST_F(TurnClientTest, LongestCredentialsAndNonceAreSignedInFull) {
  const std::string username(XTURN_MAX_CREDENTIAL_LEN, 'u');
  const std::string password(XTURN_MAX_CREDENTIAL_LEN, 'p');
  const std::string realm(sizeof(client.realm) - 1, 'r');
  const std::string nonce(sizeof(client.nonce) - 1, 'n');
  strcpy(client.config.username, username.c_str());
  strcpy(client.config.password, password.c_str());
  ASSERT_EQ(xTurnClientAllocate(&client), xErrno_Ok);
  Deliver(make_error_reply(Request(0), xStunMsgType_AllocateErrorResponse, 401, realm.c_str(),
                           nonce.c_str()));
  const xStunMsg request = Request(1);
  EXPECT_TRUE(HasNonce(request, nonce.c_str()));

  const std::string secret = username + ":" + realm + ":" + password;
  uint8_t           key[XCRYPTO_MD5_DIGEST_SIZE];
  ASSERT_EQ(xMd5(reinterpret_cast<const uint8_t *>(secret.data()), secret.size(), key), xErrno_Ok);
  xStunAttrIter iter;
  xStunAttr     attr;
  xStunAttrIterInit(&iter, &request);
  int checked = 0;
  while (xStunAttrIterNext(&iter, &attr)) {
    if (attr.type == xStunAttrType_Username) {
      EXPECT_EQ(std::string(reinterpret_cast<const char *>(attr.value), attr.length), username);
      ++checked;
    } else if (attr.type == xStunAttrType_MessageIntegrity) {
      EXPECT_EQ(xStunAttrVerifyMessageIntegrity(g_turn_sends[1].data, g_turn_sends[1].len, &attr,
                                                key, sizeof(key)),
                xErrno_Ok);
      ++checked;
    }
  }
  EXPECT_EQ(checked, 2);
}

TEST_F(TurnClientTest, OversizedNonceFailsInsteadOfBeingTruncated) {
  const std::string nonce(sizeof(client.nonce), 'n');
  ASSERT_EQ(xTurnClientAllocate(&client), xErrno_Ok);
  Deliver(make_error_reply(Request(0), xStunMsgType_AllocateErrorResponse, 401, "example.org",
                           nonce.c_str()));
  EXPECT_EQ(client.state, xTurnState_Failed);
  EXPECT_EQ(g_alloc_result.failed_count, 1);
  EXPECT_EQ(g_turn_sends.size(), 1u);
}
