/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_DTLS_DTLS_PRIVATE_H
#define XRTC_DTLS_DTLS_PRIVATE_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>

/**
 * Serialize calls per association. Supply nondecreasing monotonic nanoseconds
 * from one clock (zero is valid). OpenSSL retransmissions also use elapsed real
 * time. Inputs are borrowed only during a call. Each successful packet poll
 * consumes one item, borrowed until the next mutating call on this instance.
 *
 * Drain events after each input and poll. Accepted inputs can produce a terminal
 * Failed event with a phase-specific reason and xErrno. Again on input means
 * nothing was accepted. Poll, restart or destroy a terminal association.
 */
XDEF_HANDLE(xRtcDtls);

#define XRTC_DTLS_FINGERPRINT_SIZE     32
#define XRTC_DTLS_ALGORITHM_MAX        32
#define XRTC_DTLS_QUEUE_CAPACITY       32
#define XRTC_DTLS_PACKET_MAX           2048
#define XRTC_DTLS_MTU_DEFAULT          1200
#define XRTC_DTLS_HANDSHAKE_TIMEOUT_MS 10000

XDEF_ENUM(xRtcDtlsRole){
  xRtcDtlsRole_Client,
  xRtcDtlsRole_Server,
};

XDEF_ENUM(xRtcDtlsState){
  xRtcDtlsState_New,    xRtcDtlsState_Connecting, xRtcDtlsState_Connected,
  xRtcDtlsState_Failed, xRtcDtlsState_Closed,
};

/** A fingerprint is a SHA-256 digest of the peer's certificate DER bytes. */
XDEF_STRUCT(xRtcDtlsFingerprint) {
  char    algorithm[XRTC_DTLS_ALGORITHM_MAX + 1];
  uint8_t digest[XRTC_DTLS_FINGERPRINT_SIZE];
};

XDEF_STRUCT(xRtcDtlsConfig) {
  xRtcDtlsRole role;
  uint32_t     handshake_timeout_ms; /**< 0 selects XRTC_DTLS_HANDSHAKE_TIMEOUT_MS. */
  uint32_t     max_datagram_size;    /**< 256..2048 bytes, or 0 for the default of 1200. */
  /** Per queue, 1..1024 packets or 0 for 32. Ciphertext reserves eight extra
   * slots for control records. Pending plaintext has a separate budget. */
  uint32_t queue_capacity;
};

/**
 * RemoteFingerprints commits the whole SDP set. Omit this input while awaiting
 * an answer. An explicit empty set fails the association. Only SHA-256 is
 * supported, with any matching digest accepted. SelectedMtu takes the ICE
 * payload budget (including DTLS overhead) and a nonzero path generation.
 */
XDEF_ENUM(xRtcDtlsInputKind){
  xRtcDtlsInputKind_RemoteFingerprints,
  xRtcDtlsInputKind_SelectedMtu,
  xRtcDtlsInputKind_Writable,
};

XDEF_STRUCT(xRtcDtlsInput) {
  xRtcDtlsInputKind   kind;
  xRtcDtlsFingerprint fingerprints[4];
  size_t              fingerprint_count;
  size_t              max_datagram_size;
  uint64_t            path_generation;
};

XDEF_ENUM(xRtcDtlsEventKind){
  xRtcDtlsEventKind_Authenticated,
  xRtcDtlsEventKind_Closed,
  xRtcDtlsEventKind_Failed,
};

XDEF_STRUCT(xRtcDtlsEvent) {
  xRtcDtlsEventKind kind;
  xRtcDtlsState     state;
  xErrno            error;
  const char       *reason; /**< Static string or NULL. */
};

XDEF_STRUCT(xRtcDtlsPacket) {
  const uint8_t *data;
  size_t         size;
};

/** A complete DTLS datagram eligible for ICE submission. */
XDEF_STRUCT(xRtcDtlsWrite) {
  uint64_t       id; /**< Increasing within an association, reset by Restart. */
  const uint8_t *data;
  size_t         size;
  uint64_t       path_generation;
};

XDEF_STRUCT(xRtcDtlsPlaintext) {
  const uint8_t *data;
  size_t         size;
};

/** Creates an idle association with a fresh identity. A null config selects defaults. */
XCAPI_LOCAL(xErrno) xRtcDtlsCreate(const xRtcDtlsConfig *config, uint64_t now_ns, xRtcDtls *out);

/**
 * Copies the local certificate's SHA-256 fingerprint for SDP.
 */
XCAPI_LOCAL(xErrno) xRtcDtlsLocalFingerprint(xRtcDtls dtls, xRtcDtlsFingerprint *out);

/** Starts the handshake using the selected path's current complete-datagram budget. */
XCAPI_LOCAL(xErrno) xRtcDtlsStart(xRtcDtls dtls, uint64_t now_ns);

/**
 * Resolves an Offerer's role before starting, after its local fingerprint has
 * been advertised. Updates only the DTLS protocol role and preserves the local
 * certificate, key and fingerprint.
 */
XCAPI_LOCAL(xErrno) xRtcDtlsSetRole(xRtcDtls dtls, xRtcDtlsRole role);

/**
 * Returns to New with the same local certificate, key and creation limits.
 * Discards all peer state, path generation, queued output, events and timers.
 * Isolate old association traffic, then reapply the path and remote SDP before
 * or during the next handshake. All outstanding borrowed views expire.
 */
XCAPI_LOCAL(xErrno) xRtcDtlsRestart(xRtcDtls dtls, uint64_t now_ns, xRtcDtlsRole role);

/**
 * Applies identity or path changes. Stale path generations are ignored. On
 * Again, drain old-path output before retrying a smaller MTU.
 */
XCAPI_LOCAL(xErrno) xRtcDtlsHandleEvent(xRtcDtls dtls, uint64_t now_ns, const xRtcDtlsInput *input);

/**
 * Feeds a complete datagram up to XRTC_DTLS_PACKET_MAX, independently of
 * the local sending MTU. On Again, drain reads and writes, then
 * retry the same datagram. Late arrivals after termination are ignored.
 */
XCAPI_LOCAL(xErrno)
xRtcDtlsHandleRead(xRtcDtls dtls, uint64_t now_ns, const uint8_t *data, size_t size);

/**
 * Accepts a whole SCTP packet after authentication. The adapter copies it and
 * retries blocked TLS writes. On Again wait for authentication or drain output
 * and retry the caller's original packet. A zero-length write is a no-op.
 * Encode empty channel messages in SCTP.
 */
XCAPI_LOCAL(xErrno)
xRtcDtlsHandleWrite(xRtcDtls dtls, uint64_t now_ns, const uint8_t *data, size_t size);

/**
 * Dequeues one datagram. Copy it before another mutation if ICE cannot accept
 * it immediately. ICE owns subsequent retries. Poll until Again to resume
 * queued TLS writes and drain a pending close_notify.
 */
XCAPI_LOCAL(xErrno) xRtcDtlsPollWrite(xRtcDtls dtls, uint64_t now_ns, xRtcDtlsWrite *out);

/** Returns one complete authenticated plaintext message, or xErrno_Again.
 * The view is borrowed until the next mutating call on the instance. */
XCAPI_LOCAL(xErrno) xRtcDtlsPollRead(xRtcDtls dtls, xRtcDtlsPlaintext *out);

/** Returns the nearest retransmission or handshake deadline, or xErrno_Again. */
XCAPI_LOCAL(xErrno) xRtcDtlsPollTimeout(xRtcDtls dtls, uint64_t *deadline_ns);

/**
 * Advances expired retransmission and handshake timers with the actual now_ns.
 * The total handshake deadline wins when both are due. A duplicate or early
 * wakeup is harmless.
 */
XCAPI_LOCAL(xErrno) xRtcDtlsHandleTimeout(xRtcDtls dtls, uint64_t now_ns);

/** Delivers authentication, peer shutdown or failure once in order. */
XCAPI_LOCAL(xErrno) xRtcDtlsPollEvent(xRtcDtls dtls, xRtcDtlsEvent *out);

/** Idempotently starts an orderly transport shutdown and produces close output. */
XCAPI_LOCAL(xErrno) xRtcDtlsClose(xRtcDtls dtls, uint64_t now_ns);

/** Copies the current association state. */
XCAPI_LOCAL(xErrno) xRtcDtlsStatus(xRtcDtls dtls, xRtcDtlsState *out);

/** The SCTP payload budget after subtracting DTLS overhead from the selected MTU. */
XCAPI_LOCAL(xErrno) xRtcDtlsMaxPayload(xRtcDtls dtls, size_t *out);

/** Releases all backend, identity and queue resources, including incomplete sends. */
XCAPI_LOCAL(void) xRtcDtlsDestroy(xRtcDtls dtls);

#endif /* XRTC_DTLS_DTLS_PRIVATE_H */
