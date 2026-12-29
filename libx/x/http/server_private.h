/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * server_private.h - Internal data structures for the HTTP server
 */

#ifndef XHTTP_SERVER_PRIVATE_H
#define XHTTP_SERVER_PRIVATE_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/event.h>
#include <x/base/socket.h>
#include <x/buf/buf.h>
#include <x/buf/io.h>
#include <x/http/server.h>
#include <x/net/transport.h>
#ifdef X_HAS_HTTP3
#include <x/quic/quic.h>
#endif

#include "trace_private.h"

/* ───────────────────── Default configuration ───────────────────── */

#define XHTTP_DEFAULT_IDLE_TIMEOUT_MS 60000
#define XHTTP_DEFAULT_MAX_HEADER_SIZE 8192
#define XHTTP_WRITE_HIGH_WATER        (64 * 1024)

/* ───────────────────── Route segment (mux) ───────────────────── */

/**
 * A single segment of a route pattern, e.g. for "/users/:id/posts":
 *   segments[0] = { .text = "users", .param = NULL  }
 *   segments[1] = { .text = NULL,    .param = "id"  }
 *   segments[2] = { .text = "posts", .param = NULL  }
 */
XDEF_STRUCT(xHttpRouteSegment_) {
  const char *text;  /**< Static text, or NULL for a param segment  */
  const char *param; /**< Param name (e.g. "id"), or NULL for static */
};

/* ───────────────────── Mux route entry ───────────────────── */

XDEF_STRUCT(xHttpMuxRoute_) {
  const char                *method;        /**< HTTP method, or NULL for any */
  const char                *path;          /**< Original pattern path         */
  struct xHttpRouteSegment_ *segments;      /**< Pre-parsed segments           */
  int                        segment_count; /**< Number of segments            */
  xHttpRouteInfo             info;          /**< on_request/on_data/on_done/arg */
  struct xHttpMuxRoute_     *next;          /**< Next route in linked list     */
};

/* ───────────────────── Mux ───────────────────── */

XDEF_STRUCT(xHttpMux_) {
  struct xHttpMuxRoute_ *routes;      /**< Head of route linked list */
  struct xHttpMuxRoute_ *routes_tail; /**< Tail for O(1) append      */
};

/* ───────────────────── Route param entry (matched) ───────────────────── */

#define XHTTP_MAX_PARAMS 8

XDEF_STRUCT(xHttpParam_) {
  const char *name;      /**< Param name (points into route segment)  */
  const char *value;     /**< Param value (points into request URL)   */
  size_t      value_len; /**< Length of value (not NUL-terminated)  */
};

/* ───────────────────── Forward declarations ───────────────────── */

struct xHttpConn_;
struct xHttpStream_;

/* ───────────────────── Response header entry ───────────────────── */

XDEF_STRUCT(xHttpHeader_) {
  char                *key; /* Both strings follow the node in the same allocation. */
  char                *value;
  struct xHttpHeader_ *next;
};

/* ───────────────────── Response writer ───────────────────── */

XDEF_STRUCT(xHttpResponseWriter_) {
  int                  status_code;  /**< HTTP status code (default 200)  */
  struct xHttpHeader_ *headers;      /**< Response header linked list     */
  struct xHttpHeader_ *headers_tail; /**< Tail for O(1) append            */
  struct xHttpHeader_ *trailers;     /**< Final HTTP/2 fields in insertion order */
  struct xHttpHeader_ *trailers_tail;
  int                  sent;         /**< Whether response has been sent  */
  int                  streaming;    /**< Whether in streaming mode       */
  int                  framed;       /**< xHttpCtxTryWrite owns response framing */
  struct xHttpStream_ *stream;       /**< Back-pointer to the stream      */
  xIOBuffer           *pending;      /**< HTTP/2 DATA awaiting window credit */
  xHttpDoneFunc        on_writable;
  void                *writable_arg;
};

/* ───────────────────── Protocol handler vtable ───────────────────── */

XDEF_STRUCT(xHttpProto) {
  xHttpVersion version; /**< Negotiated protocol, independent of stream id. */
  /* Data ingestion */
  int (*on_data)(struct xHttpConn_ *conn, const char *buf, size_t len);
  int (*resume_body)(struct xHttpStream_ *stream);
  /* Connection lifecycle */
  void (*reset)(struct xHttpConn_ *conn);
  int (*shutdown)(struct xHttpConn_ *conn);
  void (*close_streams)(struct xHttpConn_ *conn);
  void (*destroy)(struct xHttpConn_ *conn);
  /* Request introspection (operates on stream) */
  const char *(*method)(struct xHttpStream_ *stream);
  /* Response serialization (protocol-specific) */
  int (*flush_frames)(struct xHttpConn_ *conn);
  int (*writable)(struct xHttpStream_ *stream);
  int (*send_response)(struct xHttpStream_ *stream, int status, struct xHttpHeader_ *headers,
                       const char *body, size_t body_len);
  int (*write_data)(struct xHttpStream_ *stream, const char *data, size_t len);
  int (*end_stream)(struct xHttpStream_ *stream);
  int (*abort_stream)(struct xHttpStream_ *stream);
  void *state; /**< Opaque protocol state (e.g. xHttpProtoH1*) */
};

/* ───────────────────── Stream (per-request state) ───────────────────── */

XDEF_STRUCT(xHttpStream_) {
  struct xHttpConn_ *conn;      /**< Back-pointer to the connection   */
  int64_t            stream_id; /**< HTTP/3 request IDs include zero. */
  void              *proto_data;

  /* Request parsing state (accumulated during parsing) */
  char   *method;        /**< Decoded :method on HTTP/2 and HTTP/3. */
  xBuffer url;           /**< Parsed URL                       */
  xBuffer headers_raw;   /**< Accumulated raw headers          */
  size_t  header_bytes;  /**< Total header bytes received      */
  bool    has_authority; /**< :authority already supplied the Host field. */

  /* Response writer for this stream */
  struct xHttpResponseWriter_ writer;

  /* Route resolution state (set during headers-complete) */
  const xHttpRouteInfo *route_info;      /**< Matched route (NULL if 404)  */
  int                   request_aborted; /**< Handler or parser stopped delivery */

  /* Route params (filled by mux resolver) */
  struct xHttpParam_ params[XHTTP_MAX_PARAMS + 1]; /**< +1 sentinel */
  int                param_count;

  /* Per-request context (built from stream state, passed to callbacks) */
  xHttpCtx ctx;

  /* Stream state */
  int         request_complete; /**< Request fully parsed          */
  int         in_body_callback;
  int         body_paused;
  xBuffer     deferred_body;        /**< Remainder of the current read or stream window */
  int         pending_error;        /**< Error status to send          */
  const char *pending_error_reason; /**< Error reason string        */

  void *user; /**< Per-request user data (set via xHttpCtxSetUser).    */
              /**< Delivered as the arg to on_data / on_done when set. */
#if X_TRACING
  xHttpTraceState trace;
#endif
};

/* ───────────────────── Connection ───────────────────── */

XDEF_STRUCT(xHttpConn_) {
  struct xHttpServer_ *server;    /**< Back-pointer to the server      */
  xSocket              sock;      /**< Async socket handle              */
  xIOBuffer            read_buf;  /**< Read buffer                      */
  xIOBuffer            write_buf; /**< Write buffer                     */

  /* Transport layer (vtable) */
  xTransport transport;      /**< Transport I/O interface          */
  int        handshake_done; /**< Whether TLS handshake is complete */
  int        tls_listener;   /**< Accepted by this server's own HTTPS listener. */

  /* Protocol handler (vtable) */
  xHttpProto proto; /**< Protocol handler interface       */

  /* Current stream (H1: single implicit stream; H2: active stream) */
  struct xHttpStream_ *stream; /**< Current/implicit stream          */

  /* Connection state */
  int      keep_alive;     /**< Whether to keep connection alive */
  int      writing;        /**< Whether we are in write mode     */
  int      write_failed;   /**< Close after the current request callback returns. */
  int      closed;         /**< Detached by close or protocol upgrade */
  unsigned dispatch_depth; /**< Parser and route callbacks still using the HTTP state */
  unsigned waiting_writers;
  unsigned active_requests; /**< H2/H3 request streams, including paused uploads. */

  /* Linked list of active connections */
  struct xHttpConn_ *prev;
  struct xHttpConn_ *next;
};

/* ───────────────────── Server ───────────────────── */

XDEF_STRUCT(xHttpServer_) {
  xEventLoop       loop;
  xTcpListener     listener;
  int              draining;
  unsigned         closing; /**< Synchronous close callbacks can destroy the server. */
  xHttpDrainedFunc on_drained;
  void            *drain_arg;

  xTcpListener tls_listener; /**< Optional HTTPS port alongside plain HTTP. */
  xTlsCtx      tls_ctx;      /**< Owned by this loop, including handed-off connections. */
#ifdef X_HAS_HTTP3
  xQuicEndpoint h3_endpoint;
  char          alt_svc[sizeof("h3=\":65535\"")];
#endif

  /* Resolver */
  xHttpResolveFunc resolve; /**< Route resolver (may be NULL)     */
  void            *router;  /**< Opaque router passed to resolve   */
#if X_TRACING
  int manual_response_trace;
#endif

  /* Active connections (doubly-linked list) */
  struct xHttpConn_ *conns;      /**< Head of active connection list    */
  struct xHttpConn_ *drain_next; /**< Iterator updated by reentrant closes. */

  /* Active WebSocket connections (doubly-linked list) */
  struct xWsConn_ *ws_conns; /**< Head of WS connection list        */
  struct xWsConn_ *ws_drain_next;
  int              drain_websockets;
  int              destroying; /**< A close callback can reenter server destruction */

  /* Configuration */
  int    idle_timeout_ms;
  size_t max_header_size;

  /* Auxiliary data (set by convenience wrappers like xWsServe) */
  void *aux_data;
  void (*aux_free)(void *);
};

/* ───────────────────── Internal functions ───────────────────── */

/* Stream lifecycle (server.c) */
static inline int xHttpStreamAcceptHeaderBytes(struct xHttpStream_ *stream, size_t len) {
  size_t limit = stream->conn->server->max_header_size;
  if (stream->header_bytes > limit || len > limit - stream->header_bytes) {
    stream->pending_error        = 431;
    stream->pending_error_reason = "Request Header Fields Too Large";
    return 0;
  }
  stream->header_bytes += len;
  return 1;
}

static inline int xHttpStreamWritable(struct xHttpStream_ *stream) {
  if (stream->conn->proto.writable) return stream->conn->proto.writable(stream);
  return xIOBufferLen(&stream->conn->write_buf) < XHTTP_WRITE_HIGH_WATER &&
         (!stream->writer.pending || xIOBufferLen(stream->writer.pending) < XHTTP_WRITE_HIGH_WATER);
}

static inline void xHttpStreamCancelWait(struct xHttpStream_ *stream) {
  if (!stream->writer.on_writable) return;
  stream->writer.on_writable  = NULL;
  stream->writer.writable_arg = NULL;
  --stream->conn->waiting_writers;
}

/* Called outside the protocol parser with the connection pinned. The
 * callback can register another wait, finish the stream or close the server. */
static inline int xHttpStreamNotifyWritable(struct xHttpStream_ *stream) {
  xHttpDoneFunc ready = stream->writer.on_writable;
  if (!ready || !xHttpStreamWritable(stream)) return 0;
  void *arg = stream->writer.writable_arg;
  xHttpStreamCancelWait(stream);
  ready(&stream->ctx, arg);
  return 1;
}

static inline void xHttpStreamNotifyClose(struct xHttpStream_ *stream) {
  if (!stream || !stream->route_info) return;
#if X_TRACING
  /* An application trace completion can reenter server teardown. Neither
   * callback may borrow the stream after the route's close hook returns. */
  xHttpTraceState trace = xHttpTraceTake(&stream->trace);
#endif
  xHttpStreamCancelWait(stream);
  const xHttpRouteInfo *route = stream->route_info;
  stream->route_info          = NULL;
  if (route->on_close) route->on_close(&stream->ctx, route->arg);
#if X_TRACING
  xHttpTraceEnd(&trace, 0);
#endif
}

/* A parser can deliver multiple chunks from one read. After a pause,
 * coalesce only bytes already covered by the read or stream window. */
static inline int xHttpStreamReceiveBody(struct xHttpStream_ *stream, const char *data,
                                         size_t len) {
  if (!len || stream->pending_error || stream->request_aborted || !stream->route_info ||
      !stream->route_info->on_data)
    return 0;

  if (stream->body_paused) {
    if (!stream->deferred_body) stream->deferred_body = xBufferCreate(len);
    if (stream->deferred_body && xBufferAppend(&stream->deferred_body, data, len) == xErrno_Ok)
      return 0;
    stream->pending_error        = 500;
    stream->pending_error_reason = "Internal Server Error";
    return -1;
  }

  void *arg                = stream->user ? stream->user : stream->route_info->arg;
  stream->in_body_callback = 1;
  int rc                   = stream->route_info->on_data(data, len, arg);
  stream->in_body_callback = 0;
  if (stream->conn->closed || stream->conn->write_failed) return -1;
  if (rc != 0) {
    stream->body_paused          = 0;
    stream->pending_error        = 413;
    stream->pending_error_reason = "Content Too Large";
  }
  return 0;
}

XCAPI(struct xHttpStream_ *) xHttpStreamCreate(struct xHttpConn_ *conn, int64_t stream_id);
XCAPI(void)                  xHttpStreamDestroy(struct xHttpStream_ *stream);
XCAPI(void)                  xHttpStreamReset(struct xHttpStream_ *stream);
XCAPI_LOCAL(int)
xHttpStreamAddField(struct xHttpStream_ *stream, const uint8_t *name, size_t namelen,
                    const uint8_t *value, size_t valuelen);
XCAPI_LOCAL(const char *) xHttpStreamAltSvc(struct xHttpStream_ *stream);

/* Connection management (server.c) */
XCAPI_LOCAL(void) xHttpServerFinishClose(struct xHttpServer_ *server);
XCAPI_LOCAL(void) xHttpConnAttach(struct xHttpServer_ *server, struct xHttpConn_ *conn);
XCAPI_LOCAL(void) xHttpConnFinishDispatch(struct xHttpConn_ *conn, int rc);
#ifdef X_HAS_HTTP3
XCAPI_LOCAL(xErrno)
xHttpProtoH3Listen(struct xHttpServer_ *server, const char *host, uint16_t port,
                   xQuicDispatcher dispatcher, size_t worker, const xTlsConf *config);
#endif
XCAPI(void) xHttpConnClose(struct xHttpConn_ *conn);
XCAPI(void) xHttpConnResetParser(struct xHttpConn_ *conn);
XCAPI(void) xHttpConnDispatchRequest(struct xHttpConn_ *conn);

/* Resolve route for a stream (called after headers-complete) */
XCAPI(void) xHttpStreamResolve(struct xHttpStream_ *stream);

/* Response helpers (server.c) */
XCAPI(void) xHttpConnSendError(struct xHttpConn_ *conn, int status_code, const char *reason);
XCAPI(void) xHttpConnFlushWrite(struct xHttpConn_ *conn);
XCAPI(void) xHttpConnTryFlush(struct xHttpConn_ *conn);

/* HTTP status reason phrase lookup */
XCAPI(const char *) xHttpStatusReason(int code);

/* Connection hijack (for WebSocket upgrade) */
XCAPI(void) xHttpConnHijack(struct xHttpConn_ *conn);

/* Internal flush helper (returns 1 if connection was closed) */
XCAPI(int) xHttpConnFlushWriteInternal(struct xHttpConn_ *conn);

/* Route parsing helpers (used by mux) */
XCAPI(int)  xHttpRouteParseSegments_(const char *path, struct xHttpRouteSegment_ **out);
XCAPI(void) xHttpRouteFreeSegments_(struct xHttpRouteSegment_ *segs, int count);
XCAPI(int)  xHttpRouteMatch_(const struct xHttpRouteSegment_ *segments, int segment_count,
                             const char *url, struct xHttpParam_ *params, int *param_count);

#endif /* XHTTP_SERVER_PRIVATE_H */
