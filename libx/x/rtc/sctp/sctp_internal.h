/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_SCTP_SCTP_INTERNAL_H
#define XRTC_SCTP_SCTP_INTERNAL_H

#include "sctp_private.h"

#include <stddef.h>
#include <stdint.h>

#define XRTC_SCTP_PACKET_HEADER  12U
#define XRTC_SCTP_CHUNK_HEADER   4U
#define XRTC_SCTP_INIT_BODY      16U
#define XRTC_SCTP_DATA_BODY      12U
#define XRTC_SCTP_SACK_BODY      12U
#define XRTC_SCTP_COOKIE_SIZE    32U
#define XRTC_SCTP_MIN_MTU        80U
#define XRTC_SCTP_MAX_RETRIES    8U
#define XRTC_SCTP_MAX_GAP_BLOCKS 64U
#define XRTC_SCTP_MAX_DUPLICATES 16U
#define XRTC_SCTP_MS             UINT64_C(1000000)
#define XRTC_SCTP_NEVER          UINT64_MAX

enum {
  XRTC_SCTP_CHUNK_DATA              = 0,
  XRTC_SCTP_CHUNK_INIT              = 1,
  XRTC_SCTP_CHUNK_INIT_ACK          = 2,
  XRTC_SCTP_CHUNK_SACK              = 3,
  XRTC_SCTP_CHUNK_HEARTBEAT         = 4,
  XRTC_SCTP_CHUNK_HEARTBEAT_ACK     = 5,
  XRTC_SCTP_CHUNK_ABORT             = 6,
  XRTC_SCTP_CHUNK_SHUTDOWN          = 7,
  XRTC_SCTP_CHUNK_SHUTDOWN_ACK      = 8,
  XRTC_SCTP_CHUNK_ERROR             = 9,
  XRTC_SCTP_CHUNK_COOKIE_ECHO       = 10,
  XRTC_SCTP_CHUNK_COOKIE_ACK        = 11,
  XRTC_SCTP_CHUNK_ECN_ECHO          = 12,
  XRTC_SCTP_CHUNK_CWR               = 13,
  XRTC_SCTP_CHUNK_SHUTDOWN_COMPLETE = 14,
  XRTC_SCTP_CHUNK_RECONFIG          = 130,
  XRTC_SCTP_CHUNK_FORWARD_TSN       = 192,
  XRTC_SCTP_CHUNK_PAD               = 132,
};

enum {
  XRTC_SCTP_PARAM_OUT_RESET         = 13,
  XRTC_SCTP_PARAM_IN_RESET          = 14,
  XRTC_SCTP_PARAM_RECONFIG_RESPONSE = 16,
  XRTC_SCTP_PARAM_FORWARD_TSN       = 49152,
  XRTC_SCTP_PARAM_SUPPORTED_EXT     = 32776,
};

enum {
  XRTC_SCTP_RESET_SUCCESS_NOP       = 0,
  XRTC_SCTP_RESET_SUCCESS_PERFORMED = 1,
  XRTC_SCTP_RESET_DENIED            = 2,
  XRTC_SCTP_RESET_BUSY              = 4,
  XRTC_SCTP_RESET_BAD_SEQUENCE      = 5,
  XRTC_SCTP_RESET_IN_PROGRESS       = 6,
};

#define XRTC_SCTP_DATA_END       0x01U
#define XRTC_SCTP_DATA_BEGIN     0x02U
#define XRTC_SCTP_DATA_UNORDERED 0x04U
#define XRTC_SCTP_DATA_IMMEDIATE 0x08U
#define XRTC_SCTP_PPID_DCEP      50U

static inline uint16_t xRtcSctpGet16(const uint8_t *data) {
  return (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
}

static inline uint32_t xRtcSctpGet32(const uint8_t *data) {
  return ((uint32_t)xRtcSctpGet16(data) << 16) | xRtcSctpGet16(data + 2);
}

static inline uint32_t xRtcSctpGet32Le(const uint8_t *data) {
  return (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) |
         ((uint32_t)data[3] << 24);
}

static inline void xRtcSctpPut16(uint8_t *data, uint16_t value) {
  data[0] = (uint8_t)(value >> 8);
  data[1] = (uint8_t)value;
}

static inline void xRtcSctpPut32(uint8_t *data, uint32_t value) {
  xRtcSctpPut16(data, (uint16_t)(value >> 16));
  xRtcSctpPut16(data + 2, (uint16_t)value);
}

static inline void xRtcSctpPut32Le(uint8_t *data, uint32_t value) {
  data[0] = (uint8_t)value;
  data[1] = (uint8_t)(value >> 8);
  data[2] = (uint8_t)(value >> 16);
  data[3] = (uint8_t)(value >> 24);
}

static inline size_t xRtcSctpPad4(size_t value) {
  return (value + 3U) & ~(size_t)3U;
}

/* All live TSNs occupy less than half the serial number space. */
static inline bool sctpAfter(uint32_t a, uint32_t b) {
  return a != b && a - b < UINT32_C(0x80000000);
}

static inline bool sctpSsnAfter(uint16_t a, uint16_t b) {
  return a != b && (uint16_t)(a - b) < 0x8000;
}

static inline uint64_t xRtcSctpAfter(uint64_t now, uint64_t duration) {
  return duration >= UINT64_MAX - now ? UINT64_MAX - 1U : now + duration;
}

typedef struct {
  uint8_t        type;
  uint8_t        flags;
  uint16_t       length;
  const uint8_t *value;
  size_t         value_size;
} XRtcSctpChunk;

typedef struct {
  const uint8_t *data;
  size_t         size;
  uint16_t       source_port;
  uint16_t       destination_port;
  uint32_t       verification_tag;
} XRtcSctpPacket;

typedef struct {
  const XRtcSctpPacket *packet;
  size_t                offset;
} XRtcSctpChunkIter;

typedef struct {
  uint8_t *data;
  size_t   size;
  size_t   capacity;
  uint16_t source_port;
  uint16_t destination_port;
  uint32_t verification_tag;
} XRtcSctpPacketWriter;

typedef struct {
  uint32_t       initiate_tag;
  uint32_t       rwnd;
  uint16_t       outbound_streams;
  uint16_t       inbound_streams;
  uint32_t       initial_tsn;
  bool           reconfig;
  bool           forward_tsn;
  bool           has_cookie;
  const uint8_t *cookie;
  size_t         cookie_size;
} XRtcSctpInit;

typedef struct {
  uint32_t       cumulative_tsn;
  uint32_t       rwnd;
  uint16_t       gap_count;
  uint16_t       duplicate_count;
  const uint8_t *gaps;
  size_t         gaps_size;
  const uint8_t *duplicates;
  size_t         duplicate_size;
} XRtcSctpSack;

typedef struct SctpStream {
  struct SctpStream *next;
  struct SctpStream *reset_next;
  uint16_t           id;
  uint16_t           tx_ssn;
  uint16_t           rx_ssn;
  uint32_t           generation;
  size_t             queued;
  size_t             bytes;
  bool               opened;
  bool               resetting;
  bool               incoming_done;
  bool               outgoing_done;
  uint32_t           request;
  uint32_t           last_tsn;
  uint32_t           response;
  unsigned           attempts;
  uint64_t           due;
} SctpStream;

typedef struct SctpMessage {
  struct SctpMessage *next;
  SctpStream         *stream;
  uint64_t            deadline;
  uint32_t            ppid;
  uint32_t            limit;
  xRtcSctpReliability policy;
  bool                ordered;
  uint16_t            ssn;
  size_t              size;
  size_t              offset;
  size_t              outstanding;
  size_t              fragments;
  uint8_t             data[];
} SctpMessage;

/* Keep gap-acked DATA until the cumulative ACK. An abandoned TSN retains
 * just its ordering information so FORWARD-TSN can be reconstructed. */
typedef struct SctpTx {
  struct SctpTx *next;
  SctpMessage   *message;
  uint64_t       sent;
  size_t         offset;
  size_t         size;
  uint32_t       tsn;
  uint32_t       retries;
  uint16_t       stream;
  uint16_t       ssn;
  uint8_t        flags;
  uint8_t        misses;
  bool           gap;
  bool           retransmit;
  bool           fast;
} SctpTx;

typedef struct SctpRx {
  struct SctpRx *next;
  SctpStream    *stream;
  uint32_t       tsn;
  uint32_t       ppid;
  uint16_t       ssn;
  uint8_t        flags;
  size_t         size;
  uint8_t        data[];
} SctpRx;

typedef struct SctpReady {
  struct SctpReady *next;
  xRtcSctpRead      read;
} SctpReady;

typedef struct SctpReply {
  struct SctpReply *next;
  uint8_t           type;
  size_t            size;
  uint8_t           data[];
} SctpReply;

typedef struct {
  uint32_t first;
  uint32_t last;
} SctpGap;

typedef struct {
  uint8_t    *data;
  size_t      size;
  uint64_t    id;
  int         type;
  bool        blocked;
  bool        fresh;
  SctpTx     *tx;
  SctpStream *reset;
} SctpOutput;

/* Replies are queued separately from DATA so a full send buffer cannot
 * suppress a COOKIE-ACK, a heartbeat echo or a reset response. */
#define XRTC_SCTP_REPLY 256

typedef struct {
  xRtcSctpConfig config;
  xRtcSctpStats  stats;
  uint64_t       now;
  SctpOutput     out;
  SctpReply     *replies;
  SctpReply     *reply_tail;
  size_t         reply_count;
  xRtcSctpEvent *events;
  size_t         event_head;
  size_t         event_count;
  size_t         event_capacity;

  XRtcSctpInit local;
  XRtcSctpInit peer;
  XRtcSctpInit offer;
  uint8_t      seed[XRTC_SCTP_SEED_SIZE];
  uint8_t      cookie[XRTC_SCTP_COOKIE_SIZE];
  uint8_t     *echo;
  size_t       echo_size;
  bool         init_ack;
  bool         cookie_ack;
  int          control;
  unsigned     attempts;
  uint64_t     control_due;
  bool         peer_shutdown;
  bool         sent_shutdown;
  bool         sent_shutdown_ack;

  uint32_t rto;
  uint32_t srtt;
  uint32_t rttvar;
  uint32_t peer_window;
  uint64_t window_probe_at;
  size_t   ssthresh;
  size_t   partial_acked;
  size_t   flight;
  bool     recovering;
  uint32_t recovery_tsn;
  uint32_t probe_id;
  unsigned probe_attempts;
  bool     probe;
  uint64_t probe_due;

  SctpStream  *streams[256];
  SctpMessage *messages;
  SctpMessage *tail;
  SctpMessage *segmenting;
  uint16_t     last_stream;
  size_t       send_count;
  size_t       send_bytes;
  SctpTx      *tx;
  SctpTx      *tx_tail;
  uint32_t     next_tsn;
  uint32_t     cumulative_ack;
  uint64_t     t3;
  unsigned     errors;
  uint64_t     forward_due;
  unsigned     forward_attempts;

  uint32_t   received;
  SctpGap    gaps[XRTC_SCTP_MAX_GAP_BLOCKS];
  size_t     gap_count;
  uint32_t   duplicates[XRTC_SCTP_MAX_DUPLICATES];
  size_t     duplicate_count;
  SctpRx    *fragments;
  size_t     fragment_count;
  size_t     pending_count;
  SctpReady *ready;
  SctpReady *ready_tail;
  size_t     ready_count;
  uint64_t   receive_bytes;
  size_t     backlog_count;
  uint64_t   backlog_bytes;
  uint32_t   advertised_window;
  uint64_t   ack_due;
  bool       sack;
  bool       first_data;

  uint32_t    next_request;
  uint32_t    expected_request;
  SctpStream *resets;
  SctpStream *reset_tail;
  size_t      reset_count;
  uint16_t   *peer_streams;
  size_t      peer_count;
  uint32_t    peer_last_tsn;
  bool        peer_pending;
  bool        peer_incoming;
  unsigned    history;
  uint32_t    results[2];
} Sctp;

static inline bool sctpLive(const Sctp *a) {
  return a->stats.state == xRtcSctpState_Established || a->stats.state == xRtcSctpState_Closing;
}

static inline size_t sctpPayload(const Sctp *a) {
  return (a->stats.mtu & ~(size_t)3) - XRTC_SCTP_PACKET_HEADER - XRTC_SCTP_CHUNK_HEADER -
         XRTC_SCTP_DATA_BODY;
}

static inline uint64_t sctpDue(const Sctp *a, uint32_t ms) {
  return xRtcSctpAfter(a->now, ms * XRTC_SCTP_MS);
}

static inline void sctpEarlier(uint64_t *deadline, uint64_t candidate) {
  if (candidate < *deadline) *deadline = candidate;
}

/* packet.c */
XCAPI_LOCAL(uint32_t) xRtcSctpCrc32c(const uint8_t *data, size_t size);
XCAPI_LOCAL(xErrno) xRtcSctpPacketParse(XRtcSctpPacket *packet, const uint8_t *data, size_t size);
XCAPI_LOCAL(xErrno) xRtcSctpChunkIterInit(XRtcSctpChunkIter *iter, const XRtcSctpPacket *packet);
XCAPI_LOCAL(xErrno) xRtcSctpChunkIterNext(XRtcSctpChunkIter *iter, XRtcSctpChunk *out);
XCAPI_LOCAL(void)
xRtcSctpPacketBegin(XRtcSctpPacketWriter *writer, uint8_t *data, size_t capacity,
                    uint16_t source_port, uint16_t destination_port, uint32_t verification_tag);
XCAPI_LOCAL(xErrno)
xRtcSctpPacketChunk(XRtcSctpPacketWriter *writer, uint8_t type, uint8_t flags, const uint8_t *value,
                    size_t size);
XCAPI_LOCAL(xErrno) xRtcSctpPacketFinish(XRtcSctpPacketWriter *writer);

/* chunk.c */
XCAPI_LOCAL(xErrno) xRtcSctpInitParse(XRtcSctpInit *out, const XRtcSctpChunk *chunk);
XCAPI_LOCAL(xErrno) xRtcSctpSackParse(XRtcSctpSack *out, const XRtcSctpChunk *chunk);
XCAPI_LOCAL(xErrno)
xRtcSctpInitWrite(XRtcSctpPacketWriter *writer, const XRtcSctpInit *init, bool ack,
                  const uint8_t *cookie, size_t cookie_size);
XCAPI_LOCAL(xErrno)
xRtcSctpSackWrite(XRtcSctpPacketWriter *writer, uint32_t cumulative_tsn, uint32_t rwnd,
                  const uint16_t *gaps, size_t gap_count, const uint32_t *duplicates,
                  size_t duplicate_count);
XCAPI_LOCAL(xErrno)
xRtcSctpDataWrite(XRtcSctpPacketWriter *writer, uint32_t tsn, uint16_t stream, uint16_t ssn,
                  uint32_t ppid, uint8_t flags, const uint8_t *data, size_t size);
XCAPI_LOCAL(xErrno)
xRtcSctpForwardTsnWrite(XRtcSctpPacketWriter *writer, uint32_t cumulative_tsn,
                        const uint16_t *streams, const uint16_t *ssns, size_t count);
XCAPI_LOCAL(xErrno)
sctpParamNext(const uint8_t *data, size_t total, size_t *offset, uint16_t *type,
              const uint8_t **value, size_t *size);
XCAPI_LOCAL(uint8_t *)
sctpReserve(XRtcSctpPacketWriter *writer, uint8_t type, uint8_t flags, size_t size);

/* association.c */
XCAPI_LOCAL(xErrno) sctpTime(Sctp *a, uint64_t now);
XCAPI_LOCAL(void) sctpFinish(Sctp *a, xErrno error, uint32_t reason);
XCAPI_LOCAL(bool) sctpRoom(const Sctp *a);
XCAPI_LOCAL(void) sctpEvent(Sctp *a, xRtcSctpEvent event);
XCAPI_LOCAL(void) sctpReply(Sctp *a, uint8_t type, const uint8_t *data, size_t size);
XCAPI_LOCAL(void) sctpInvalidate(Sctp *a);

/* handshake.c */
XCAPI_LOCAL(void) sctpHandshake(Sctp *a, const XRtcSctpChunk *chunk);
XCAPI_LOCAL(xErrno) sctpControlBuild(Sctp *a, XRtcSctpPacketWriter *writer);
XCAPI_LOCAL(void) sctpControlSent(Sctp *a);
XCAPI_LOCAL(void) sctpControlTimeout(Sctp *a);
XCAPI_LOCAL(void) sctpShutdown(Sctp *a, const XRtcSctpChunk *chunk);
XCAPI_LOCAL(void) sctpDrain(Sctp *a);

/* stream.c */
XCAPI_LOCAL(SctpStream *) sctpStream(Sctp *a, uint16_t id);
XCAPI_LOCAL(bool) sctpOpen(Sctp *a, SctpStream *stream);
XCAPI_LOCAL(void) sctpRelease(Sctp *a, SctpMessage *message);
XCAPI_LOCAL(xErrno) sctpDataBuild(Sctp *a, XRtcSctpPacketWriter *writer);
XCAPI_LOCAL(void) sctpDataSent(Sctp *a);
XCAPI_LOCAL(void) sctpDropSend(Sctp *a);

/* congestion.c */
XCAPI_LOCAL(void) sctpPathReset(Sctp *a);
XCAPI_LOCAL(void) sctpSample(Sctp *a, uint64_t sent);
XCAPI_LOCAL(uint32_t) sctpBackoff(const Sctp *a, unsigned retry);
XCAPI_LOCAL(void) sctpLoss(Sctp *a, bool fast);
XCAPI_LOCAL(void) sctpGrow(Sctp *a, size_t bytes, size_t before);
XCAPI_LOCAL(void) sctpHeartbeat(Sctp *a, const XRtcSctpChunk *chunk);
XCAPI_LOCAL(xErrno) sctpProbeBuild(Sctp *a, XRtcSctpPacketWriter *writer);

/* retransmit.c and reliability.c */
XCAPI_LOCAL(void) sctpAck(Sctp *a, const XRtcSctpSack *sack);
XCAPI_LOCAL(void) sctpT3(Sctp *a);
XCAPI_LOCAL(void) sctpArmT3(Sctp *a, bool restart);
XCAPI_LOCAL(void) sctpAbandon(Sctp *a, SctpMessage *message);
XCAPI_LOCAL(void) sctpExpire(Sctp *a);
XCAPI_LOCAL(xErrno) sctpForwardBuild(Sctp *a, XRtcSctpPacketWriter *writer);

/* reassembly.c */
XCAPI_LOCAL(uint32_t) sctpWindow(const Sctp *a);
XCAPI_LOCAL(void) sctpReceive(Sctp *a, const XRtcSctpChunk *chunk);
XCAPI_LOCAL(void) sctpForwardReceive(Sctp *a, const XRtcSctpChunk *chunk);
XCAPI_LOCAL(void) sctpDeliver(Sctp *a);
XCAPI_LOCAL(void) sctpSackNow(Sctp *a);
XCAPI_LOCAL(xErrno) sctpSackBuild(Sctp *a, XRtcSctpPacketWriter *writer);
XCAPI_LOCAL(void) sctpDropReceive(Sctp *a);

/* reconfig.c */
XCAPI_LOCAL(void) sctpReconfig(Sctp *a, const XRtcSctpChunk *chunk);
XCAPI_LOCAL(void) sctpResetProgress(Sctp *a);
XCAPI_LOCAL(SctpStream *) sctpNextReset(Sctp *a);
XCAPI_LOCAL(xErrno) sctpResetBuild(Sctp *a, XRtcSctpPacketWriter *writer);
XCAPI_LOCAL(void) sctpResetTimeout(Sctp *a);

#endif /* XRTC_SCTP_SCTP_INTERNAL_H */
