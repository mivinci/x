/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBT_BT_H
#define XBT_BT_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/error.h>
#include <x/bt/metainfo.h>

/**
 * Sans-I/O BitTorrent session. Serialize calls on an instance. Times are
 * nondecreasing monotonic nanoseconds. Inputs are borrowed for one call.
 * Progress is explicit: poll writes, jobs, reads and events until Again,
 * then arrange external wakeups and the earliest absolute timeout.
 */
XDEF_HANDLE(xBtSession);
XDEF_HANDLE(xBtJob);
typedef uint64_t xBtTorrentId;
typedef uint64_t xBtConnId;
typedef uint64_t xBtWriteId;
typedef uint64_t xBtJobId;
typedef uint64_t xBtReadId;

XDEF_ENUM(xBtState){
  xBtState_FetchingMetadata, xBtState_PreparingStore, xBtState_Checking, xBtState_Active,
  xBtState_Publishing,       xBtState_Completed,      xBtState_Pausing,  xBtState_Paused,
  xBtState_StorageError,     xBtState_Failed,         xBtState_Removing, xBtState_Removed,
};

XDEF_ENUM(xBtErrorKind){
  xBtErrorKind_None,
  xBtErrorKind_InvalidMetainfo,
  xBtErrorKind_DuplicateTorrent,
  xBtErrorKind_IdentityMismatch,
  xBtErrorKind_MetadataPending,
  xBtErrorKind_NoDiscoverySource,
  xBtErrorKind_UnsupportedTransport,
  xBtErrorKind_InvalidSelection,
  xBtErrorKind_NotSelected,
  xBtErrorKind_HashesUnavailable,
  xBtErrorKind_InconsistentHybrid,
  xBtErrorKind_Protocol,
  xBtErrorKind_Storage,
  xBtErrorKind_Limit,
  xBtErrorKind_Paused,
  xBtErrorKind_Removed,
  xBtErrorKind_Closed,
  xBtErrorKind_Cancelled,
};

XDEF_STRUCT(xBtError) {
  xBtErrorKind kind;
  xErrno       cause;
  xBtState     stage;
  xBtTorrentId torrent;
  xBtTorrentId duplicate;
  xBtConnId    conn;
  xBtFileId    file;
  int          system_error;
};

XDEF_ENUM(xBtMode){
  xBtMode_All,
  xBtMode_Selected,
  xBtMode_OnDemand,
};

XDEF_ENUM(xBtDiscovery){
  /** Permit public discovery only after checking the private flag. */
  xBtDiscovery_Auto,
  xBtDiscovery_TrackerOnly,
  /** Allow DHT queries for a magnet before its metadata is available. */
  xBtDiscovery_Public,
};

XDEF_ENUM(xBtTransport){
  xBtTransport_Tcp,
  xBtTransport_Utp,
  xBtTransport_WebRtc,
};

XDEF_ENUM(xBtEndpoint){
  xBtEndpoint_Stream,
  xBtEndpoint_Tracker,
  xBtEndpoint_Dht,
};

/** IPv4 or IPv6 octets in network order. Ports and scope are in host order. */
XDEF_STRUCT(xBtAddress) {
  uint8_t  family;
  uint8_t  ip[16];
  uint16_t port;
  uint32_t scope;
};

XDEF_STRUCT(xBtPeer) {
  xBtAddress   address;
  xBtTransport transport;
  xBtHashKind  identity; /**< Zero selects the best known identity. */
};

XDEF_STRUCT(xBtConfig) {
  uint8_t  seed[32]; /**< Supply fresh entropy per session. */
  uint32_t max_torrents;
  uint32_t max_connections;
  uint32_t max_candidates;
  uint32_t max_jobs;
  uint32_t max_reads;
  uint32_t request_window;
  uint32_t upload_slots;
  size_t   piece_bytes;
  size_t   read_bytes;
  size_t   send_bytes;
  size_t   metadata_bytes;
  size_t   prefetch_bytes;
  uint64_t request_timeout_ns;
  uint64_t checkpoint_interval_ns;
  uint16_t listen_port;
  uint16_t dht_port;
  bool     enable_dht;
  bool     enable_pex;
  bool     enable_utp;
  bool     enable_webtorrent;
};

XDEF_STRUCT(xBtAddOptions) {
  xBtMode            mode;
  const xBtFileId   *files;
  size_t             file_count;
  const xBtPeer     *peers;
  size_t             peer_count;
  const char *const *trackers;
  size_t             tracker_count;
  xBtDiscovery       discovery;
  bool               upload;
  bool               seed;
  bool               check_existing;
};

XDEF_STRUCT(xBtStats) {
  xBtTorrentId id;
  xBtState     state;
  xBtError     error;
  uint64_t     length;
  uint64_t     wire_received;
  uint64_t     wire_uploaded;
  uint64_t     available_bytes;
  uint64_t     durable_bytes;
  uint64_t     wanted_bytes;
  uint64_t     wanted_available_bytes;
  uint64_t     hash_failures;
  uint64_t     checkpoint;
  uint32_t     connections;
  uint32_t     active_pieces;
  uint32_t     requests;
};

XDEF_ENUM(xBtEventKind){
  xBtEventKind_State,     xBtEventKind_CloseConnection, xBtEventKind_ResumeInput,
  xBtEventKind_CancelJob, xBtEventKind_ReadCapacity,    xBtEventKind_Closed,
};

XDEF_STRUCT(xBtEvent) {
  xBtEventKind kind;
  xBtTorrentId torrent;
  xBtConnId    conn;
  xBtJobId     job;
  xBtStats     stats; /**< State events include the snapshot even after removal. */
};

XDEF_ENUM(xBtInputKind){
  xBtInputKind_Writable,
  xBtInputKind_Disconnected,
  xBtInputKind_Listening,
};

XDEF_STRUCT(xBtInput) {
  xBtInputKind kind;
  xBtConnId    conn;
  xBtEndpoint  endpoint;
  xBtAddress   address;
};

XDEF_STRUCT(xBtWrite) {
  xBtWriteId     id;
  xBtConnId      conn;
  xBtEndpoint    endpoint;
  xBtAddress     address;
  const uint8_t *data;
  size_t         len;
};

XDEF_ENUM(xBtJobKind){
  xBtJobKind_Resolve,           xBtJobKind_Connect,        xBtJobKind_HttpAnnounce,
  xBtJobKind_WebSocketAnnounce, xBtJobKind_VerifyMetadata, xBtJobKind_VerifyHashes,
  xBtJobKind_HashPiece,         xBtJobKind_PrepareStore,   xBtJobKind_StoreRead,
  xBtJobKind_StoreWrite,        xBtJobKind_Checkpoint,     xBtJobKind_Publish,
  xBtJobKind_CloseStore,
};

#define XBT_JOB(kind) (UINT32_C(1) << (kind))
#define XBT_ALL_JOBS  UINT32_MAX

XDEF_ENUM(xBtAnnounceEvent){
  xBtAnnounceEvent_None,
  xBtAnnounceEvent_Completed,
  xBtAnnounceEvent_Started,
  xBtAnnounceEvent_Stopped,
};

XDEF_STRUCT(xBtAnnounce) {
  xBtHashKind      identity;
  uint8_t          info_hash[20];
  uint8_t          peer_id[20];
  uint64_t         left;
  uint64_t         downloaded;
  uint64_t         uploaded;
  uint16_t         port;
  xBtAnnounceEvent event;
};

/** Borrowed from the job, independent of subsequent session calls. Only
 * StoreRead's destination may be modified by the host. A selection is one
 * byte per real file, set for selected files, and is present for PrepareStore. */
XDEF_STRUCT(xBtJobInfo) {
  xBtJobKind     kind;
  xBtJobId       id;
  xBtTorrentId   torrent;
  xBtConnId      conn;
  xBtMetainfo    metainfo;
  xBtPeer        peer;
  const char    *name; /**< Host for Resolve, URL for announce. */
  uint16_t       port;
  xBtAnnounce    announce;
  uint64_t       deadline_ns;
  xBtFileId      file;
  uint32_t       piece;
  uint64_t       offset;
  const uint8_t *selected;
  const uint8_t *src;
  uint8_t       *dst;
  size_t         len;
  uint64_t       checkpoint;
  bool           check_existing;
};

XDEF_STRUCT(xBtJobResult) {
  xErrno            status;
  int               system_error;
  const uint8_t    *data; /**< Bencoded HTTP response or opaque resume record. */
  size_t            len;
  const xBtAddress *addresses;
  size_t            address_count;
  bool              persistent; /**< PrepareStore supports durable checkpoints. */
  bool              scan;      /**< Also recheck stored pieces written after the last checkpoint. */
  bool              published; /**< The store was already published and must be rechecked. */
  uint32_t          interval;  /**< WebSocket tracker interval in seconds. */
};

XDEF_STRUCT(xBtRead) {
  xBtReadId      id;
  xBtTorrentId   torrent;
  xBtError       error;
  const uint8_t *data;
  size_t         len;
  void          *owner;
};

/** Initialize limits with their defaults. The host supplies seed and ports. */
XCAPI(void)   xBtConfigInit(xBtConfig *config);
XCAPI(xErrno) xBtCreate(const xBtConfig *config, xBtSession *out);
XCAPI(xErrno) xBtAddTorrent(xBtSession session, uint64_t now_ns, xBtMetainfo meta,
                            const xBtAddOptions *options, xBtTorrentId *out);
XCAPI(xErrno) xBtAddMagnet(xBtSession session, uint64_t now_ns, const char *uri, size_t len,
                           const xBtAddOptions *options, xBtTorrentId *out);
XCAPI(xErrno) xBtFindTorrent(xBtSession session, const xBtInfoHash *hash, xBtTorrentId *out);
XCAPI(xErrno) xBtGetHashes(xBtSession session, xBtTorrentId torrent, xBtInfoHash *v1,
                           xBtInfoHash *v2);
/** Returns a new reference, or Again while a magnet is fetching metadata. */
XCAPI(xErrno) xBtGetMetainfo(xBtSession session, xBtTorrentId torrent, xBtMetainfo *out);
XCAPI(xErrno) xBtGetStats(xBtSession session, xBtTorrentId torrent, xBtStats *out);
XCAPI(xErrno) xBtAddPeer(xBtSession session, xBtTorrentId torrent, const xBtPeer *peer);
XCAPI(xErrno) xBtAddDhtNode(xBtSession session, const xBtAddress *node);
XCAPI(xErrno) xBtAccept(xBtSession session, uint64_t now_ns, const xBtPeer *peer, xBtConnId *out);
/** Attach a host-established channel from this torrent's WebSocket tracker.
 * Both parties can initiate Peer Wire. The remote must confirm the same hash. */
XCAPI(xErrno) xBtAttach(xBtSession session, uint64_t now_ns, xBtTorrentId torrent,
                        xBtHashKind identity, xBtConnId *out);
XCAPI(xErrno) xBtHandleEvent(xBtSession session, uint64_t now_ns, const xBtInput *input);
XCAPI(xErrno) xBtHandleRead(xBtSession session, uint64_t now_ns, xBtConnId conn,
                            const uint8_t *data, size_t len, size_t *consumed);
XCAPI(xErrno) xBtHandleDatagram(xBtSession session, uint64_t now_ns, xBtEndpoint endpoint,
                                const xBtAddress *source, const uint8_t *data, size_t len);
/** Pair every successful poll with exactly one synchronous result before
 * mutating the session again. A stream may accept a prefix. Datagrams are
 * atomic. Again blocks the endpoint until a Writable input. */
XCAPI(xErrno) xBtPollWrite(xBtSession session, uint64_t now_ns, xBtWrite *out);
XCAPI(xErrno) xBtHandleWriteResult(xBtSession session, uint64_t now_ns, xBtWriteId id,
                                   xErrno status, size_t accepted);

/** Poll transfers one job reference. Settle once via xBtHandleJobResult
 * or xBtDeferJob after all accesses have ceased, then release the reference.
 * ready_classes is a mask of XBT_JOB(kind) bits. */
XCAPI(xErrno) xBtPollJob(xBtSession session, uint64_t now_ns, uint32_t ready_classes, xBtJob *out);
XCAPI(xBtJobId)           xBtJobGetId(xBtJob job);
XCAPI(const xBtJobInfo *) xBtJobGetInfo(xBtJob job);
/** Run a HashPiece, VerifyMetadata or VerifyHashes job once on any worker.
 * Return its status via xBtHandleJobResult on the owner's thread. */
XCAPI(xErrno) xBtJobExecute(xBtJob job);
XCAPI(xErrno) xBtHandleJobResult(xBtSession session, uint64_t now_ns, xBtJobId id,
                                 const xBtJobResult *result);
/** Settle a rejected job with zero effects in place of xBtHandleJobResult.
 * Immediately release its slot, withholding only this torrent's job kind
 * until the absolute deadline now_ns < retry_ns < UINT64_MAX.
 * Drive the deadline with xBtPollTimeout/xBtHandleTimeout.
 * The host still releases its job reference. */
XCAPI(xErrno) xBtDeferJob(xBtSession session, uint64_t now_ns, xBtJobId id, uint64_t retry_ns);
XCAPI(void)   xBtJobRelease(xBtJob job);

/** Request a bounded, verified file prefix. due_ns is a scheduling hint, zero
 * means no deadline. Every accepted request, including a cancelled one, has
 * one terminal result. Release the returned read independently of the session. */
XCAPI(xErrno) xBtReadAt(xBtSession session, xBtTorrentId torrent, xBtFileId file, uint64_t offset,
                        size_t max_bytes, uint64_t due_ns, xBtReadId *out);
XCAPI(xErrno) xBtCancelRead(xBtSession session, xBtReadId id);
XCAPI(xErrno) xBtPollRead(xBtSession session, xBtRead *out);
XCAPI(void)   xBtReadRelease(xBtRead *read);
XCAPI(xErrno) xBtPollEvent(xBtSession session, xBtEvent *out);
XCAPI(xErrno) xBtPollTimeout(xBtSession session, uint64_t *deadline_ns);
XCAPI(xErrno) xBtHandleTimeout(xBtSession session, uint64_t now_ns);
XCAPI(xErrno) xBtPause(xBtSession session, xBtTorrentId torrent);
XCAPI(xErrno) xBtResume(xBtSession session, xBtTorrentId torrent);
XCAPI(xErrno) xBtRemove(xBtSession session, xBtTorrentId torrent);
/** Close idempotently and keep driving until Closed. Destroy can also tear
 * down an abandoned session. Outstanding job/read references remain owned by
 * the caller, which must stop reporting results before destruction. */
XCAPI(xErrno) xBtClose(xBtSession session);
XCAPI(void)   xBtDestroy(xBtSession session);

#endif // XBT_BT_H
