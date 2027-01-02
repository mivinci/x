/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "test_helper.h"

#include <algorithm>
#include <cstring>

#include <x/base/endian_private.h>
#include <x/base/hex.h>
#include <x/bt/bt.h>

namespace {
struct Host {
  xBtSession   session = nullptr;
  xBtTorrentId torrent = 0;
  xBtConnId    conn    = 0;
  SampleFiles  files;
  TestBytes    checkpoint;
  uint64_t     now    = 0;
  unsigned     writes = 0;
  unsigned     checks = 0;
  bool         seed;
  bool         corrupt  = false;
  bool         again    = false;
  bool         rejected = false;
  bool         closed   = false;
  explicit Host(bool seeding, size_t piece_bytes = 0, xBtTransport transport = xBtTransport_Tcp)
      : seed(seeding) {
    xBtConfig config;
    xBtConfigInit(&config);
    config.seed[0]           = seed ? 1 : 2;
    config.listen_port       = seed ? 7001 : 7002;
    config.request_window    = 4;
    config.enable_webtorrent = transport == xBtTransport_WebRtc;
    if (piece_bytes) config.piece_bytes = piece_bytes;
    EXPECT_EQ(xBtCreate(&config, &session), xErrno_Ok);
  }
  Host(const Host &)            = delete;
  Host &operator=(const Host &) = delete;
  ~Host() {
    xBtDestroy(session);
  }

  static xBtPeer address(bool seed) {
    xBtPeer p        = {};
    p.address.family = 4;
    p.address.ip[0]  = 127;
    p.address.ip[3]  = 1;
    p.address.port   = seed ? 7001 : 7002;
    return p;
  }

  xBtStats stats() const {
    xBtStats value;
    EXPECT_EQ(xBtGetStats(session, torrent, &value), xErrno_Ok);
    return value;
  }

  bool events() {
    bool     progress = false;
    xBtEvent event;
    while (xBtPollEvent(session, &event) == xErrno_Ok) {
      progress = true;
      if (event.kind == xBtEventKind_State) {
        EXPECT_NE(event.stats.state, xBtState_Failed) << event.stats.error.kind;
        EXPECT_NE(event.stats.state, xBtState_StorageError) << event.stats.error.kind;
      }
      if (event.kind == xBtEventKind_CloseConnection) conn = 0;
      if (event.kind == xBtEventKind_Closed) closed = true;
    }
    return progress;
  }

  bool work(Host &remote) {
    xBtJob job = nullptr;
    auto   err = xBtPollJob(session, now, XBT_ALL_JOBS, &job);
    if (err == xErrno_Again) return false;
    EXPECT_EQ(err, xErrno_Ok);
    if (err) return false;
    const auto  &info   = *xBtJobGetInfo(job);
    xBtJobResult result = {};
    switch (info.kind) {
    case xBtJobKind_PrepareStore:
      result.persistent = true;
      result.scan       = seed;
      result.data       = reinterpret_cast<const uint8_t *>(checkpoint.data());
      result.len        = checkpoint.size();
      break;
    case xBtJobKind_Connect: {
      conn      = info.conn;
      auto from = address(seed);
      EXPECT_EQ(xBtAccept(remote.session, remote.now, &from, &remote.conn), xErrno_Ok);
      break;
    }
    case xBtJobKind_WebSocketAnnounce:
      result.interval = 60;
      break;
    case xBtJobKind_StoreRead: {
      auto &file = files[info.file];
      if (info.offset + info.len > file.size()) {
        result.status = xErrno_NotFound;
        break;
      }
      std::memcpy(info.dst, file.data() + info.offset, info.len);
      if (corrupt && stats().state == xBtState_Completed) {
        corrupt = false;
        info.dst[0] ^= 1;
      }
      break;
    }
    case xBtJobKind_StoreWrite: {
      if (again && !rejected && info.file == 0) {
        result.status = xErrno_Again;
        rejected      = true;
        break;
      }
      auto &file = files[info.file];
      file.write(static_cast<size_t>(info.offset), info.src, info.len);
      ++writes;
      break;
    }
    case xBtJobKind_VerifyMetadata:
    case xBtJobKind_VerifyHashes:
    case xBtJobKind_HashPiece:
      if (info.kind == xBtJobKind_HashPiece) ++checks;
      result.status = xBtJobExecute(job);
      EXPECT_EQ(result.status, xErrno_Ok);
      break;
    case xBtJobKind_Checkpoint:
      checkpoint = TestBytes(info.src, info.len);
      break;
    case xBtJobKind_Publish:
    case xBtJobKind_CloseStore:
      break;
    default:
      ADD_FAILURE() << "Unexpected job " << info.kind;
    }
    EXPECT_EQ(xBtHandleJobResult(session, now, info.id, &result), xErrno_Ok);
    EXPECT_EQ(xBtHandleJobResult(session, now, info.id, &result), xErrno_NotFound);
    xBtJobRelease(job);
    return true;
  }

  bool transfer(Host &remote, size_t chunk) {
    xBtWrite write;
    auto     err = xBtPollWrite(session, now, &write);
    if (err == xErrno_Again) return false;
    EXPECT_EQ(err, xErrno_Ok);
    if (err) return false;
    EXPECT_EQ(write.conn, conn);
    size_t n = std::min(write.len, chunk);
    if (write.len == 17 && chunk == 8) {
      EXPECT_EQ(xBtHandleWriteResult(session, now, write.id, xErrno_Again, 0), xErrno_Ok);
      EXPECT_EQ(xBtPollWrite(session, now, &write), xErrno_Again);
      xBtInput input = {};
      input.conn     = conn;
      input.kind     = xBtInputKind_Writable;
      EXPECT_EQ(xBtHandleEvent(session, now, &input), xErrno_Ok);
      EXPECT_EQ(xBtPollWrite(session, now, &write), xErrno_Ok);
      EXPECT_EQ(write.len, 17u);
    }
    size_t consumed = 0;
    auto   received =
      xBtHandleRead(remote.session, remote.now, remote.conn, write.data, n, &consumed);
    EXPECT_EQ(received, xErrno_Ok) << "chunk " << n << " state " << remote.stats().state;
    EXPECT_EQ(consumed, n);
    EXPECT_EQ(xBtHandleWriteResult(session, now, write.id, xErrno_Ok, n), xErrno_Ok);
    return true;
  }
};

TestBytes magnetFor(const xBtInfo &info) {
  const xBtInfoHash &hash = info.v2.kind ? info.v2 : info.v1;
  char               text[65];
  size_t             size = sizeof(text);
  EXPECT_EQ(xHexEncode(hash.bytes, info.v2.kind ? 32 : 20, text, &size), 0);
  return TestBytes(info.v2.kind ? "magnet:?xt=urn:btmh:1220" : "magnet:?xt=urn:btih:") + text;
}

bool step(Host &seed, Host &client, size_t chunk) {
  bool progress = client.work(seed);
  progress |= seed.work(client);
  progress |= client.transfer(seed, chunk);
  progress |= seed.transfer(client, chunk);
  progress |= seed.events();
  progress |= client.events();
  return progress;
}

void exchange(bool v1, bool v2, bool magnet, size_t chunk, bool corrupt) {
  Sample   sample;
  Metadata meta(sample.torrent(v1, v2));
  ASSERT_NE(meta.value, nullptr);
  Host seed(true), client(false);
  seed.files           = {{sample.a, sample.b}};
  seed.corrupt         = corrupt;
  client.again         = true;
  xBtAddOptions upload = {};
  upload.upload = upload.seed = true;
  ASSERT_EQ(xBtAddTorrent(seed.session, 0, meta.value, &upload, &seed.torrent), xErrno_Ok);
  for (int i = 0; i < 100 && seed.stats().state != xBtState_Completed; ++i) {
    seed.work(client);
    seed.events();
  }
  ASSERT_EQ(seed.stats().state, xBtState_Completed);
  xBtPeer       address = Host::address(true);
  xBtAddOptions get     = {};
  get.peers             = &address;
  get.peer_count        = 1;
  if (magnet) {
    auto uri = magnetFor(*xBtMetainfoInfo(meta.value));
    ASSERT_EQ(xBtAddMagnet(client.session, 0, uri.data(), uri.size(), &get, &client.torrent),
              xErrno_Ok);
  } else {
    ASSERT_EQ(xBtAddTorrent(client.session, 0, meta.value, &get, &client.torrent), xErrno_Ok);
  }
  xBtReadId first = 0, second = 0;
  int       reads = 0;
  for (int round = 0; round < 180000; ++round) {
    bool progress = step(seed, client, chunk);
    auto stats    = client.stats();
    if (!first && stats.state != xBtState_FetchingMetadata) {
      ASSERT_EQ(xBtReadAt(client.session, client.torrent, 1, 0, 4096, 0, &first), xErrno_Ok);
      ASSERT_EQ(xBtReadAt(client.session, client.torrent, 1, 0, 4096, 0, &second), xErrno_Ok);
      ASSERT_EQ(xBtCancelRead(client.session, first), xErrno_Ok);
    }
    xBtRead read;
    while (xBtPollRead(client.session, &read) == xErrno_Ok) {
      ++reads;
      if (read.id == first) {
        EXPECT_EQ(read.error.kind, xBtErrorKind_Cancelled);
      } else {
        EXPECT_EQ(read.id, second);
        ASSERT_EQ(read.len, 4096u);
        EXPECT_EQ(std::memcmp(read.data, sample.b.data(), read.len), 0);
      }
      xBtReadRelease(&read);
    }
    if (stats.state == xBtState_Completed || xpp::test::has_failure()) break;
    ASSERT_TRUE(progress) << "round " << round << " state " << stats.state << " available "
                          << stats.available_bytes << " requests " << stats.requests;
  }
  ASSERT_EQ(client.stats().state, xBtState_Completed);
  EXPECT_EQ(client.stats().hash_failures, corrupt ? 1u : 0u);
  EXPECT_EQ(client.stats().durable_bytes, 62000u);
  EXPECT_EQ(client.files, seed.files);
  EXPECT_EQ(client.writes, 3u);
  EXPECT_EQ(reads, 2);
  ASSERT_GT(client.checkpoint.size(), 0u);
  for (auto *host : {&seed, &client}) {
    ASSERT_EQ(xBtClose(host->session), xErrno_Ok);
    for (int i = 0; i < 50 && !host->closed; ++i) {
      host->work(*host);
      host->events();
    }
    EXPECT_TRUE(host->closed);
  }
}
} // namespace

TEST(BtSession, FragmentationRetryAndCancellation) {
  exchange(true, false, false, 8, true);
}
TEST(BtSession, SingleByteMagnetWithOneSharedPiece) {
  exchange(true, false, true, 1, false);
}
TEST(BtSession, V2AndHybridVerifyBeforePublication) {
  for (bool hybrid : {false, true})
    for (bool magnet : {false, true})
      exchange(hybrid, true, magnet, 701, false);
}

namespace {
struct WebTorrentMagnet : xpp::test::Fixture {
  Host seed{true, 0, xBtTransport_WebRtc};
  Host client{false, 0, xBtTransport_WebRtc};

  void start(xBtDiscovery policy, bool private_flag) {
    Sample   sample;
    Metadata meta(sample.torrent(true, false, false, "", private_flag));
    ASSERT_NE(meta.value, nullptr);
    seed.files               = {{sample.a, sample.b}};
    const char   *trackers[] = {"wss://tracker.example"};
    xBtAddOptions options    = {};
    options.trackers         = trackers;
    options.tracker_count    = 1;
    options.seed             = true;
    ASSERT_EQ(xBtAddTorrent(seed.session, 0, meta.value, &options, &seed.torrent), xErrno_Ok);
    for (int i = 0; i < 32 && seed.stats().state != xBtState_Completed; ++i)
      ASSERT_TRUE(seed.work(client));
    ASSERT_EQ(seed.stats().state, xBtState_Completed);

    auto uri          = magnetFor(*xBtMetainfoInfo(meta.value));
    options.seed      = false;
    options.discovery = policy;
    ASSERT_EQ(xBtAddMagnet(client.session, 0, uri.data(), uri.size(), &options, &client.torrent),
              xErrno_Ok);
    ASSERT_TRUE(client.work(seed));
    ASSERT_TRUE(seed.work(client));
    ASSERT_EQ(xBtAttach(seed.session, 0, seed.torrent, xBtHashKind_V1, &seed.conn), xErrno_Ok);
  }

  void verify_metadata() {
    ASSERT_EQ(client.stats().state, xBtState_FetchingMetadata);
    for (int i = 0; i < 64 && client.stats().state == xBtState_FetchingMetadata; ++i)
      ASSERT_TRUE(step(seed, client, 4096));
    ASSERT_EQ(client.stats().state, xBtState_PreparingStore);
  }

  void download() {
    ASSERT_EQ(xBtAttach(client.session, 0, client.torrent, xBtHashKind_V1, &client.conn),
              xErrno_Ok);
    const auto channel = client.conn;
    ASSERT_NO_FATAL_FAILURE(verify_metadata());
    ASSERT_EQ(client.conn, channel);
    ASSERT_EQ(client.stats().connections, 1u);
    for (int i = 0; i < 128 && client.stats().state != xBtState_Completed; ++i)
      ASSERT_TRUE(step(seed, client, 4096));
    ASSERT_EQ(client.stats().state, xBtState_Completed);
    EXPECT_EQ(client.files, seed.files);
    EXPECT_EQ(client.stats().wire_received, seed.files[0].size() + seed.files[1].size());
  }
};
} // namespace

TEST_F(WebTorrentMagnet, TrackerOnlyKeepsAttachedChannel) {
  ASSERT_NO_FATAL_FAILURE(start(xBtDiscovery_TrackerOnly, false));
  download();
}

TEST_F(WebTorrentMagnet, PrivateMetadataKeepsAttachedChannel) {
  ASSERT_NO_FATAL_FAILURE(start(xBtDiscovery_Auto, true));
  download();
}

TEST_F(WebTorrentMagnet, PrivateMetadataDropsUnlistedIncomingChannel) {
  ASSERT_NO_FATAL_FAILURE(start(xBtDiscovery_Auto, true));
  xBtPeer incoming   = {};
  incoming.transport = xBtTransport_WebRtc;
  ASSERT_EQ(xBtAccept(client.session, 0, &incoming, &client.conn), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(verify_metadata());
  EXPECT_EQ(client.conn, 0u);
  EXPECT_EQ(client.stats().connections, 0u);
  EXPECT_EQ(client.stats().wire_received, 0u);
}

TEST(BtSession, DeferredJobSettlesOnceAndKeepsOtherKindsRunnable) {
  Sample        sample;
  Metadata      meta(sample.torrent());
  Host          host(false);
  xBtPeer       source  = Host::address(true);
  xBtAddOptions options = {};
  options.peers         = &source;
  options.peer_count    = 1;
  ASSERT_EQ(xBtAddTorrent(host.session, 0, meta.value, &options, &host.torrent), xErrno_Ok);
  ASSERT_TRUE(host.work(host));
  xBtJob job = nullptr;
  ASSERT_EQ(xBtPollJob(host.session, 0, XBT_ALL_JOBS, &job), xErrno_Ok);
  auto rejected = xBtJobGetId(job);
  EXPECT_EQ(xBtJobGetInfo(job)->kind, xBtJobKind_Connect);
  EXPECT_EQ(xBtDeferJob(host.session, 0, rejected, 0), xErrno_InvalidArg);
  EXPECT_EQ(xBtDeferJob(host.session, 0, rejected, UINT64_MAX), xErrno_InvalidArg);
  EXPECT_EQ(xBtDeferJob(host.session, 0, rejected, 19), xErrno_Ok);
  xBtJobRelease(job);
  xBtJobResult done = {};
  EXPECT_EQ(xBtHandleJobResult(host.session, 0, rejected, &done), xErrno_NotFound);
  EXPECT_EQ(xBtDeferJob(host.session, 0, rejected, 20), xErrno_NotFound);
  uint64_t due;
  ASSERT_EQ(xBtPollTimeout(host.session, &due), xErrno_Ok);
  EXPECT_EQ(due, 19u);
  EXPECT_EQ(xBtPollJob(host.session, 18, XBT_ALL_JOBS, &job), xErrno_Again);
  ASSERT_EQ(xBtHandleTimeout(host.session, 19), xErrno_Ok);
  ASSERT_EQ(xBtPollJob(host.session, 19, XBT_ALL_JOBS, &job), xErrno_Ok);
  EXPECT_EQ(xBtJobGetInfo(job)->kind, xBtJobKind_Connect);
  EXPECT_NE(xBtJobGetId(job), rejected);
  EXPECT_EQ(xBtDeferJob(host.session, 19, xBtJobGetId(job), 25), xErrno_Ok);
  xBtJobRelease(job);

  // An unrelated deferred dial must not prevent the store from closing.
  ASSERT_EQ(xBtClose(host.session), xErrno_Ok);
  ASSERT_EQ(xBtPollJob(host.session, 19, XBT_ALL_JOBS, &job), xErrno_Ok);
  EXPECT_EQ(xBtJobGetInfo(job)->kind, xBtJobKind_CloseStore);
  auto close = xBtJobGetId(job);
  EXPECT_EQ(xBtDeferJob(host.session, 19, close, 31), xErrno_Ok);
  xBtJobRelease(job);
  ASSERT_EQ(xBtHandleTimeout(host.session, 25), xErrno_Ok);
  ASSERT_EQ(xBtPollTimeout(host.session, &due), xErrno_Ok);
  EXPECT_EQ(due, 31u);
  ASSERT_EQ(xBtHandleTimeout(host.session, 30), xErrno_Ok);
  EXPECT_EQ(xBtPollJob(host.session, 30, XBT_ALL_JOBS, &job), xErrno_Again);
  ASSERT_EQ(xBtHandleTimeout(host.session, 31), xErrno_Ok);
  ASSERT_EQ(xBtPollJob(host.session, 31, XBT_ALL_JOBS, &job), xErrno_Ok);
  EXPECT_NE(xBtJobGetId(job), close);
  EXPECT_EQ(xBtJobGetInfo(job)->kind, xBtJobKind_CloseStore);
  EXPECT_EQ(xBtHandleJobResult(host.session, 31, xBtJobGetId(job), &done), xErrno_Ok);
  xBtJobRelease(job);
  host.events();
  EXPECT_TRUE(host.closed);
}

TEST(BtSession, DeferredCheckpointRetriesAtTheHostDeadline) {
  Sample   sample;
  Metadata meta(sample.torrent());
  Host     host(true);
  host.files[0] = sample.a.slice(0, Sample::kPiece);
  ASSERT_EQ(xBtAddTorrent(host.session, 0, meta.value, nullptr, &host.torrent), xErrno_Ok);
  for (int i = 0; i < 32 && host.stats().state != xBtState_Active; ++i)
    host.work(host);
  ASSERT_EQ(host.stats().state, xBtState_Active);
  ASSERT_EQ(host.stats().durable_bytes, 0u);
  uint64_t due;
  ASSERT_EQ(xBtPollTimeout(host.session, &due), xErrno_Ok);
  ASSERT_EQ(xBtHandleTimeout(host.session, due), xErrno_Ok);
  xBtJob job = nullptr;
  ASSERT_EQ(xBtPollJob(host.session, due, XBT_ALL_JOBS, &job), xErrno_Ok);
  EXPECT_EQ(xBtJobGetInfo(job)->kind, xBtJobKind_Checkpoint);
  const auto retry = due + 123;
  EXPECT_EQ(xBtDeferJob(host.session, due, xBtJobGetId(job), retry), xErrno_Ok);
  xBtJobRelease(job);
  ASSERT_EQ(xBtPollTimeout(host.session, &due), xErrno_Ok);
  EXPECT_EQ(due, retry);
  ASSERT_EQ(xBtHandleTimeout(host.session, retry), xErrno_Ok);
  host.now = retry;
  ASSERT_TRUE(host.work(host));
  EXPECT_EQ(host.stats().durable_bytes, host.files[0].size());
}

TEST(BtSession, RemovedReaderAndLateWorkerSettleOnce) {
  Sample   sample;
  Metadata meta(sample.torrent());
  Host     host(true);
  host.files = {{sample.a, sample.b}};
  ASSERT_EQ(xBtAddTorrent(host.session, 0, meta.value, nullptr, &host.torrent), xErrno_Ok);
  for (int i = 0; i < 32 && host.stats().state != xBtState_Completed; ++i)
    ASSERT_TRUE(host.work(host));
  ASSERT_EQ(host.stats().state, xBtState_Completed);
  xBtReadId request = 0;
  ASSERT_EQ(xBtReadAt(host.session, host.torrent, 1, 0, 512, 0, &request), xErrno_Ok);
  xBtJob job = nullptr;
  ASSERT_EQ(xBtPollJob(host.session, 0, XBT_JOB(xBtJobKind_StoreRead), &job), xErrno_Ok);
  const auto &info = *xBtJobGetInfo(job);
  ASSERT_EQ(info.len, 512u);
  ASSERT_EQ(xBtRemove(host.session, host.torrent), xErrno_Ok);
  xBtEvent event;
  ASSERT_EQ(xBtPollEvent(host.session, &event), xErrno_Ok);
  EXPECT_EQ(event.kind, xBtEventKind_CancelJob);
  EXPECT_EQ(event.job, info.id);
  xBtRead read;
  ASSERT_EQ(xBtPollRead(host.session, &read), xErrno_Ok);
  EXPECT_EQ(read.id, request);
  EXPECT_EQ(read.error.kind, xBtErrorKind_Removed);
  xBtReadRelease(&read);
  xBtJob pending = nullptr;
  EXPECT_EQ(xBtPollJob(host.session, 0, XBT_ALL_JOBS, &pending), xErrno_Again);
  // A worker may finish after the consumer releases its terminal result.
  std::memcpy(info.dst, sample.b.data(), info.len);
  xBtJobResult result = {};
  EXPECT_EQ(xBtHandleJobResult(host.session, 0, info.id, &result), xErrno_Ok);
  EXPECT_EQ(xBtHandleJobResult(host.session, 0, info.id, &result), xErrno_NotFound);
  EXPECT_EQ(xBtPollRead(host.session, &read), xErrno_Again);
  ASSERT_TRUE(host.work(host));
  ASSERT_TRUE(host.events());
  auto old = host.torrent;
  ASSERT_EQ(xBtAddTorrent(host.session, 0, meta.value, nullptr, &host.torrent), xErrno_Ok);
  EXPECT_NE(old, host.torrent);
  xBtDestroy(host.session);
  host.session = nullptr;
  EXPECT_EQ(std::memcmp(info.dst, sample.b.data(), info.len), 0);
  xBtJobRelease(job);
}

TEST(BtSession, LostSourceReleasesTheOnlyPieceSlotForAnotherPeer) {
  Sample   sample;
  Metadata meta(sample.torrent());
  Host     host(false, Sample::kPiece);
  ASSERT_EQ(xBtAddTorrent(host.session, 0, meta.value, nullptr, &host.torrent), xErrno_Ok);
  ASSERT_TRUE(host.work(host));
  EXPECT_FALSE(host.work(host));
  auto request = [&](uint32_t index) {
    auto peer = Host::address(true);
    peer.address.port += static_cast<uint16_t>(index);
    ASSERT_EQ(xBtAccept(host.session, 0, &peer, &host.conn), xErrno_Ok);
    uint8_t greeting[68 + 6 + 5] = {};
    std::memcpy(greeting, "\023BitTorrent protocol", 20);
    std::memcpy(greeting + 28, xBtMetainfoInfo(meta.value)->v1.bytes, 20);
    greeting[48] = static_cast<uint8_t>(index + 1);
    xWriteBe32(greeting + 68, 2);
    greeting[72] = 5;
    greeting[73] = static_cast<uint8_t>(0x80u >> index);
    xWriteBe32(greeting + 74, 1);
    greeting[78] = 1;
    size_t used  = 0;
    ASSERT_EQ(xBtHandleRead(host.session, 0, host.conn, greeting, sizeof(greeting), &used),
              xErrno_Ok);
    ASSERT_EQ(used, sizeof(greeting));
    for (auto size : {68u, 5u, 17u}) {
      xBtWrite out;
      ASSERT_EQ(xBtPollWrite(host.session, 0, &out), xErrno_Ok);
      ASSERT_EQ(out.len, size);
      if (size == 17) {
        EXPECT_EQ(out.data[4], 6u);
        EXPECT_EQ(xReadBe32(out.data + 5), index);
      }
      ASSERT_EQ(xBtHandleWriteResult(host.session, 0, out.id, xErrno_Ok, out.len), xErrno_Ok);
    }
  };
  ASSERT_NO_FATAL_FAILURE(request(0));
  uint8_t block[13 + XBT_BLOCK_SIZE] = {};
  xWriteBe32(block, 9 + XBT_BLOCK_SIZE);
  block[4] = 7;
  std::memcpy(block + 13, sample.a.data(), XBT_BLOCK_SIZE);
  size_t used = 0;
  ASSERT_EQ(xBtHandleRead(host.session, 0, host.conn, block, sizeof(block), &used), xErrno_Ok);
  xBtInput lost = {};
  lost.kind     = xBtInputKind_Disconnected;
  lost.conn     = host.conn;
  ASSERT_EQ(xBtHandleEvent(host.session, 0, &lost), xErrno_Ok);
  ASSERT_TRUE(host.events());
  // The new source only has the other piece. No clock advance or extra
  // capacity should be needed before its first request.
  ASSERT_NO_FATAL_FAILURE(request(1));
  EXPECT_EQ(host.stats().active_pieces, 1u);
  EXPECT_EQ(host.stats().requests, 1u);
  EXPECT_EQ(host.stats().available_bytes, 0u);
}
