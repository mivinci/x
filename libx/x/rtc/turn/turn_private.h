/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_TURN_TURN_PRIVATE_H
#define XRTC_TURN_TURN_PRIVATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>
#include <x/rtc/ice.h>

/**
 * One Sans-I/O TURN allocation (RFC 8656), owned by the caller.
 *
 * Every instance has its own server address, transport, credentials, manual
 * clock, random seed, queues and lifetime. The server is an already resolved
 * numeric address. The caller owns the network connection; this layer never
 * performs network, clock, loop or thread calls. All calls on one instance must
 * be serialized. All input buffers are borrowed and copied only when retained.
 *
 * For a stream transport, partial and coalesced input are accepted by
 * HandleRead; PollWrite returns complete TURN frames for the caller to write in
 * order. Empty application datagrams are valid.
 */
XDEF_HANDLE(xRtcTurn);

#define XRTC_TURN_SEED_SIZE              32
#define XRTC_TURN_CREDENTIAL_MAX         256
#define XRTC_TURN_REALM_MAX              256
#define XRTC_TURN_NONCE_MAX              512
#define XRTC_TURN_PACKET_MAX             65536
#define XRTC_TURN_PERMISSIONS            100 /**< One host per pair in the default ICE checklist. */
#define XRTC_TURN_CHANNELS               16
#define XRTC_TURN_QUEUE_CAPACITY         64
#define XRTC_TURN_REFRESH_MS             30000
#define XRTC_TURN_TRANSACTION_TIMEOUT_MS 39500
#define XRTC_TURN_MAINTENANCE_TIMEOUT_MS 1600

/** Guaranteed payload while ChannelBind is outstanding or has expired. */
XCAPI_LOCAL(size_t) xRtcTurnMaxPayload(xRtcTurn turn, const xRtcAddress *peer);
XCAPI_LOCAL(uint32_t) xRtcTurnRefreshes(xRtcTurn turn);

XDEF_ENUM(xRtcTurnTransport){
  xRtcTurnTransport_UDP,    /**< One packet per datagram. */
  xRtcTurnTransport_Stream, /**< TCP or TLS over TCP; complete TURN frames concatenate. */
};

XDEF_ENUM(xRtcTurnState){
  xRtcTurnState_New,    xRtcTurnState_Allocating, xRtcTurnState_Allocated,
  xRtcTurnState_Failed, xRtcTurnState_Closed,
};

XDEF_ENUM(xRtcTurnEventKind){
  xRtcTurnEventKind_Allocated,
  xRtcTurnEventKind_Failed,
  xRtcTurnEventKind_Closed,
};

XDEF_STRUCT(xRtcTurnConfig) {
  xRtcAddress       server; /**< Numeric server address; nonzero port. */
  xRtcTurnTransport transport;
  char              username[XRTC_TURN_CREDENTIAL_MAX + 1];
  char              password[XRTC_TURN_CREDENTIAL_MAX + 1];
  uint32_t queue_capacity; /**< Per data queue and for in-flight peer requests. 0 selects 64. */
  uint32_t refresh_ms;     /**< Permission and channel renewal interval. 0 selects 30000. */
};

XDEF_STRUCT(xRtcTurnEvent) {
  xRtcTurnEventKind kind;
  xRtcTurnState     state;
  xErrno            error;
  xRtcAddress       relayed;
  xRtcAddress       mapped;
  uint32_t          lifetime;
};

/** A complete outgoing TURN packet. Its view is borrowed until HandleWriteResult. */
XDEF_STRUCT(xRtcTurnWrite) {
  uint64_t       id;
  xRtcAddress    destination;
  const uint8_t *data;
  size_t         size;
};

/** An application datagram delivered after TURN decapsulation. */
XDEF_STRUCT(xRtcTurnRead) {
  xRtcAddress    peer;
  const uint8_t *data;
  size_t         size;
};

/**
 * Creates an idle allocation. The config is copied; zero queue/refresh values
 * select the documented defaults. The supplied seed is mixed with the server
 * address and a per-instance counter so transaction IDs are reproducible.
 */
XCAPI_LOCAL(xErrno)
xRtcTurnCreate(const xRtcTurnConfig *config, const uint8_t seed[XRTC_TURN_SEED_SIZE],
               xRtcTurn *out);

/**
 * Starts the Allocate transaction. Returned output is polled, and the host must
 * report acceptance through HandleWriteResult. Invalid configs and duplicate
 * starts return an error without changing the current state.
 */
XCAPI_LOCAL(xErrno) xRtcTurnStart(xRtcTurn turn, uint64_t now_ns);

/**
 * Feeds one complete UDP datagram or any bytes from a TCP/TLS stream. Invalid,
 * unsolicited or non-TURN input is discarded and returns Ok. For a stream,
 * incomplete frames are retained until more bytes arrive, while all complete
 * frames in the same call are processed in order. A full read queue drops new
 * peer datagrams while control responses continue to advance the allocation.
 */
XCAPI_LOCAL(xErrno)
xRtcTurnHandleRead(xRtcTurn turn, uint64_t now_ns, const uint8_t *data, size_t size);

/**
 * Copies an application datagram for a peer. Wait until the allocation is
 * active and a permission exists for the peer IP. If a channel is bound, the
 * datagram is sent as ChannelData; otherwise as Send Indication. Again means
 * the bounded queue is full and the caller must retry. Empty datagrams are
 * valid.
 */
XCAPI_LOCAL(xErrno)
xRtcTurnHandleWrite(xRtcTurn turn, uint64_t now_ns, const xRtcAddress *peer, const uint8_t *data,
                    size_t size);

/**
 * Ensures a permission exists for the peer IP (not port) and starts the
 * renewal when needed. Repeated calls share one permission. Returns Ok once the
 * server has confirmed the permission and it is still valid, including during
 * renewal. Again means the grant is pending. A failed creation reports its
 * error on the next poll. Deferred requests advance as in-flight slots open.
 */
XCAPI_LOCAL(xErrno)
xRtcTurnHandlePermission(xRtcTurn turn, uint64_t now_ns, const xRtcAddress *peer);

/**
 * Reports a permission snapshot. Success means the peer host has a permission
 * entry (possibly still pending); ready is true only after the server confirms
 * it and before it expires. expires_ns is the absolute expiry and is zero when
 * there is no permission. A missing permission returns Again.
 */
XCAPI_LOCAL(xErrno)
xRtcTurnPermissionState(xRtcTurn turn, uint64_t now_ns, const xRtcAddress *peer, bool *ready,
                        uint64_t *expires_ns);

/**
 * Binds an unused channel number to a peer for the lifetime of the binding.
 * The channel is usable only after the server's success response.
 */
XCAPI_LOCAL(xErrno)
xRtcTurnHandleChannelBind(xRtcTurn turn, uint64_t now_ns, const xRtcAddress *peer);

/**
 * Returns Ok when a valid permission exists for the peer IP (any port), and
 * Again when it is absent or expired. This is a read-only check for
 * the ICE layer before deciding whether HandleWrite may be used.
 */
XCAPI_LOCAL(xErrno)
xRtcTurnPermissionReady(xRtcTurn turn, uint64_t now_ns, const xRtcAddress *peer);

/**
 * Polls one complete TURN packet ready for the server. Success borrows the
 * packet until HandleWriteResult with the returned id, which must be the next
 * mutating call. If no packet is ready, the function returns Again.
 */
XCAPI_LOCAL(xErrno) xRtcTurnPollWrite(xRtcTurn turn, uint64_t now_ns, xRtcTurnWrite *out);

/**
 * Reports the driver's result for a PollWrite packet. Ok acknowledges the
 * whole packet and starts STUN retransmission timing. Again leaves it in the
 * queue and pauses output until HandleWritable. Other errors end that attempt.
 */
XCAPI_LOCAL(xErrno)
xRtcTurnHandleWriteResult(xRtcTurn turn, uint64_t now_ns, uint64_t id, xErrno result);

/** Returns whether HandleWrite can queue a datagram for the peer right now. */
XCAPI_LOCAL(xErrno) xRtcTurnWriteReady(xRtcTurn turn, uint64_t now_ns, const xRtcAddress *peer);

/**
 * Reports that the transport can accept writes again. This only wakes packets
 * that were retained after Again.
 */
XCAPI_LOCAL(xErrno) xRtcTurnHandleWritable(xRtcTurn turn, uint64_t now_ns);

/**
 * Polls one complete decapsulated peer datagram. Data is borrowed until the
 * next mutating call. When none is ready, returns Again.
 */
XCAPI_LOCAL(xErrno) xRtcTurnPollRead(xRtcTurn turn, xRtcTurnRead *out);

/** Polls one allocation state change or terminal event, or Again. */
XCAPI_LOCAL(xErrno) xRtcTurnPollEvent(xRtcTurn turn, xRtcTurnEvent *out);

/**
 * Returns the nearest absolute deadline in the caller's monotonic time domain,
 * or Again when idle. The caller checks its clock and uses HandleTimeout.
 */
XCAPI_LOCAL(xErrno) xRtcTurnPollTimeout(xRtcTurn turn, uint64_t *deadline_ns);

/**
 * Advances all deadlines at or before the actual now_ns. Duplicate or earlier
 * wakes are harmless. If a Refresh fails, the allocation must fail and produce
 * a terminal event; if a permission/channel refresh fails, that resource is
 * ended without terminating a still-valid allocation.
 */
XCAPI_LOCAL(xErrno) xRtcTurnHandleTimeout(xRtcTurn turn, uint64_t now_ns);

/** Snapshot for diagnostics; zeroed fields are valid. */
XCAPI_LOCAL(xErrno)
xRtcTurnGetState(xRtcTurn turn, xRtcTurnState *out, xRtcAddress *relayed, uint32_t *lifetime);

/** A live allocation or an accepted Allocate awaiting its response needs a final write. */
XCAPI_LOCAL(bool) xRtcTurnNeedsRelease(xRtcTurn turn, uint64_t now_ns);

/** Cancel requests, expire permissions and queue a single zero-lifetime
 * Refresh for any outstanding allocation. Idempotent until Destroy. */
XCAPI_LOCAL(xErrno) xRtcTurnClose(xRtcTurn turn, uint64_t now_ns);

/** Releases all queued frames, state and memory. NULL is accepted. */
XCAPI_LOCAL(void) xRtcTurnDestroy(xRtcTurn turn);

#endif /* XRTC_TURN_TURN_PRIVATE_H */
