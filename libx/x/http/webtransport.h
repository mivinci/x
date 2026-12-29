/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XHTTP_WEBTRANSPORT_H
#define XHTTP_WEBTRANSPORT_H

#ifdef X_HAS_WEBTRANSPORT

#include <stddef.h>
#include <stdint.h>

#include <x/http/server.h>
#include <x/quic/quic.h>

/** Browser-compatible WebTransport over HTTP/3. All calls, including destroy,
 * run on the event loop which created or accepted the session. */
typedef struct xWebTransport_ *xWebTransport;

XDEF_STRUCT(xWebTransportOptions) {
  const char *ca;         /**< Client PEM trust roots. NULL uses the system store. */
  const char *origin;     /**< Serialized origin. NULL selects the URL's HTTPS origin. */
  uint64_t    timeout_ms; /**< DNS through CONNECT, default 10 seconds. */
};

/** Start a dedicated connection on the current loop. Options and URL are
 * copied before return. On success the caller owns the connecting session. */
XCAPI(xErrno) xWebTransportConnect(const char *url, const xWebTransportOptions *options,
                                   xWebTransport *out);

/** Accept one extended CONNECT on an HTTP/3 route. The origin must match
 * allowed_origin exactly, or the HTTPS authority if NULL. Rejection sends
 * the HTTP error response. Success transfers a session handle to the caller. */
XCAPI(xErrno) xWebTransportAccept(xHttpCtx *ctx, const char *allowed_origin, xWebTransport *out);

/** Coalesced xQuicEvent hints, delivered outside the parser on the owner loop.
 * Try an operation before waiting. Clearing the observer suppresses pending hints. */
XCAPI(void) xWebTransportSetNotify(xWebTransport session, xQuicNotifyFunc fn, void *arg);
/** Again until ready, Ok while connected, a terminal error after closure. */
XCAPI(xErrno) xWebTransportStatus(xWebTransport session);
/** Terminal detail. Application code zero is a clean close. A rejected
 * handshake carries the HTTP response status. See CloseReason for full text. */
XCAPI(xQuicError) xWebTransportError(xWebTransport session);
/** Borrow the complete length-delimited UTF-8 close reason until destroy. */
XCAPI(const char *) xWebTransportCloseReason(xWebTransport session, size_t *len);

/** Open or take a stream. The caller owns it and uses the ordinary QUIC
 * stream operations and xQuicStreamDestroy. Closing the session terminates
 * outstanding streams. Again means the peer or transport is not ready. */
XCAPI(xErrno) xWebTransportOpen(xWebTransport session, xQuicDirection dir, xQuicStream *out);
XCAPI(xErrno) xWebTransportAcceptStream(xWebTransport session, xQuicDirection dir,
                                        xQuicStream *out);
/** Translate application errors for xQuicStreamReset and xQuicStreamStop
 * and back from xQuicStreamReadError and xQuicStreamWriteError. */
XCAPI(uint64_t) xWebTransportStreamCode(uint32_t code);
XCAPI(bool)     xWebTransportApplicationCode(uint64_t wire, uint32_t *code);

XCAPI(size_t) xWebTransportMaxDatagramSize(xWebTransport session);
/** Copy one whole unreliable message. Again means the bounded queue is full.
 * Oversize messages return InvalidArg. Empty messages are valid. */
XCAPI(xErrno) xWebTransportSendDatagram(xWebTransport session, const void *src, size_t len);
/** Again means empty. For a short buffer, return InvalidArg and the required
 * size in nread, preserving the message for a retry. */
XCAPI(xErrno) xWebTransportRecvDatagram(xWebTransport session, void *dst, size_t len,
                                        size_t *nread);

/** Send a CLOSE capsule with up to 1024 UTF-8 bytes and finish CONNECT.
 * The first close wins. Unrelated HTTP requests may continue. */
XCAPI(xErrno) xWebTransportClose(xWebTransport session, uint32_t code, const char *reason,
                                 size_t len);
/** Cancel a pending connect or close an open session and release the handle. */
XCAPI(void) xWebTransportDestroy(xWebTransport session);

#endif /* X_HAS_WEBTRANSPORT */
#endif /* XHTTP_WEBTRANSPORT_H */
