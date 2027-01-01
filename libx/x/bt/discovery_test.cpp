/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "test_helper.h"

#include <cstdint>
#include <cstring>

#include <gtest/gtest.h>

#include <x/base/endian_private.h>
#include <x/bt/bt.h>

namespace {
const char kMagnet[] = "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567";

xBtAddress loopback(uint16_t port, uint8_t family = 4) {
  xBtAddress addr = {};
  addr.port       = port;
  addr.family     = family;
  if (family == 4) addr.ip[0] = 127;
  addr.ip[family == 4 ? 3 : 15] = 1;
  return addr;
}

struct Node {
  xBtSession   session = nullptr;
  xBtTorrentId torrent = 0;
  xBtAddress   address;

  Node(uint16_t port, uint8_t family = 4) : address(loopback(port, family)) {
    xBtConfig options;
    xBtConfigInit(&options);
    options.listen_port = port + 1;
    options.enable_dht  = true;
    options.dht_port    = port;
    xWriteBe16(options.seed, port);
    EXPECT_EQ(xBtCreate(&options, &session), xErrno_Ok);
  }
  Node(const Node &)            = delete;
  Node &operator=(const Node &) = delete;
  ~Node() {
    xBtDestroy(session);
  }

  void join(Node &router) {
    ASSERT_EQ(xBtAddDhtNode(session, &router.address), xErrno_Ok);
    xBtAddOptions opts = {};
    opts.discovery     = xBtDiscovery_Public;
    ASSERT_EQ(xBtAddMagnet(session, 0, kMagnet, std::strlen(kMagnet), &opts, &torrent), xErrno_Ok);
    uint64_t deadline = 99;
    ASSERT_EQ(xBtPollTimeout(session, &deadline), xErrno_Ok);
    ASSERT_EQ(deadline, 0u);
    ASSERT_EQ(xBtHandleTimeout(session, 0), xErrno_Ok);
  }

  void send(Node &other, const char *expected) {
    xBtWrite packet;
    ASSERT_EQ(xBtPollWrite(session, 0, &packet), xErrno_Ok);
    ASSERT_EQ(packet.endpoint, xBtEndpoint_Dht);
    ASSERT_EQ(packet.address.port, other.address.port);
    TestBytes data(reinterpret_cast<const char *>(packet.data), packet.len);
    EXPECT_NE(data.find(expected), XSTRING_NONE);
    ASSERT_EQ(
      xBtHandleDatagram(other.session, 0, packet.endpoint, &address, packet.data, packet.len),
      xErrno_Ok);
    ASSERT_EQ(xBtHandleWriteResult(session, 0, packet.id, xErrno_Ok, packet.len), xErrno_Ok);
  }
};

TEST(BtDiscovery, DhtOnlyBothAddressFamilies) {
  for (uint8_t family : {4, 6}) {
    Node router(1000, family), seed(2000, family), client(3000, family);
    seed.join(router);
    seed.send(router, "get_peers");
    router.send(seed, "token");
    seed.send(router, "announce_peer");
    router.send(seed, "2:id20:");
    client.join(router);
    client.send(router, "get_peers");
    router.send(client, "values");
    xBtJob job = nullptr;
    ASSERT_EQ(xBtPollJob(client.session, 0, XBT_JOB(xBtJobKind_Connect), &job), xErrno_Ok);
    const auto &info = *xBtJobGetInfo(job);
    EXPECT_EQ(info.peer.address.port, seed.address.port + 1);
    EXPECT_EQ(info.peer.address.family, family);
    xBtJobResult failed = {};
    failed.status       = xErrno_SysError;
    ASSERT_EQ(xBtHandleJobResult(client.session, 0, info.id, &failed), xErrno_Ok);
    xBtJobRelease(job);
  }
}

TEST(BtDiscovery, PrivatePolicyDefersPublicLookupsAndRejectsManualPeers) {
  Node router(1000), client(2000);
  ASSERT_EQ(xBtAddDhtNode(client.session, &router.address), xErrno_Ok);
  xBtAddOptions options = {};
  ASSERT_EQ(
    xBtAddMagnet(client.session, 0, kMagnet, std::strlen(kMagnet), &options, &client.torrent),
    xErrno_NotFound);
  options.discovery     = xBtDiscovery_TrackerOnly;
  const char *urls[]    = {"http://127.0.0.1:8080/announce?pass=abc"};
  options.trackers      = urls;
  options.tracker_count = 1;
  ASSERT_EQ(
    xBtAddMagnet(client.session, 0, kMagnet, std::strlen(kMagnet), &options, &client.torrent),
    xErrno_Ok);
  xBtPeer manual = {};
  manual.address = loopback(5000);
  EXPECT_EQ(xBtAddPeer(client.session, client.torrent, &manual), xErrno_InvalidState);
  ASSERT_EQ(xBtHandleTimeout(client.session, 1000), xErrno_Ok);
  xBtWrite packet;
  EXPECT_EQ(xBtPollWrite(client.session, 1000, &packet), xErrno_Again);
  xBtJob job = nullptr;
  ASSERT_EQ(xBtPollJob(client.session, 1000, XBT_ALL_JOBS, &job), xErrno_Ok);
  const auto &info = *xBtJobGetInfo(job);
  ASSERT_EQ(info.kind, xBtJobKind_HttpAnnounce);
  EXPECT_NE(std::strstr(info.name, "?pass=abc&info_hash=%01%23%45%67"), nullptr);
  EXPECT_NE(std::strstr(info.name, "&event=started"), nullptr);
  ASSERT_EQ(xBtRemove(client.session, client.torrent), xErrno_Ok);
  const uint8_t response[] = "d8:intervali30e5:peers6:abcdefe";
  xBtJobResult  done       = {};
  done.data                = response;
  done.len                 = sizeof(response) - 1;
  ASSERT_EQ(xBtHandleJobResult(client.session, 1000, info.id, &done), xErrno_Ok);
  xBtJobRelease(job);
  EXPECT_EQ(xBtPollJob(client.session, 1000, XBT_ALL_JOBS, &job), xErrno_Again);
}

TEST(BtDiscovery, UdpTrackerRejectsWrongAddressAndStopsOnce) {
  Node      node(1000);
  TestBytes uri = TestBytes(kMagnet) + "&tr=udp://127.0.0.1:8123/announce";
  ASSERT_EQ(xBtAddMagnet(node.session, 0, uri.data(), uri.size(), nullptr, &node.torrent),
            xErrno_Ok);
  xBtWrite packet;
  ASSERT_EQ(xBtPollWrite(node.session, 0, &packet), xErrno_Ok);
  ASSERT_EQ(packet.len, 16u);
  uint8_t reply[26] = {};
  std::memcpy(reply + 4, packet.data + 12, 4);
  xWriteBe64(reply + 8, 98765);
  ASSERT_EQ(xBtHandleWriteResult(node.session, 0, packet.id, xErrno_Ok, 16), xErrno_Ok);
  auto wrong   = loopback(8124);
  auto tracker = loopback(8123);
  EXPECT_EQ(xBtHandleDatagram(node.session, 0, xBtEndpoint_Tracker, &wrong, reply, 16),
            xErrno_NotFound);
  EXPECT_EQ(xBtHandleDatagram(node.session, 0, xBtEndpoint_Tracker, &tracker, reply, 16),
            xErrno_Ok);
  ASSERT_EQ(xBtPollWrite(node.session, 0, &packet), xErrno_Ok);
  ASSERT_EQ(packet.len, 98u);
  EXPECT_EQ(xReadBe64(packet.data), 98765u);
  EXPECT_EQ(xReadBe32(packet.data + 80), 2u);
  xWriteBe32(reply, 1);
  std::memcpy(reply + 4, packet.data + 12, 4);
  xWriteBe32(reply + 8, 30);
  reply[20] = 127;
  reply[23] = 1;
  xWriteBe16(reply + 24, 9999);
  ASSERT_EQ(xBtHandleWriteResult(node.session, 0, packet.id, xErrno_Ok, packet.len), xErrno_Ok);
  ASSERT_EQ(xBtHandleDatagram(node.session, 0, xBtEndpoint_Tracker, &tracker, reply, 26),
            xErrno_Ok);
  ASSERT_EQ(xBtPause(node.session, node.torrent), xErrno_Ok);
  ASSERT_EQ(xBtPollWrite(node.session, 0, &packet), xErrno_Ok);
  EXPECT_EQ(xReadBe32(packet.data + 80), 3u);
  ASSERT_EQ(xBtHandleWriteResult(node.session, 0, packet.id, xErrno_Ok, packet.len), xErrno_Ok);
  EXPECT_EQ(xBtClose(node.session), xErrno_Ok);
  EXPECT_EQ(xBtPollWrite(node.session, 0, &packet), xErrno_Again);
}

TEST(BtDiscovery, TrackerOnlyDoesNotImportOtherMagnetSourcesOnFailure) {
  Node          node(1000);
  TestBytes     uri = TestBytes(kMagnet) + "&tr=udp://127.0.0.1:8123/announce&x.pe=127.0.0.1:7001";
  const char   *allowed[] = {"http://127.0.0.1:8124/announce"};
  xBtAddOptions options   = {};
  options.discovery       = xBtDiscovery_TrackerOnly;
  options.trackers        = allowed;
  options.tracker_count   = 1;
  ASSERT_EQ(xBtAddMagnet(node.session, 0, uri.data(), uri.size(), &options, &node.torrent),
            xErrno_Ok);
  xBtJob job = nullptr;
  ASSERT_EQ(xBtPollJob(node.session, 0, XBT_ALL_JOBS, &job), xErrno_Ok);
  xBtJobResult result = {};
  result.status       = xErrno_Timeout;
  ASSERT_EQ(xBtHandleJobResult(node.session, 0, xBtJobGetId(job), &result), xErrno_Ok);
  xBtJobRelease(job);
  xBtWrite packet;
  EXPECT_EQ(xBtPollWrite(node.session, 0, &packet), xErrno_Again);
  EXPECT_EQ(xBtPollJob(node.session, 0, XBT_ALL_JOBS, &job), xErrno_Again);
  uint64_t due;
  ASSERT_EQ(xBtPollTimeout(node.session, &due), xErrno_Ok);
  ASSERT_EQ(xBtHandleTimeout(node.session, due), xErrno_Ok);
  ASSERT_EQ(xBtPollJob(node.session, due, XBT_ALL_JOBS, &job), xErrno_Ok);
  const auto &retry = *xBtJobGetInfo(job);
  EXPECT_EQ(retry.kind, xBtJobKind_HttpAnnounce);
  EXPECT_EQ(std::strstr(retry.name, allowed[0]), retry.name);
  EXPECT_EQ(xBtHandleJobResult(node.session, due, retry.id, &result), xErrno_Ok);
  xBtJobRelease(job);
}

TEST(BtDiscovery, UdpTrackerResponseDeadlineStartsAfterAcceptance) {
  Node      node(1000);
  TestBytes uri = TestBytes(kMagnet) + "&tr=udp://127.0.0.1:8123/announce";
  ASSERT_EQ(xBtAddMagnet(node.session, 0, uri.data(), uri.size(), nullptr, &node.torrent),
            xErrno_Ok);
  xBtWrite packet;
  ASSERT_EQ(xBtPollWrite(node.session, 0, &packet), xErrno_Ok);
  ASSERT_EQ(packet.len, 16u);
  TestBytes original(packet.data, packet.len);
  ASSERT_EQ(xBtHandleWriteResult(node.session, 0, packet.id, xErrno_Again, 0), xErrno_Ok);
  uint8_t reply[16] = {};
  std::memcpy(reply + 4, original.data() + 12, 4);
  auto tracker = loopback(8123);
  EXPECT_EQ(xBtHandleDatagram(node.session, 0, xBtEndpoint_Tracker, &tracker, reply, sizeof(reply)),
            xErrno_NotFound);
  constexpr uint64_t kReady = UINT64_C(17000000000);
  ASSERT_EQ(xBtHandleTimeout(node.session, kReady), xErrno_Ok);
  EXPECT_EQ(xBtPollWrite(node.session, kReady, &packet), xErrno_Again);
  xBtInput writable = {};
  writable.kind     = xBtInputKind_Writable;
  writable.endpoint = xBtEndpoint_Tracker;
  ASSERT_EQ(xBtHandleEvent(node.session, kReady, &writable), xErrno_Ok);
  ASSERT_EQ(xBtPollWrite(node.session, kReady, &packet), xErrno_Ok);
  EXPECT_EQ(TestBytes(packet.data, packet.len), original);
  ASSERT_EQ(xBtHandleWriteResult(node.session, kReady, packet.id, xErrno_Ok, packet.len),
            xErrno_Ok);
  EXPECT_EQ(xBtPollWrite(node.session, kReady, &packet), xErrno_Again);
  uint64_t due = 0;
  ASSERT_EQ(xBtPollTimeout(node.session, &due), xErrno_Ok);
  EXPECT_EQ(due, kReady + UINT64_C(15000000000));
}

// A manually-clocked three-peer swarm. TCP accepts use ephemeral ports so
// the relay has to use the advertised listen port in both PEX and BEP 55.
struct SwarmPeer {
  xBtSession   session  = nullptr;
  xBtTorrentId torrent  = 0;
  xBtPeer      endpoint = {};
  uint64_t     now      = 0;

  SwarmPeer(uint16_t port, xBtMetainfo meta, bool utp = true) {
    xBtConfig config;
    xBtConfigInit(&config);
    config.enable_utp  = utp;
    config.enable_pex  = true;
    config.listen_port = port;
    xWriteBe16(config.seed, port);
    endpoint.address = loopback(port);
    EXPECT_EQ(xBtCreate(&config, &session), xErrno_Ok);
    EXPECT_EQ(xBtAddTorrent(session, 0, meta, nullptr, &torrent), xErrno_Ok);
    xBtJob prepare = nullptr;
    EXPECT_EQ(xBtPollJob(session, 0, XBT_JOB(xBtJobKind_PrepareStore), &prepare), xErrno_Ok);
    complete(prepare);
  }
  SwarmPeer(const SwarmPeer &)            = delete;
  SwarmPeer &operator=(const SwarmPeer &) = delete;
  ~SwarmPeer() {
    xBtDestroy(session);
  }

  void complete(xBtJob job, xErrno status = xErrno_Ok) {
    xBtJobResult result = {};
    result.status       = status;
    EXPECT_EQ(xBtHandleJobResult(session, now, xBtJobGetId(job), &result), xErrno_Ok);
    xBtJobRelease(job);
  }

  xBtConnId dial(SwarmPeer &target, xBtTransport transport, xErrno status = xErrno_Ok) {
    xBtJob job = nullptr;
    EXPECT_EQ(xBtPollJob(session, now, XBT_JOB(xBtJobKind_Connect), &job), xErrno_Ok);
    if (!job) return 0;
    const auto &info = *xBtJobGetInfo(job);
    EXPECT_EQ(info.peer.transport, transport);
    EXPECT_EQ(info.peer.address.port, target.endpoint.address.port);
    auto id = info.conn;
    complete(job, status);
    return id;
  }

  xBtConnId accept(SwarmPeer &source, xBtTransport transport) {
    auto remote      = source.endpoint;
    remote.transport = transport;
    if (transport == xBtTransport_Tcp) remote.address.port += 10000;
    xBtConnId id = 0;
    EXPECT_EQ(xBtAccept(session, now, &remote, &id), xErrno_Ok);
    return id;
  }

  uint32_t connections() {
    xBtEvent event;
    while (xBtPollEvent(session, &event) == xErrno_Ok) {}
    xBtStats stats = {};
    EXPECT_EQ(xBtGetStats(session, torrent, &stats), xErrno_Ok);
    return stats.connections;
  }
};

struct Channel {
  SwarmPeer *left, *right;
  xBtConnId  source, target;
};

bool deliver(SwarmPeer &from, const Channel (&links)[4]) {
  xBtWrite frame;
  if (xBtPollWrite(from.session, from.now, &frame) != xErrno_Ok) return false;
  xErrno status = xErrno_NotFound;
  for (auto &link : links) {
    if (!link.left) break;
    bool forward  = &from == link.left && frame.conn == link.source;
    bool backward = &from == link.right && frame.conn == link.target;
    if (!forward && !backward) continue;
    auto  &to       = forward ? *link.right : *link.left;
    auto   id       = forward ? link.target : link.source;
    size_t consumed = 0;
    status          = xBtHandleRead(to.session, to.now, id, frame.data, frame.len, &consumed);
    if (status == xErrno_AlreadyExists) status = xErrno_Ok;
    EXPECT_EQ(consumed, frame.len);
    break;
  }
  EXPECT_EQ(status, xErrno_Ok);
  EXPECT_EQ(xBtHandleWriteResult(from.session, from.now, frame.id, status, status ? 0 : frame.len),
            xErrno_Ok);
  return true;
}

TEST(BtDiscovery, PeerExchangeAndAssistedSimultaneousConnections) {
  Sample    sample;
  Metadata  meta(sample.torrent());
  SwarmPeer a(6101, meta.value), b(6102, meta.value), relay(6103, meta.value);
  Channel   links[4] = {};
  size_t    count    = 0;
  auto      drain    = [&] {
    for (int i = 0; i < 50; ++i) {
      bool progress = deliver(a, links);
      progress |= deliver(b, links);
      progress |= deliver(relay, links);
      if (!progress) return;
    }
    FAIL() << "wire did not quiesce";
  };
  for (auto *peer : {&a, &b}) {
    ASSERT_EQ(xBtAddPeer(peer->session, peer->torrent, &relay.endpoint), xErrno_Ok);
    auto id = peer->dial(relay, xBtTransport_Tcp);
    ASSERT_NE(id, 0u);
    links[count++] = {peer, &relay, id, relay.accept(*peer, xBtTransport_Tcp)};
    drain();
  }
  for (auto *peer : {&a, &b, &relay}) {
    peer->now = UINT64_C(60000000000);
    ASSERT_EQ(xBtHandleTimeout(peer->session, peer->now), xErrno_Ok);
  }
  drain();
  // A rendezvous for an unknown address is answered with NotConnected.
  uint8_t missing[18] = {};
  xWriteBe32(missing, 14);
  missing[4]  = 20;
  missing[5]  = 3;
  missing[8]  = 127;
  missing[11] = 1;
  xWriteBe16(missing + 12, 6500);
  size_t used = 0;
  ASSERT_EQ(
    xBtHandleRead(relay.session, relay.now, links[0].target, missing, sizeof(missing), &used),
    xErrno_Ok);
  ASSERT_EQ(used, sizeof(missing));
  xBtWrite reply;
  ASSERT_EQ(xBtPollWrite(relay.session, relay.now, &reply), xErrno_Ok);
  ASSERT_EQ(reply.len, sizeof(missing));
  EXPECT_EQ(reply.conn, links[0].target);
  EXPECT_EQ(reply.data[6], 2u);
  EXPECT_EQ(xReadBe32(reply.data + 14), 2u);
  ASSERT_EQ(xBtHandleWriteResult(relay.session, relay.now, reply.id, xErrno_Ok, reply.len),
            xErrno_Ok);
  ASSERT_NE(a.dial(b, xBtTransport_Utp, xErrno_Timeout), 0u);
  EXPECT_EQ(a.connections(), 1u);
  drain();
  // Both ends receive a connect message and can dial before the normal
  // retry timer. Simultaneous successes must collapse to the same stream.
  auto ab = a.dial(b, xBtTransport_Utp);
  auto ba = b.dial(a, xBtTransport_Utp);
  ASSERT_NE(ab, 0u);
  ASSERT_NE(ba, 0u);
  links[count++] = {&a, &b, ab, b.accept(a, xBtTransport_Utp)};
  links[count++] = {&b, &a, ba, a.accept(b, xBtTransport_Utp)};
  drain();
  EXPECT_EQ(a.connections(), 2u);
  EXPECT_EQ(b.connections(), 2u);
  EXPECT_EQ(relay.connections(), 2u);
}

} // namespace
