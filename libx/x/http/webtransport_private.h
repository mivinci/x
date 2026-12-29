/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XHTTP_WEBTRANSPORT_PRIVATE_H
#define XHTTP_WEBTRANSPORT_PRIVATE_H

#ifdef X_HAS_WEBTRANSPORT

#include "webtransport_settings_private.h"

#include <string.h>

#include <nghttp3/nghttp3.h>

#include <x/base/event.h>
#include <x/http/webtransport.h>

enum {
  X_WT_PENDING                  = 32,
  X_WT_DATAGRAMS                = 64,
  X_WT_DATAGRAM_ERROR           = 0x33,
  X_WT_SESSION_GONE             = 0x170d7b68,
  X_WT_BUFFERED_STREAM_REJECTED = 0x3994bd84
};

typedef struct xWtPeer     xWtPeer;
typedef struct xWtIncoming xWtIncoming;

static inline bool xWtFieldEquals(nghttp3_vec field, const char *text) {
  return field.len == strlen(text) && !memcmp(field.base, text, field.len);
}

/* Owned by the HTTP/3 driver. The pending queues cover streams which arrive
 * before CONNECT as well as streams not yet taken by the application. */
struct xWtPeer {
  nghttp3_conn *h3;
  xQuicConn     quic;
  xWebTransport session;
  xWtSettings   settings;
  int64_t       control_id;
  size_t        settings_extra;
  xWtIncoming  *head[2], *tail[2];
  size_t        pending;
  /* A server can also have ordinary HTTP requests on this connection. */
  void (*unassociated)(xWtPeer *, uint64_t id);
  /* Send the optional CLOSE capsule followed by FIN. May release the peer.
   * Before the handshake completes this cancels the attempt instead. */
  xErrno (*shutdown)(xWtPeer *, const uint8_t *, size_t);
};

typedef struct {
  uint8_t bytes[X_WT_MAX_STREAM_PREFIX];
  uint8_t len;
  uint8_t skip;
  bool    classified;
  bool    control;
} xWtProbe;

typedef struct {
  xWtCapsuleParser parser;
  bool             draining;
} xWtInput;

/* Call once on a fresh nghttp3 connection before binding QPACK. */
XCAPI_LOCAL(int) xWtBindControl(xWtPeer *peer, xQuicStream control);
XCAPI_LOCAL(uint64_t) xWtAckOffset(const xWtPeer *peer, xQuicStream stream);

/* For peer-initiated streams only. Called until classified. Returns
 * X_WT_MORE for a split prefix, X_WT_OTHER for HTTP (ready for xWtReadH3),
 * a negative nghttp3 code on failure and 1 when ownership has been transferred
 * and the driver must unlink its entry without closing the QUIC stream. */
XCAPI_LOCAL(int) xWtClassify(xWtPeer *peer, xWtProbe *probe, xQuicStream stream);
/* Read and credit one HTTP/3 span, also inspecting the peer's SETTINGS.
 * Returns 0 for success, negative nghttp3 code for failure. */
XCAPI_LOCAL(int)
xWtReadH3(xWtPeer *peer, xWtProbe *probe, xQuicStream stream, const uint8_t *data, size_t len);

/* Attach a connecting session with one application and one driver reference.
 * Call xWtDetach before releasing any peer, even if never attached. */
XCAPI_LOCAL(xWebTransport) xWtAttach(xWtPeer *peer, uint64_t id);
XCAPI_LOCAL(void) xWtReady(xWtPeer *peer);
XCAPI_LOCAL(bool) xWtFeed(xWtInput *input, const uint8_t *buf, size_t len);
XCAPI_LOCAL(void) xWtResumeInput(xWtPeer *peer, const xWtInput *early);
XCAPI_LOCAL(void) xWtSignal(xWtPeer *peer, unsigned events);
XCAPI_LOCAL(void) xWtDetach(xWtPeer *peer, xQuicError error);
/* Feed CONNECT DATA and end_stream inside the parser. Invalid capsules
 * should reset only CONNECT. Call xWtDispatch after leaving nghttp3 to
 * process a remote close. A shutdown callback may release the peer. */
XCAPI_LOCAL(bool) xWtCapsules(xWtPeer *peer, const uint8_t *buf, size_t len, bool fin);
XCAPI_LOCAL(void) xWtDispatch(xWtPeer *peer);
XCAPI_LOCAL(uint64_t) xWtSessionId(const xWtPeer *peer);

#endif /* X_HAS_WEBTRANSPORT */
#endif /* XHTTP_WEBTRANSPORT_PRIVATE_H */
