/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBT_SESSION_PRIVATE_H
#define XBT_SESSION_PRIVATE_H

#include "magnet_private.h"
#include "metainfo_private.h"

#include <stdlib.h>
#include <string.h>

#include <x/base/endian_private.h>
#include <x/base/list.h>
#include <x/bt/bt.h>

#define BT_SECOND            UINT64_C(1000000000)
#define BT_HANDSHAKE         68u
#define BT_HANDSHAKE_TIMEOUT (15 * BT_SECOND)
#define BT_KEEP_ALIVE        (90 * BT_SECOND)
#define BT_IDLE              (180 * BT_SECOND)
#define BT_MAX_FRAME         (XBT_MAX_PIECES / 8 + 1024)
#define BT_METADATA_HEADER   1024
#define BT_MAX_WINDOW        128
#define BT_DISCOVERY_REPLY   (1024u * 1024u)
#define BT_MIN(a, b)         ((a) < (b) ? (a) : (b))
#define BT_MAX(a, b)         ((a) > (b) ? (a) : (b))

typedef struct BtSession   BtSession;
typedef struct BtTorrent   BtTorrent;
typedef struct BtLink      BtLink;
typedef struct BtWork      BtWork;
typedef struct BtDiscovery BtDiscovery;
typedef struct BtDht       BtDht;
typedef struct BtProofs    BtProofs;

typedef struct {
  unsigned refs;
  size_t   size;
  uint8_t  data[];
} BtBuffer;

typedef struct {
  xList     link;
  xBtRead   result;
  xBtRange  range;
  xBtFileId file;
  uint64_t  offset;
  uint64_t  due;
  BtBuffer *buffer;
  xBtConnId upload;
  uint32_t  progress;
  bool      pending;
  bool      ready;
} BtRead;

typedef enum {
  BT_RECEIVING,
  BT_RECHECK,
  BT_HASH,
  BT_WRITING,
  BT_RETIRED,
} BtPieceStage;

typedef struct {
  uint8_t pending;
  bool    received;
} BtBlock;

typedef struct BtRetry {
  struct BtRetry *next;
  uint32_t        cursor;
} BtRetry;

typedef struct {
  xList        link;
  uint64_t     generation;
  uint32_t     index;
  xBtPiece     plan;
  BtPieceStage stage;
  BtBuffer    *buffer;
  uint32_t     blocks;
  uint32_t     remaining;
  uint32_t     pending;
  uint32_t     cursor;
  BtRetry     *retries;
  uint64_t     last_progress;
  xBtConnId    contributor;
  bool         restore;
  bool         durable;
  BtBlock      block[];
} BtPiece;

typedef struct {
  xBtRange range;
  uint64_t generation; /**< Nonzero while the wire tuple is reserved. */
  uint64_t expires;
  bool     sent;
  bool     retired;
} BtRequest;

typedef struct {
  xList      link;
  BtRequest *request;
  size_t     size;
  size_t     pos;
  bool       payload;
  uint8_t    data[];
} BtFrame;

typedef struct {
  uint32_t file;
  uint32_t layer;
  uint32_t index;
  uint32_t count;
  uint32_t proof;
} BtHashRange;

struct BtLink {
  xList       link;
  BtSession  *session;
  BtTorrent  *torrent;
  xBtConnId   id;
  xBtPeer     peer;
  uint8_t     peer_id[20];
  uint8_t     identity[20];
  bool        outgoing;
  bool        tracker_attached;
  bool        connected;
  bool        handshake;
  bool        extension;
  bool        upgrade;
  bool        v2;
  bool        closing;
  bool        blocked;
  bool        paused_input;
  bool        resume_input;
  bool        remote_choked;
  bool        remote_interested;
  bool        interested;
  bool        unchoked;
  bool        counted;
  bool        bitfield_seen;
  bool        received_message;
  uint8_t    *available;
  size_t      bitfield_bytes;
  uint32_t   *early_have;
  uint32_t    early_count;
  uint32_t    interest_cursor;
  uint32_t    window;
  uint32_t    request_limit;
  uint32_t    outstanding;
  uint32_t    upload_count;
  BtRequest  *requests;
  xList       frames;
  size_t      queued;
  uint64_t    write_expiry;
  uint64_t    last_input;
  uint64_t    keepalive;
  uint8_t     prefix[4];
  size_t      prefix_len;
  uint8_t    *input;
  size_t      input_len;
  size_t      input_need;
  uint8_t     metadata_id;
  uint8_t     pex_id;
  uint8_t     holepunch_id;
  uint32_t    metadata_size;
  uint32_t    metadata_block;
  uint64_t    metadata_expiry;
  uint64_t    pex_due;
  uint64_t    pex_received;
  uint8_t    *pex_sources;
  xBtAddress *advertised;
  size_t      advertised_count;
  uint16_t    listen_port;
  BtHashRange hash_request;
  uint64_t    hash_expiry;
};

typedef struct {
  xList        link;
  xBtEndpoint  endpoint;
  xBtAddress   address;
  xBtTorrentId torrent;
  size_t       size;
  uint8_t      data[];
} BtPacket;

struct BtTorrent {
  xList         link;
  BtSession    *session;
  BtMeta       *meta;
  xBtInfoHash   v1;
  xBtInfoHash   v2;
  xBtStats      stats;
  xBtAddOptions options;
  xBtFileId    *selection;
  uint8_t      *selected;
  uint32_t     *wanted;
  uint16_t     *rarity;
  uint8_t      *available;
  uint8_t      *durable;
  uint8_t      *candidates;
  size_t        bitfield_bytes;
  xList         pieces;
  size_t        active_bytes;
  uint32_t      next_piece;
  uint32_t      urgent_turns;
  xBtConnId     avoid_peer;
  uint32_t      checking;
  uint32_t      jobs;
  uint32_t      network_jobs;
  uint32_t      deferred_jobs;
  uint64_t      retry_at[xBtJobKind_CloseStore + 1];
  bool          dirty;
  bool          lost_source;
  bool          prepared;
  bool          persistent;
  bool          scan;
  bool          published;
  bool          control_pending;
  bool          checkpoint_needed;
  bool          shutdown_error;
  uint64_t      checkpoint_at;
  uint64_t      generation;
  BtDiscovery  *discovery;
  BtProofs     *proofs;
  BtBuffer     *metadata;
  xBtConnId     metadata_peer;
  size_t        metadata_received;
  bool          verifying;
  uint64_t      proof_deadline;
};

struct BtWork {
  xList       link;
  unsigned    refs;
  xBtJobInfo  info;
  BtBuffer   *buffer;
  BtBuffer   *extra;
  xBtDigests  digests;
  xBtMetainfo parsed;
  BtHashRange hashes;
  uint64_t    generation;
  xBtReadId   read;
  uint64_t    token;
  xErrno      execution;
  bool        cancel;
  bool        notified;
  bool        executed;
  bool        leaf_read;
};

struct BtSession {
  xBtConfig config;
  uint64_t  now;
  uint64_t  serial;
  uint64_t  random;
  uint8_t   peer_id[20];
  xList     torrents;
  xList     links;
  xList     jobs;
  xList     reads;
  xList     datagrams;
  size_t    active_bytes;
  size_t    read_bytes;
  size_t    metadata_bytes;
  uint32_t  torrent_count;
  uint32_t  link_count;
  uint32_t  job_count;
  uint32_t  read_count;
  uint32_t  packet_count;
  bool      capacity_event;
  bool      closing;
  bool      closed;
  bool      blocked[3];
  bool      prefer_datagram;
  xBtWrite  write;
  BtDht    *dht;
  xErrno    error;
};

static inline uint64_t btAfter(uint64_t now, uint64_t delay) {
  return now >= UINT64_MAX - delay ? UINT64_MAX - 1 : now + delay;
}

static inline void btDeadline(uint64_t *deadline, uint64_t time) {
  if (time < *deadline) *deadline = time;
}

static inline uint64_t btId(BtSession *s) {
  if (s->serial == UINT64_MAX) {
    s->error = xErrno_InvalidState;
    return 0;
  }
  return ++s->serial;
}

// Network order, unlike xBitmap's least-significant-bit-first representation.
static inline bool btTest(const uint8_t *bits, uint32_t index) {
  return (bits[index / 8] & (0x80u >> (index & 7))) != 0;
}

static inline void btSet(uint8_t *bits, uint32_t index, bool value) {
  uint8_t mask = (uint8_t)(0x80u >> (index & 7));
  if (value)
    bits[index / 8] |= mask;
  else
    bits[index / 8] &= (uint8_t)~mask;
}

static inline bool btAddressValid(const xBtAddress *address) {
  return address && (address->family == 4 || address->family == 6) && address->port;
}

static inline bool btSameAddress(const xBtAddress *a, const xBtAddress *b) {
  return a->family == b->family && a->port == b->port && a->scope == b->scope &&
         !memcmp(a->ip, b->ip, a->family == 4 ? 4 : 16);
}

static inline bool btOnline(const BtTorrent *t) {
  return t->stats.state == xBtState_FetchingMetadata || t->stats.state == xBtState_Active ||
         t->stats.state == xBtState_Checking || t->stats.state == xBtState_PreparingStore ||
         (t->stats.state == xBtState_Completed && t->options.seed);
}

static inline bool btPrivate(const BtTorrent *t) {
  return t->options.discovery == xBtDiscovery_TrackerOnly ||
         (t->meta && t->meta->info.private_torrent);
}

static inline bool btPublic(const BtTorrent *t) {
  return !btPrivate(t) && (t->meta || t->options.discovery == xBtDiscovery_Public);
}

static inline void btState(BtTorrent *t, xBtState state) {
  t->stats.state = state;
  t->dirty       = true;
}

static inline xBtError btError(const BtTorrent *t, xBtErrorKind kind, xErrno cause) {
  return (xBtError){.kind = kind, .cause = cause, .stage = t->stats.state, .torrent = t->stats.id};
}

XCAPI_LOCAL(uint32_t) btRandom(BtSession *s);
XCAPI_LOCAL(xErrno) btTime(BtSession *s, uint64_t now);
XCAPI_LOCAL(BtBuffer *) btBuffer(size_t size);
XCAPI_LOCAL(void) btBufferRetain(BtBuffer *buffer);
XCAPI_LOCAL(void) btBufferRelease(BtBuffer *buffer);
XCAPI_LOCAL(BtTorrent *) btFind(BtSession *s, xBtTorrentId id);
XCAPI_LOCAL(BtTorrent *) btRoute(BtSession *s, const uint8_t *hash, bool *v2);
XCAPI_LOCAL(xErrno) btInstallMeta(BtTorrent *t, BtMeta *meta);
XCAPI_LOCAL(void) btStop(BtTorrent *t, xBtState state, xBtError reason);
XCAPI_LOCAL(void) btProgress(BtTorrent *t);
XCAPI_LOCAL(void) btInvalidate(BtTorrent *t, uint32_t index);
XCAPI_LOCAL(BtWork *) btJob(BtTorrent *t, xBtJobKind kind, BtBuffer *buffer);
XCAPI_LOCAL(void) btCancelWork(BtSession *s, xBtTorrentId torrent, xBtConnId conn, xBtReadId read);
XCAPI_LOCAL(BtWork *) btStoreJob(BtTorrent *t, uint32_t ready);
XCAPI_LOCAL(void) btStoreDone(BtTorrent *t, BtWork *job, const xBtJobResult *result);
XCAPI_LOCAL(BtWork *) btReadJob(BtTorrent *t);
XCAPI_LOCAL(void) btReadDone(BtTorrent *t, BtWork *job, const xBtJobResult *result);
XCAPI_LOCAL(void) btStorageError(BtTorrent *t, const BtWork *job, const xBtJobResult *result);
XCAPI_LOCAL(void) btWakeReads(BtTorrent *t, const BtPiece *piece);
XCAPI_LOCAL(void) btStopReads(BtTorrent *t, xBtError error);
XCAPI_LOCAL(xErrno) btUpload(BtLink *peer, xBtRange range);
XCAPI_LOCAL(void) btCancelUpload(BtLink *peer, const xBtRange *range);
XCAPI_LOCAL(void) btRetirePieces(BtTorrent *t, bool finish_writes);
XCAPI_LOCAL(BtPiece *) btOpenPiece(BtTorrent *t, uint32_t index, bool restore);
XCAPI_LOCAL(void) btDropPiece(BtTorrent *t, BtPiece *piece);
XCAPI_LOCAL(void) btPieceReady(BtTorrent *t, BtPiece *piece);
XCAPI_LOCAL(void) btReprioritize(BtTorrent *t);
XCAPI_LOCAL(bool) btInterested(BtLink *peer);
XCAPI_LOCAL(bool) btWanted(BtTorrent *t, uint32_t index);
XCAPI_LOCAL(uint32_t) btUrgent(BtTorrent *t, const BtLink *peer);
XCAPI_LOCAL(bool) btPick(BtLink *peer);
XCAPI_LOCAL(void) btWithdraw(BtLink *peer, BtRequest *request, bool cancel);
XCAPI_LOCAL(void) btRetireRequests(BtTorrent *t, uint64_t generation);
XCAPI_LOCAL(xErrno) btReceiveBlock(BtLink *peer, uint32_t index, uint32_t begin, BtSpan bytes);
XCAPI_LOCAL(xErrno) btReject(BtLink *peer, xBtRange range);

XCAPI_LOCAL(BtLink *) btLink(BtSession *s, xBtConnId id);
XCAPI_LOCAL(BtLink *) btNewLink(BtSession *s, BtTorrent *t, const xBtPeer *peer);
XCAPI_LOCAL(void) btConnected(BtLink *peer);
XCAPI_LOCAL(void) btDisconnect(BtLink *peer);
XCAPI_LOCAL(void) btFreeLink(BtLink *peer);
XCAPI_LOCAL(void) btDisconnectAll(BtTorrent *t);
XCAPI_LOCAL(void) btAnnouncePiece(BtTorrent *t, uint32_t index);
XCAPI_LOCAL(void) btLinkMetadata(BtLink *peer);
XCAPI_LOCAL(void) btDriveLink(BtLink *peer);
XCAPI_LOCAL(void) btLinkTimer(BtLink *peer, uint64_t *deadline, bool expire);
XCAPI_LOCAL(BtFrame *) btMessage(BtLink *peer, uint8_t type, size_t payload);
XCAPI_LOCAL(bool) btSendRange(BtLink *peer, uint8_t type, xBtRange range, BtRequest *request);
XCAPI_LOCAL(bool) btSendBlock(BtLink *peer, const BtRead *read);
XCAPI_LOCAL(xErrno) btExtension(BtLink *peer, BtSpan message);
XCAPI_LOCAL(void) btExtendedHandshake(BtLink *peer);
XCAPI_LOCAL(void) btDriveExtension(BtLink *peer);
XCAPI_LOCAL(void) btResetMetadata(BtTorrent *t);
XCAPI_LOCAL(BtWork *) btMetadataJob(BtTorrent *t, uint32_t ready);
XCAPI_LOCAL(void) btMetadataDone(BtTorrent *t, BtWork *job, const xBtJobResult *result);

XCAPI_LOCAL(xErrno) btInitProofs(BtTorrent *t);
XCAPI_LOCAL(void) btFreeProofs(BtTorrent *t);
XCAPI_LOCAL(void) btResetProofs(BtTorrent *t);
XCAPI_LOCAL(void) btProofPeerLost(BtLink *peer);
XCAPI_LOCAL(const uint8_t *) btExpectedHash(BtTorrent *t, uint32_t piece, xBtFileId file);
XCAPI_LOCAL(void) btPlanHashes(BtTorrent *t);
XCAPI_LOCAL(void) btExpireHashes(BtTorrent *t);
XCAPI_LOCAL(void) btDriveHashes(BtLink *peer);
XCAPI_LOCAL(xErrno) btHashes(BtLink *peer, uint8_t type, BtSpan body);
XCAPI_LOCAL(BtWork *) btHashJob(BtTorrent *t, uint32_t ready);
XCAPI_LOCAL(xErrno) btVerifyHashes(BtWork *job);
XCAPI_LOCAL(void) btHashesDone(BtTorrent *t, BtWork *job, const xBtJobResult *result);
XCAPI_LOCAL(size_t) btProofSnapshot(BtTorrent *t, uint8_t *out);
XCAPI_LOCAL(void) btProofRestore(BtTorrent *t, BtSpan input);

XCAPI_LOCAL(xErrno) btDiscoveryInit(BtTorrent *t, const BtMagnet *magnet);
XCAPI_LOCAL(void) btDiscoveryFree(BtTorrent *t);
XCAPI_LOCAL(void) btDiscoveryStop(BtTorrent *t);
XCAPI_LOCAL(void) btDiscoveryStart(BtTorrent *t);
XCAPI_LOCAL(void) btDiscoveryPrivate(BtTorrent *t);
XCAPI_LOCAL(bool) btStopping(BtTorrent *t);
XCAPI_LOCAL(bool) btTrackerAllows(const BtTorrent *t, const BtLink *peer);
XCAPI_LOCAL(void) btPeerLost(BtLink *peer);
XCAPI_LOCAL(void) btRetryHybrid(BtLink *peer);
typedef enum {
  BT_MANUAL     = 1,
  BT_TRACKER    = 2,
  BT_PEX        = 4,
  BT_DHT        = 8,
  BT_RENDEZVOUS = 16,
} BtSource;
XCAPI_LOCAL(xErrno)
btCandidate(BtTorrent *t, const xBtPeer *peer, BtSource source, xBtConnId learned_from);
XCAPI_LOCAL(void) btForgetPeer(BtLink *sender, const xBtAddress *address);
XCAPI_LOCAL(void) btRendezvous(BtLink *via, const xBtAddress *address);
XCAPI_LOCAL(bool) btCompact(BtSpan data, xBtAddress *address);
XCAPI_LOCAL(size_t) btPack(uint8_t *out, const xBtAddress *address);
XCAPI_LOCAL(BtWork *) btNetworkJob(BtTorrent *t, uint32_t ready);
XCAPI_LOCAL(void) btNetworkDone(BtTorrent *t, BtWork *job, const xBtJobResult *result);
XCAPI_LOCAL(void) btDiscoveryTimer(BtTorrent *t, uint64_t *deadline, bool expire);
XCAPI_LOCAL(void) btDiscoveryWrite(BtTorrent *t);
XCAPI_LOCAL(void) btTrackerSent(BtTorrent *t, xErrno status);
XCAPI_LOCAL(xErrno) btTrackerInput(BtSession *s, const xBtAddress *source, BtSpan data);
XCAPI_LOCAL(xErrno)
btDatagram(BtSession *s, xBtEndpoint endpoint, const xBtAddress *to, xBtTorrentId torrent,
           BtSpan data);
XCAPI_LOCAL(void) btDhtFree(BtSession *s);
XCAPI_LOCAL(void) btDhtTimer(BtSession *s, uint64_t *deadline, bool expire);
XCAPI_LOCAL(xErrno) btDhtInput(BtSession *s, const xBtAddress *from, BtSpan packet);
XCAPI_LOCAL(void) btDhtStart(BtTorrent *t);
XCAPI_LOCAL(void) btDhtStop(BtTorrent *t);

#endif // XBT_SESSION_PRIVATE_H
