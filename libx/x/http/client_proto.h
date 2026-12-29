/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XHTTP_CLIENT_PROTO_H
#define XHTTP_CLIENT_PROTO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <x/base/io.h>
#include <x/http/client.h>
#ifdef X_HAS_HTTP3
#include <x/quic/quic.h>
#endif

#define X_HTTP_CLIENT_WINDOW  65535u
#define X_HTTP_CLIENT_STREAMS 64u
#define X_HTTP_CLIENT_HEADERS 65536u
#define X_CLIENT_IO_SIZE      16384u

typedef struct xClientConn  xClientConn;
typedef struct xClientCodec xClientCodec;

typedef struct {
  const char *name; /* Lowercase, NUL-terminated */
  const char *value;
} xClientField;

/* Keep credentials out of both the HPACK and QPACK dynamic tables. */
static inline int xClientNeverIndex(const char *name) {
  return !strcmp(name, "authorization") || !strcmp(name, "proxy-authorization") ||
         !strcmp(name, "cookie");
}

/* One attempt. The driver owns all fields except protocol_data. Fields remain
 * valid until detach returns, including during failure and cancellation. */
typedef struct {
  const char         *method;
  const char         *scheme;
  const char         *authority;
  const char         *path;   /* Origin form, absolute for an H1 forward proxy */
  const xClientField *fields; /* Prepared once per hop. Excludes Host and hop-by-hop fields.
                                Includes content-length when known. Only TE: trailers is allowed. */
  size_t         nfields;
  int            has_body;
  const uint8_t *bytes;         /* Contiguous body, otherwise pull via xClientUpload. */
  size_t         length;        /* SIZE_MAX if unknown. H1 must supply chunked framing. */
  int            close;         /* H1 Connection: close requested */
  int            h2c;           /* Offer an HTTP/1.1 Upgrade on cleartext H1 */
  size_t         receive_limit; /* Bytes retainable while paused. */
  int            paused;        /* Driver has buffered DATA */
  int            stopped;       /* Do not pull any more upload data */
  int            finished;      /* Terminal, redirect or retry queued */
  void          *protocol_data;
} xClientStream;

/* Protocol code never completes or frees user state inline. Each successful
 * submit is paired with detach, even after a fatal transport error. Capacity
 * is remaining slots (0 if draining). Negative return values indicate a fatal
 * connection error. submit returns 1 for a temporary lack of stream credit.
 * TCP input returns bytes consumed (0 to suspend), EOF has len 0. output
 * lends up to two spans until the next output call or codec destruction.
 * H1 may also borrow request storage until detach. The driver finishes short
 * writes before asking for more. QUIC uses pump instead of input/output. */
typedef struct {
  void (*destroy)(xClientCodec *codec);
  size_t (*capacity)(xClientCodec *codec);
  int (*submit)(xClientCodec *codec, xClientStream *stream);
  void (*detach)(xClientCodec *codec, xClientStream *stream, int abort);
  int (*resume_upload)(xClientCodec *codec, xClientStream *stream);
  int (*consume)(xClientCodec *codec, xClientStream *stream, size_t accepted);
  ptrdiff_t (*input)(xClientCodec *codec, const uint8_t *src, size_t len);
  int (*output)(xClientCodec *codec, xIovec out[2]);
  int (*pump)(xClientCodec *codec);
} xClientProtocol;

struct xClientCodec {
  const xClientProtocol *ops;
  xClientConn           *conn;
  int                    upgraded; /* H1 has consumed exactly the switching response */
};

XCAPI_LOCAL(xClientCodec *) xClientH1Create(xClientConn *conn);
XCAPI_LOCAL(xClientCodec *) xClientH2Create(xClientConn *conn);
XCAPI_LOCAL(int) xClientH2Settings(char *dst, size_t size);
XCAPI_LOCAL(xClientCodec *) xClientH2Upgrade(xClientConn *conn, xClientStream *stream);
#ifdef X_HAS_HTTP3
/* QUIC handle and connection notifications are owned by the driver. */
XCAPI_LOCAL(xClientCodec *) xClientH3Create(xClientConn *conn, xQuicConn quic);
#endif

/* Wake schedules a bounded pump on the next loop turn. Drain forbids new
 * streams and closes after the last detach. Both may be called from a codec. */
XCAPI_LOCAL(void) xClientWake(xClientConn *conn);
XCAPI_LOCAL(void) xClientDrain(xClientConn *conn);

/* Returns bytes read, zero for EOF, X_HTTP_READ_PAUSE or X_HTTP_READ_ABORT. */
XCAPI_LOCAL(size_t) xClientUpload(xClientStream *s, uint8_t *dst, size_t len);
XCAPI_LOCAL(void) xClientStopUpload(xClientStream *s);

/* Call Status, zero or more Header, then Headers for each response block,
 * including informational responses. After the final Headers, H2 passes
 * trailer fields to Header followed by End. Nonzero means the request has
 * stopped. For H1, reason may be NULL. The driver copies all borrowed input. */
XCAPI_LOCAL(int) xClientStatus(xClientStream *s, int status, const char *reason, size_t len);
XCAPI_LOCAL(int)
xClientHeader(xClientStream *s, const char *name, size_t nlen, const char *value, size_t vlen);
XCAPI_LOCAL(int) xClientHeaders(xClientStream *s);
/* Data returns 0 if accepted, 1 if copied for replay, -1 on termination.
 * Restore connection credit immediately, stream credit only for accepted
 * data. On replay the driver calls consume for the bytes finally accepted. */
XCAPI_LOCAL(int) xClientData(xClientStream *s, const uint8_t *data, size_t len);
XCAPI_LOCAL(void) xClientEnd(xClientStream *s);
XCAPI_LOCAL(void) xClientH2Reset(xClientStream *s, uint32_t code);
XCAPI_LOCAL(void) xClientFail(xClientStream *s, xHttpClientError code, const char *message);
/* Only when the peer guarantees it did not process this stream. */
XCAPI_LOCAL(void) xClientRefused(xClientStream *s);

#endif /* XHTTP_CLIENT_PROTO_H */
