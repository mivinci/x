/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "dtls_private.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include <xpp/test.h>

namespace {
constexpr uint64_t kMs = 1000000;
using Bytes            = std::vector<uint8_t>;
using Flight           = std::vector<Bytes>;

struct Peer {
  xRtcDtls tls                  = nullptr;
  Peer()                        = default;
  Peer(const Peer &)            = delete;
  Peer &operator=(const Peer &) = delete;
  ~Peer() {
    xRtcDtlsDestroy(tls);
  }

  void create(xRtcDtlsRole role, uint32_t capacity = 0, uint32_t timeout = 0) {
    xRtcDtlsConfig config = {role, timeout, 0, capacity};
    ASSERT_EQ(xErrno_Ok, xRtcDtlsCreate(&config, 0, &tls));
  }

  xRtcDtlsFingerprint fingerprint() const {
    xRtcDtlsFingerprint fp = {};
    EXPECT_EQ(xErrno_Ok, xRtcDtlsLocalFingerprint(tls, &fp));
    EXPECT_STREQ("sha-256", fp.algorithm);
    return fp;
  }

  xRtcDtlsState state() const {
    xRtcDtlsState value = xRtcDtlsState_New;
    EXPECT_EQ(xErrno_Ok, xRtcDtlsStatus(tls, &value));
    return value;
  }

  void event(xRtcDtlsEventKind kind, xErrno error = xErrno_Ok) {
    xRtcDtlsEvent ev = {};
    ASSERT_EQ(xErrno_Ok, xRtcDtlsPollEvent(tls, &ev));
    EXPECT_EQ(kind, ev.kind) << (ev.reason ? ev.reason : "");
    EXPECT_EQ(error, ev.error);
    EXPECT_EQ(state(), ev.state);
    if (error) EXPECT_NE(nullptr, ev.reason);
    EXPECT_EQ(xErrno_Again, xRtcDtlsPollEvent(tls, &ev));
  }

  void idle() {
    xRtcDtlsEvent     ev;
    xRtcDtlsPlaintext plaintext;
    uint64_t          deadline;
    EXPECT_EQ(xErrno_Again, xRtcDtlsPollEvent(tls, &ev));
    EXPECT_EQ(xErrno_Again, xRtcDtlsPollRead(tls, &plaintext));
    EXPECT_EQ(xErrno_Again, xRtcDtlsPollTimeout(tls, &deadline));
  }

  void read(const Bytes &expected) {
    xRtcDtlsPlaintext packet;
    ASSERT_EQ(xErrno_Ok, xRtcDtlsPollRead(tls, &packet));
    EXPECT_EQ(expected, Bytes(packet.data, packet.data + packet.size));
  }

  size_t budget() const {
    size_t size = 0;
    EXPECT_EQ(xErrno_Ok, xRtcDtlsMaxPayload(tls, &size));
    return size;
  }
};

class RtcDtls : public xpp::test::Fixture {
protected:
  Peer     client;
  Peer     server;
  uint64_t now = 0;

  void pin(Peer &peer, const xRtcDtlsFingerprint &fingerprint) {
    xRtcDtlsInput input     = {};
    input.kind              = xRtcDtlsInputKind_RemoteFingerprints;
    input.fingerprint_count = 1;
    input.fingerprints[0]   = fingerprint;
    ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleEvent(peer.tls, now, &input));
  }

  xErrno path(Peer &peer, uint64_t generation, size_t mtu) {
    xRtcDtlsInput input     = {};
    input.kind              = xRtcDtlsInputKind_SelectedMtu;
    input.path_generation   = generation;
    input.max_datagram_size = mtu;
    return xRtcDtlsHandleEvent(peer.tls, now, &input);
  }

  Flight drain(Peer &peer, size_t mtu = XRTC_DTLS_MTU_DEFAULT, uint64_t generation = 0) {
    Flight        flight;
    xRtcDtlsWrite write = {};
    xErrno        err;
    uint64_t      id = 0;
    while ((err = xRtcDtlsPollWrite(peer.tls, now, &write)) == xErrno_Ok) {
      EXPECT_GT(write.size, 0u);
      EXPECT_LE(write.size, mtu);
      EXPECT_EQ(generation, write.path_generation);
      EXPECT_GT(write.id, id);
      id = write.id;
      flight.emplace_back(write.data, write.data + write.size);
      if (flight.size() > 64) {
        ADD_FAILURE() << "unbounded output";
        break;
      }
    }
    EXPECT_EQ(xErrno_Again, err);
    return flight;
  }

  void feed(Peer &peer, const Flight &flight) {
    ASSERT_FALSE(flight.empty());
    for (const Bytes &packet : flight) {
      ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleRead(peer.tls, now, packet.data(), packet.size()));
    }
  }

  void start(bool server_pin = true, uint32_t capacity = 0) {
    client.create(xRtcDtlsRole_Client, capacity);
    server.create(xRtcDtlsRole_Server, capacity);
    pin(client, server.fingerprint());
    if (server_pin) pin(server, client.fingerprint());
    ASSERT_EQ(xErrno_Ok, xRtcDtlsStart(server.tls, now));
    ASSERT_EQ(xErrno_Ok, xRtcDtlsStart(client.tls, now));
  }

  void exchange(Peer &active, Peer &passive) {
    feed(passive, drain(active));
    feed(active, drain(passive));
    feed(passive, drain(active));
    feed(active, drain(passive));
  }

  void connect(uint32_t capacity = 0) {
    start(true, capacity);
    exchange(client, server);
    client.event(xRtcDtlsEventKind_Authenticated);
    server.event(xRtcDtlsEventKind_Authenticated);
    client.idle();
    server.idle();
  }

  void echo() {
    const Bytes message = {0, 1, 0xff, 0, 4, 5, 6, 7};
    for (Peer *sender : {&client, &server}) {
      Peer &receiver = sender == &client ? server : client;
      ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(sender->tls, now, message.data(), message.size()));
      feed(receiver, drain(*sender));
      receiver.read(message);
      receiver.idle();
    }
  }

  void wake(Peer &peer, uint64_t deadline) {
#if defined(XRTC_TLS_MBEDTLS)
    now = deadline;
#else
    // OpenSSL's internal retransmission clock advances in real time.
    using namespace std::chrono;
    auto start = steady_clock::now();
    std::this_thread::sleep_for(nanoseconds(deadline - now + 10 * kMs));
    now += static_cast<uint64_t>(duration_cast<nanoseconds>(steady_clock::now() - start).count());
#endif
    ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleTimeout(peer.tls, now));
  }

  void retry_client() {
    uint64_t deadline = 0;
    ASSERT_EQ(xErrno_Ok, xRtcDtlsPollTimeout(client.tls, &deadline));
    ASSERT_GT(deadline, now);
    ASSERT_LT(deadline, XRTC_DTLS_HANDSHAKE_TIMEOUT_MS * kMs);
    ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleTimeout(client.tls, deadline - 1));
    uint64_t same = 0;
    ASSERT_EQ(xErrno_Ok, xRtcDtlsPollTimeout(client.tls, &same));
    EXPECT_EQ(deadline, same);
    xRtcDtlsWrite packet;
    ASSERT_EQ(xErrno_Again, xRtcDtlsPollWrite(client.tls, deadline - 1, &packet));
#if defined(XRTC_TLS_MBEDTLS)
    EXPECT_EQ(1000 * kMs, deadline);
#endif
    wake(client, deadline);
    uint64_t next = 0;
    ASSERT_EQ(xErrno_Ok, xRtcDtlsPollTimeout(client.tls, &next));
    EXPECT_GT(next, now);
#if defined(XRTC_TLS_MBEDTLS)
    EXPECT_EQ(now + 2000 * kMs, next);
#endif
    ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleTimeout(client.tls, now));
    ASSERT_EQ(xErrno_Ok, xRtcDtlsPollTimeout(client.tls, &same));
    EXPECT_EQ(next, same);
  }
};

TEST_F(RtcDtls, RolesAndFragmentedFlightsPreserveAdvertisedIdentities) {
  client.create(xRtcDtlsRole_Server, 1);
  server.create(xRtcDtlsRole_Client, 1);
  pin(client, server.fingerprint());
  pin(server, client.fingerprint());
  ASSERT_EQ(xErrno_Ok, xRtcDtlsSetRole(client.tls, xRtcDtlsRole_Client));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsSetRole(server.tls, xRtcDtlsRole_Server));
  for (Peer *peer : {&client, &server}) {
    ASSERT_EQ(xErrno_Ok, path(*peer, 3, 256));
    ASSERT_TRUE(drain(*peer).empty());
    ASSERT_EQ(xErrno_Ok, xRtcDtlsStart(peer->tls, now));
    EXPECT_EQ(xErrno_InvalidState, xRtcDtlsSetRole(peer->tls, xRtcDtlsRole_Client));
    EXPECT_EQ(xErrno_InvalidState, xRtcDtlsStart(peer->tls, now));
  }
  feed(server, drain(client, 256, 3));
  Flight fragments = drain(server, 256, 3);
  ASSERT_GE(fragments.size(), 2u);
  std::reverse(fragments.begin(), fragments.end());
  feed(client, fragments);
  // A library may discard fragments which predate ServerHello. In that case
  // advance the sender's timer and deliver its next complete flight in order.
  Flight reply = drain(client, 256, 3);
  if (reply.empty()) {
    uint64_t deadline = 0;
    ASSERT_EQ(xErrno_Ok, xRtcDtlsPollTimeout(server.tls, &deadline));
    ASSERT_LT(deadline, 10000 * kMs);
    wake(server, deadline);
    feed(client, drain(server, 256, 3));
    reply = drain(client, 256, 3);
  }
  feed(server, reply);
  feed(client, drain(server, 256, 3));
  client.event(xRtcDtlsEventKind_Authenticated);
  server.event(xRtcDtlsEventKind_Authenticated);
}

TEST_F(RtcDtls, DelayedAnswerGatesBothDirectionsAndCommitsOnce) {
  start(false, 1);
  exchange(client, server);
  client.event(xRtcDtlsEventKind_Authenticated);
  ASSERT_EQ(xRtcDtlsState_Connecting, server.state());
  uint8_t data = 42;
  EXPECT_EQ(xErrno_Again, xRtcDtlsHandleWrite(server.tls, now, &data, 1));
  ASSERT_TRUE(drain(server).empty());
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  feed(server, drain(client));
  xRtcDtlsPlaintext read;
  xRtcDtlsEvent     event;
  EXPECT_EQ(xErrno_Again, xRtcDtlsPollRead(server.tls, &read));
  EXPECT_EQ(xErrno_Again, xRtcDtlsPollEvent(server.tls, &event));
  xRtcDtlsInput input     = {};
  input.kind              = xRtcDtlsInputKind_RemoteFingerprints;
  input.fingerprint_count = 2;
  input.fingerprints[0]   = server.fingerprint();
  input.fingerprints[1]   = client.fingerprint();
  std::strcpy(input.fingerprints[1].algorithm, "SHA-256");
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleEvent(server.tls, ++now, &input));
  pin(server, client.fingerprint());
  server.event(xRtcDtlsEventKind_Authenticated);
  server.read({42});
  server.idle();
  echo();
}

TEST_F(RtcDtls, WrongLateAnswerErasesQuarantinedData) {
  start(false);
  exchange(client, server);
  uint8_t data = 2;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  feed(server, drain(client));
  pin(server, server.fingerprint());
  server.event(xRtcDtlsEventKind_Failed, xErrno_InvalidArg);
  EXPECT_EQ(xErrno_InvalidState, xRtcDtlsHandleWrite(server.tls, now, &data, 1));
  EXPECT_TRUE(drain(server).empty());
  server.idle();
}

TEST_F(RtcDtls, WrongServerFingerprintNeverAuthenticatesClient) {
  start();
  pin(client, client.fingerprint());
  exchange(client, server);
  client.event(xRtcDtlsEventKind_Failed, xErrno_InvalidArg);
  client.idle();
  EXPECT_TRUE(drain(client).empty());
}

TEST_F(RtcDtls, MissingOrUnsupportedCommittedIdentityFailsClosed) {
  client.create(xRtcDtlsRole_Client);
  xRtcDtlsInput input = {};
  input.kind          = xRtcDtlsInputKind_RemoteFingerprints;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleEvent(client.tls, now, &input));
  client.event(xRtcDtlsEventKind_Failed, xErrno_InvalidArg);
  ASSERT_EQ(xErrno_Ok, xRtcDtlsRestart(client.tls, now, xRtcDtlsRole_Server));
  input.fingerprint_count = 5;
  EXPECT_EQ(xErrno_InvalidArg, xRtcDtlsHandleEvent(client.tls, now, &input));
  input.fingerprint_count = 1;
  std::memset(input.fingerprints[0].algorithm, 'x', sizeof(input.fingerprints[0].algorithm));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleEvent(client.tls, now, &input));
  client.event(xRtcDtlsEventKind_Failed, xErrno_NotSupported);
  client.idle();
}

TEST_F(RtcDtls, BoundedWritesResumeInOrderWithStableOwnedBuffers) {
  connect(1);
  uint8_t data = 1;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  data = 2;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  data = 3;
  EXPECT_EQ(xErrno_Again, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  auto records = drain(client);
  ASSERT_EQ(2u, records.size());
  feed(server, {records.front()});
  EXPECT_EQ(xErrno_Again,
            xRtcDtlsHandleRead(server.tls, now, records[1].data(), records[1].size()));
  server.read({1});
  feed(server, {records[1]});
  server.read({2});
  xRtcDtlsInput writable = {};
  writable.kind          = xRtcDtlsInputKind_Writable;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleEvent(client.tls, now, &writable));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  feed(server, drain(client));
  server.read({3});
  server.idle();
}

TEST_F(RtcDtls, IncomingPacketsSurviveBlockedWrites) {
  connect(1);
  uint8_t data = 1;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  feed(server, drain(client));
  for (data = 2; data <= 3; ++data)
    ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(server.tls, now, &data, 1));
  server.read({1});
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  feed(server, drain(client));
  Flight packets = drain(server);
  ASSERT_EQ(2u, packets.size());
  server.read({4});
  for (size_t i = 0; i < packets.size(); ++i) {
    feed(client, {packets[i]});
    client.read({static_cast<uint8_t>(i + 2)});
  }
  client.idle();
  server.idle();
}

TEST_F(RtcDtls, CorruptCiphertextDoesNotDeliverPlaintext) {
  connect();
  uint8_t data = 0x5a;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  Flight packets = drain(client);
  ASSERT_EQ(1u, packets.size());
  ASSERT_FALSE(packets.front().empty());
  packets.front().back() ^= 1;
  feed(server, packets);
  server.idle();
  echo();
}

TEST_F(RtcDtls, CoalescedReorderedAndRepeatedRecordsStayWhole) {
  connect(1);
  for (uint8_t data : {1, 2}) {
    ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  }
  Flight packets = drain(client);
  ASSERT_EQ(2u, packets.size());
  Bytes joined = packets[1];
  joined.insert(joined.end(), packets[0].begin(), packets[0].end());
  feed(server, {joined});
  server.read({2});
  server.read({1});
  feed(server, packets);
  server.idle();
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleRead(server.tls, now, nullptr, 0));
  echo();
}

TEST_F(RtcDtls, PayloadAndPathLimitsAreEnforcedWithoutTruncation) {
  connect();
  ASSERT_EQ(xErrno_Ok, path(client, 4, 600));
  ASSERT_EQ(xErrno_Ok, path(client, 3, 400));
  EXPECT_EQ(xErrno_InvalidArg, path(client, 5, XRTC_DTLS_PACKET_MAX + 1));
  size_t budget = client.budget();
  ASSERT_GT(budget, 400u);
  ASSERT_LT(budget, 600u);
  Bytes bytes(budget, 0xa5);
  EXPECT_EQ(xErrno_InvalidArg, xRtcDtlsHandleWrite(client.tls, now, bytes.data(), budget + 1));
  Bytes oversized(XRTC_DTLS_PACKET_MAX + 1);
  EXPECT_EQ(xErrno_InvalidArg,
            xRtcDtlsHandleRead(client.tls, now, oversized.data(), oversized.size()));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, bytes.data(), budget));
  EXPECT_EQ(xErrno_Again, path(client, 5, 400));
  Flight packets = drain(client, 600, 4);
  ASSERT_EQ(1u, packets.size());
  EXPECT_EQ(600u, packets.front().size());
  feed(server, packets);
  server.read(bytes);
  ASSERT_EQ(xErrno_Ok, path(client, 5, 400));
  EXPECT_LT(client.budget(), 400u);
}

TEST_F(RtcDtls, FirstClientHelloLossAndDuplicateWakeup) {
  start();
  ASSERT_EQ(1u, drain(client).size());
  retry_client();
  exchange(client, server);
  client.event(xRtcDtlsEventKind_Authenticated);
  server.event(xRtcDtlsEventKind_Authenticated);
  echo();
}

TEST_F(RtcDtls, LostFinalFlightIsRecoveredByConnectedPeer) {
  start(true, 1);
  feed(server, drain(client));
  feed(client, drain(server));
  feed(server, drain(client));
  server.event(xRtcDtlsEventKind_Authenticated);
  ASSERT_FALSE(drain(server).empty());
  ASSERT_EQ(xRtcDtlsState_Connecting, client.state());
  retry_client();
  feed(server, drain(client));
  feed(client, drain(server));
  client.event(xRtcDtlsEventKind_Authenticated);
  server.idle();
  echo();
}

#if defined(XRTC_TLS_MBEDTLS)
TEST_F(RtcDtls, BackoffAndCancellationUseOnlyTheAssociationClock) {
  client.create(xRtcDtlsRole_Client);
  now = 111 * kMs;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsStart(client.tls, now));
  ASSERT_EQ(1u, drain(client).size());
  for (uint64_t delay : {1000, 2000, 4000}) {
    uint64_t deadline = 0;
    ASSERT_EQ(xErrno_Ok, xRtcDtlsPollTimeout(client.tls, &deadline));
    ASSERT_EQ(now + delay * kMs, deadline);
    ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleTimeout(client.tls, deadline - 1));
    now = deadline - 1;
    EXPECT_TRUE(drain(client).empty());
    now = deadline;
    ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleTimeout(client.tls, now));
    ASSERT_EQ(1u, drain(client).size());
    ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleTimeout(client.tls, now));
    EXPECT_TRUE(drain(client).empty());
  }
  uint64_t deadline = 0;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsPollTimeout(client.tls, &deadline));
  ASSERT_EQ(10111 * kMs, deadline);
  ASSERT_EQ(xErrno_Ok, xRtcDtlsRestart(client.tls, now, xRtcDtlsRole_Server));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsStart(client.tls, now));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleTimeout(client.tls, deadline));
  EXPECT_EQ(xRtcDtlsState_Connecting, client.state());
  uint64_t fresh = 0;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsPollTimeout(client.tls, &fresh));
  EXPECT_EQ(now + 10000 * kMs, fresh);
}
#endif

TEST_F(RtcDtls, TotalDeadlineWinsAndClearsUnsentRecords) {
  client.create(xRtcDtlsRole_Client, 1, 1000);
  ASSERT_EQ(xErrno_Ok, xRtcDtlsStart(client.tls, now));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleTimeout(client.tls, 1000 * kMs - 1));
  EXPECT_EQ(xRtcDtlsState_Connecting, client.state());
  now = 1000 * kMs;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleTimeout(client.tls, now));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleTimeout(client.tls, now));
  client.event(xRtcDtlsEventKind_Failed, xErrno_Timeout);
  EXPECT_TRUE(drain(client).empty());
  client.idle();
}

TEST_F(RtcDtls, FingerprintCannotReviveExpiredHandshake) {
  start(false);
  exchange(client, server);
  uint64_t deadline = 0;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsPollTimeout(server.tls, &deadline));
  EXPECT_EQ(XRTC_DTLS_HANDSHAKE_TIMEOUT_MS * kMs, deadline);
  xRtcDtlsInput input     = {};
  input.kind              = xRtcDtlsInputKind_RemoteFingerprints;
  input.fingerprint_count = 1;
  input.fingerprints[0]   = client.fingerprint();
  EXPECT_EQ(xErrno_InvalidState, xRtcDtlsHandleEvent(server.tls, deadline, &input));
  server.event(xRtcDtlsEventKind_Failed, xErrno_Timeout);
  server.idle();
}

TEST_F(RtcDtls, CloseDrainsAcceptedWritesBeforeSingleAlert) {
  connect(1);
  uint8_t data = 7;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsClose(client.tls, now));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsClose(client.tls, now));
  EXPECT_EQ(xErrno_InvalidState, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  Flight records = drain(client);
  ASSERT_EQ(3u, records.size());
  client.event(xRtcDtlsEventKind_Closed);
  for (size_t i = 0; i < 2; ++i) {
    feed(server, {records[i]});
    server.read({7});
  }
  feed(server, {records.back()});
  server.event(xRtcDtlsEventKind_Closed);
  EXPECT_EQ(1u, drain(server).size());
  EXPECT_EQ(xErrno_Ok, xRtcDtlsClose(server.tls, now));
  EXPECT_TRUE(drain(server).empty());
  EXPECT_TRUE(drain(client).empty());
  server.idle();
  client.idle();
}

TEST_F(RtcDtls, ChangedPinClearsAuthenticatedQueues) {
  connect(1);
  uint8_t data = 7;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  feed(server, drain(client));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(server.tls, now, &data, 1));
  pin(server, server.fingerprint());
  server.event(xRtcDtlsEventKind_Failed, xErrno_InvalidArg);
  EXPECT_TRUE(drain(server).empty());
  server.idle();
}

TEST_F(RtcDtls, EarlyCloseAndRestartCancelPriorWakeups) {
  client.create(xRtcDtlsRole_Client);
  ASSERT_EQ(xErrno_Ok, xRtcDtlsStart(client.tls, 0));
  uint64_t stale = 0;
  ASSERT_EQ(xErrno_Ok, xRtcDtlsPollTimeout(client.tls, &stale));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsClose(client.tls, 0));
  client.event(xRtcDtlsEventKind_Closed);
  EXPECT_TRUE(drain(client).empty());
  client.idle();
  ASSERT_EQ(xErrno_Ok, xRtcDtlsRestart(client.tls, 1, xRtcDtlsRole_Server));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleTimeout(client.tls, stale));
  EXPECT_EQ(xRtcDtlsState_New, client.state());
  client.idle();
  ASSERT_EQ(xErrno_Ok, xRtcDtlsClose(client.tls, stale));
  client.event(xRtcDtlsEventKind_Closed);
}

TEST_F(RtcDtls, RestartRetainsOnlyLocalIdentityAndLimits) {
  start(true, 1);
  auto advertised = client.fingerprint();
  exchange(client, server);
  uint8_t data = 8;
  ASSERT_EQ(xErrno_Ok, path(client, 9, 600));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(server.tls, now, &data, 1));
  feed(client, drain(server));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  ASSERT_EQ(xErrno_InvalidArg, xRtcDtlsRestart(client.tls, now, -1));
  ASSERT_EQ(xRtcDtlsState_Connected, client.state());
  ASSERT_EQ(xErrno_Ok, xRtcDtlsRestart(client.tls, ++now, xRtcDtlsRole_Server));
  ASSERT_EQ(xRtcDtlsState_New, client.state());
  EXPECT_TRUE(drain(client).empty());
  client.idle();
  EXPECT_GT(client.budget(), 600u);
  EXPECT_EQ(0,
            std::memcmp(client.fingerprint().digest, advertised.digest, sizeof(advertised.digest)));
  Peer replacement;
  replacement.create(xRtcDtlsRole_Client);
  pin(replacement, advertised);
  ASSERT_EQ(xErrno_Ok, xRtcDtlsStart(client.tls, now));
  ASSERT_EQ(xErrno_Ok, xRtcDtlsStart(replacement.tls, now));
  exchange(replacement, client);
  replacement.event(xRtcDtlsEventKind_Authenticated);
  ASSERT_EQ(xRtcDtlsState_Connecting, client.state());
  pin(client, replacement.fingerprint());
  client.event(xRtcDtlsEventKind_Authenticated);
  client.idle();
  ASSERT_EQ(xErrno_Ok, xRtcDtlsHandleWrite(client.tls, now, &data, 1));
  feed(replacement, drain(client));
  replacement.read({8});
}

} // namespace
