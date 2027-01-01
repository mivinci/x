/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_SCTP_SCTP_PRIVATE_H
#define XRTC_SCTP_SCTP_PRIVATE_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>

/**
 * Sans-I/O SCTP association for one WebRTC data transport. All calls on an
 * instance are serialized by the host. Timestamps are one nondecreasing
 * monotonic clock in nanoseconds, including zero. Inputs are borrowed only for
 * the duration of a call. Randomness is supplied by the host on start and is
 * used only to form unpredictable association tags and state cookies.
 *
 * The association owns no sockets, clock, event loop, timer or thread. The host
 * forwards complete SCTP packets between the association and DTLS.
 */
XDEF_HANDLE(xRtcSctp);

#define XRTC_SCTP_SEED_SIZE      32
#define XRTC_SCTP_MTU_DEFAULT    1191
#define XRTC_SCTP_MAX_STREAMS    65535
#define XRTC_SCTP_RTO_INITIAL_MS 1000
#define XRTC_SCTP_RTO_MIN_MS     1000
#define XRTC_SCTP_RTO_MAX_MS     60000
#define XRTC_SCTP_ACK_DELAY_MS   200

XDEF_ENUM(xRtcSctpState){
  xRtcSctpState_New,     xRtcSctpState_Connecting, xRtcSctpState_Established,
  xRtcSctpState_Closing, xRtcSctpState_Closed,     xRtcSctpState_Failed,
};

XDEF_ENUM(xRtcSctpReliability){
  xRtcSctpReliability_Reliable,
  xRtcSctpReliability_MaxRetransmits,
  xRtcSctpReliability_MaxLifetimeMs,
};

XDEF_STRUCT(xRtcSctpConfig) {
  uint16_t local_port;            /**< 0 selects 5000. */
  uint16_t remote_port;           /**< 0 selects 5000. */
  uint16_t outbound_streams;      /**< 0 selects XRTC_SCTP_MAX_STREAMS. */
  uint16_t inbound_streams;       /**< 0 selects XRTC_SCTP_MAX_STREAMS. */
  uint32_t max_message_size;      /**< 0 selects 262144. */
  uint32_t receive_buffer_size;   /**< 0 selects 1048576. */
  uint32_t send_buffer_size;      /**< 0 selects 1048576. */
  uint32_t path_mtu;              /**< 80..65535 bytes, 0 selects XRTC_SCTP_MTU_DEFAULT. */
  uint32_t max_retransmit_rto_ms; /**< 0 selects XRTC_SCTP_RTO_MAX_MS. */
  uint32_t ack_delay_ms;          /**< 0 selects XRTC_SCTP_ACK_DELAY_MS. */
  uint16_t max_fragments;         /**< Per message, 0 selects 256. */
  uint16_t queue_capacity;        /**< 0 selects 256. */
};

/** An application message. Empty payloads are valid. */
XDEF_STRUCT(xRtcSctpMessage) {
  uint16_t            stream;
  uint32_t            ppid;
  bool                ordered; /**< false requests unordered delivery. */
  xRtcSctpReliability reliability;
  uint32_t            reliability_value; /**< retransmit limit or lifetime in milliseconds. */
  const uint8_t      *data;
  size_t              size;
};

/** One complete outgoing SCTP packet eligible for DTLS submission. */
XDEF_STRUCT(xRtcSctpWrite) {
  uint64_t       id;
  const uint8_t *data;
  size_t         size;
};

/** One complete inbound application message. Empty PPIDs retain the wire byte. */
XDEF_STRUCT(xRtcSctpRead) {
  uint16_t       stream;
  uint32_t       stream_generation; /**< Zero until the stream has been reset. */
  uint32_t       ppid;
  bool           unordered;
  const uint8_t *data;
  size_t         size;
};

XDEF_ENUM(xRtcSctpEventKind){
  xRtcSctpEventKind_Connected,   xRtcSctpEventKind_StreamOpened, xRtcSctpEventKind_StreamReleased,
  xRtcSctpEventKind_StreamReset, xRtcSctpEventKind_Closed,       xRtcSctpEventKind_Failed,
  xRtcSctpEventKind_MtuProbe,
};

/**
 * Self-contained notice. StreamReleased carries the exact application payload
 * bytes acknowledged or abandoned for one stream; every byte is reported once.
 * Application payload excludes DCEP PPID 50 and the zero-byte padding carried
 * by empty messages (PPID 56 and 57). StreamReleased carries stream and
 * stream_generation; StreamReset reports completion of the bidirectional reset
 * of the old generation. MtuProbe reports the confirmed path payload budget.
 */
XDEF_STRUCT(xRtcSctpEvent) {
  xRtcSctpEventKind   kind;
  xRtcSctpState       state;
  xErrno              error;
  uint16_t            stream;
  uint32_t            stream_generation;
  uint32_t            value; /**< Released bytes or MTU; 0 elsewhere. */
  xRtcSctpReliability reliability;
  uint32_t            reason; /**< Reconfiguration response or failure hint. */
};

XDEF_STRUCT(xRtcSctpStats) {
  xRtcSctpState state;
  uint16_t      outbound_streams;
  uint16_t      inbound_streams;
  size_t        mtu;
  size_t        cwnd;
  size_t        rwnd;
  uint64_t      retransmissions;
  uint64_t      fast_retransmissions;
  uint64_t      timeouts;
  uint64_t      data_received;
  uint64_t      data_released;
  uint64_t      packets_dropped;
};

/** Creates an idle association. NULL selects all defaults. */
XCAPI_LOCAL(xErrno) xRtcSctpCreate(const xRtcSctpConfig *config, xRtcSctp *out);

/**
 * Starts the association and emits an INIT. The nonce must be fresh per
 * association; only tests may use a fixed nonce. Both sides start actively so
 * simultaneous INITs resolve without waiting for a role assignment.
 */
XCAPI_LOCAL(xErrno)
xRtcSctpStart(xRtcSctp sctp, uint64_t now_ns, const uint8_t nonce[XRTC_SCTP_SEED_SIZE]);

/** Feeds one complete SCTP packet. Invalid or unauthenticated packets are discarded. */
XCAPI_LOCAL(xErrno)
xRtcSctpHandleRead(xRtcSctp sctp, uint64_t now_ns, const uint8_t *data, size_t size);

/**
 * Enqueues one complete message with its stream, PPID and reliability policy.
 * Capacity is charged when the message is accepted. xErrno_Again leaves the
 * message with the caller. Empty messages are valid and are transmitted as the
 * RFC 8831 one-byte padding convention. PPIDs 56 and 57 also accept one wire byte.
 */
XCAPI_LOCAL(xErrno)
xRtcSctpHandleWrite(xRtcSctp sctp, uint64_t now_ns, const xRtcSctpMessage *message);

/** Polls one complete outgoing packet, or xErrno_Again. */
XCAPI_LOCAL(xErrno) xRtcSctpPollWrite(xRtcSctp sctp, uint64_t now_ns, xRtcSctpWrite *out);

/**
 * Ok commits the packet once. Again retains it until the host calls
 * HandleWritable (or Writable is delivered through an event). Any other result
 * discards it and records a failed send.
 */
XCAPI_LOCAL(xErrno)
xRtcSctpHandleWriteResult(xRtcSctp sctp, uint64_t now_ns, uint64_t id, xErrno result);

/**
 * Re-enables output after the host reported Again for the current write.
 * Returns xErrno_InvalidState if no packet is blocked.
 */
XCAPI_LOCAL(xErrno) xRtcSctpHandleWritable(xRtcSctp sctp, uint64_t now_ns);

/** Polls one complete inbound message, or xErrno_Again. */
XCAPI_LOCAL(xErrno) xRtcSctpPollRead(xRtcSctp sctp, xRtcSctpRead *out);
XCAPI_LOCAL(void) xRtcSctpReadRelease(xRtcSctpRead *read);

/** Charge complete messages waiting for application capacity to the receive
 * window, including any carried over from a retired association. Bytes include
 * the padding byte of an empty message. The caller owns the payloads. */
XCAPI_LOCAL(void)
xRtcSctpSetReceiveBacklog(xRtcSctp sctp, size_t messages, uint64_t bytes);

/** Polls the nearest retransmission, acknowledgement or lifetime deadline. */
XCAPI_LOCAL(xErrno) xRtcSctpPollTimeout(xRtcSctp sctp, uint64_t *deadline_ns);

/** Advances every timer due at now_ns, including RTO, delayed SACK and lifetimes. */
XCAPI_LOCAL(xErrno) xRtcSctpHandleTimeout(xRtcSctp sctp, uint64_t now_ns);

/** Polls one event, or xErrno_Again. Events transfer by value. */
XCAPI_LOCAL(xErrno) xRtcSctpPollEvent(xRtcSctp sctp, xRtcSctpEvent *out);

/**
 * Updates the confirmed SCTP payload budget after a path change. The value is
 * already net of DTLS overhead. Increases and decreases both reset congestion
 * state and start a path MTU probe once established. Again means the smaller budget
 * would split an already numbered DATA chunk. Retry after it is acknowledged.
 */
XCAPI_LOCAL(xErrno) xRtcSctpUpdateMtu(xRtcSctp sctp, uint64_t now_ns, size_t mtu);

/** Requests an independent bidirectional reset of one stream and returns its request sequence. */
XCAPI_LOCAL(xErrno)
xRtcSctpResetStream(xRtcSctp sctp, uint64_t now_ns, uint16_t stream, uint32_t *request_id);

/** Idempotently starts an orderly association shutdown. */
XCAPI_LOCAL(xErrno) xRtcSctpClose(xRtcSctp sctp, uint64_t now_ns);

XCAPI_LOCAL(xErrno) xRtcSctpStatus(xRtcSctp sctp, xRtcSctpState *out);
XCAPI_LOCAL(xErrno) xRtcSctpGetStats(xRtcSctp sctp, xRtcSctpStats *out);

/** Releases all queues, timers, messages and packet buffers. */
XCAPI_LOCAL(void) xRtcSctpDestroy(xRtcSctp sctp);

#endif /* XRTC_SCTP_SCTP_PRIVATE_H */
