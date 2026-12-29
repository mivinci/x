/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * HTTP/3 server. xquic owns transport streams and nghttp3 owns HTTP framing.
 * Only the HTTP callbacks below see the router and response writer.
 */

#include "server_private.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <nghttp3/nghttp3.h>

#include <x/base/time.h>

#ifdef X_HAS_WEBTRANSPORT
#include "webtransport_private.h"

#include <x/http/client_pool.h>
#endif

enum {
  H3_REQUESTS = 64,
#ifdef X_HAS_WEBTRANSPORT
  H3_UNI_STREAMS = 8 + X_WT_PENDING,
#else
  H3_UNI_STREAMS = 8,
#endif
  H3_STREAM_WINDOW    = 64 * 1024,
  H3_SEND_WINDOW      = 1024 * 1024,
  H3_STREAM_SPANS     = 64,
  H3_REQUEST_SPANS    = 1024,
  H3_DRAIN_TIMEOUT_MS = 5000
};

typedef struct H3Stream H3Stream;
struct H3Stream {
  struct xHttpConn_   *conn;
  xQuicStream          quic;
  struct xHttpStream_ *request; /* NULL for control and QPACK streams. */
  H3Stream            *next;

  /* The prefix offered to nghttp3 remains in these blocks through DATA ACKs. */
  xIOBuffer body;
  size_t    offered;
  size_t    borrowed;
  size_t    credit;
  size_t    withheld;
  uint64_t  error;
  bool      eof;
  bool      fin;
  bool      blocked;
  bool      closed;
  bool      cancelled;
  bool      omit_body;
#ifdef X_HAS_WEBTRANSPORT
  xWtProbe  probe;
  xWtInput *early;
  size_t    origin_offset, origin_len;
  size_t    authority_offset, authority_len;
  bool      webtransport;
  bool      https;
  bool      version_seen;
  bool      draft02;
  bool      resolve_connect;
  bool      origin_seen;
  bool      invalid_origin;
#endif
};

typedef struct {
#ifdef X_HAS_WEBTRANSPORT
  xWtPeer wt;
  bool    had_connect;
#endif
  nghttp3_conn *session;
  xQuicConn     quic;
  H3Stream     *streams;
  size_t        buffered;
  size_t        request_spans;
  uint64_t      max_requests;
  uint64_t      close_code;
  xTimer        deadline;
  bool          draining;
  bool          goaway;
  bool          pending_abort;
} H3Connection;

static int  h3_flush(struct xHttpConn_ *conn);
static void stream_event(void *arg, unsigned events);

static H3Stream *find_stream(H3Connection *h3, int64_t id) {
  for (H3Stream *s = h3->streams; s; s = s->next)
    if (xQuicStreamId(s->quic) == id) return s;
  return NULL;
}

static int protocol_error(H3Connection *h3, int rc) {
  h3->close_code = nghttp3_err_infer_quic_app_error_code(rc);
  return -1;
}

static void free_stream(H3Connection *h3, H3Stream *s) {
#ifdef X_HAS_WEBTRANSPORT
  free(s->early);
#endif
  h3->buffered -= xIOBufferLen(&s->body);
  xQuicStreamDestroy(s->quic);
  xIOBufferDeinit(&s->body);
  xHttpStreamDestroy(s->request);
  free(s);
}

static int start_request(H3Stream *s) {
  struct xHttpConn_ *conn = s->conn;
  s->request              = xHttpStreamCreate(conn, xQuicStreamId(s->quic));
  if (!s->request) return -1;
  s->request->proto_data = s;
  ++conn->active_requests;
  if (conn->server->draining || conn->active_requests > H3_REQUESTS)
    s->error = NGHTTP3_H3_REQUEST_REJECTED;
  return 0;
}

static H3Stream *add_stream(struct xHttpConn_ *conn, xQuicStream stream) {
  H3Connection *h3 = conn->proto.state;
  H3Stream     *s  = calloc(1, sizeof(*s));
  if (!s) return NULL;
  s->quic = stream;
  s->conn = conn;
  xIOBufferInit(&s->body);
  s->next     = h3->streams;
  h3->streams = s;
  xQuicStreamSetNotify(stream, stream_event, s);
  return s;
}

#ifdef X_HAS_WEBTRANSPORT
/* Store offsets rather than pointers because the header buffer can grow. */
static void wt_header(H3Stream *s, nghttp3_vec key, nghttp3_vec val) {
  if (xWtFieldEquals(key, ":protocol")) {
    s->webtransport = xWtFieldEquals(val, "webtransport");
  } else if (xWtFieldEquals(key, ":scheme")) {
    s->https = xWtFieldEquals(val, "https");
  } else if (xWtFieldEquals(key, ":authority")) {
    s->authority_offset = xBufferLen(s->request->headers_raw) - val.len - 2;
    s->authority_len    = val.len;
  } else if (s->webtransport && xWtFieldEquals(key, "origin")) {
    if (s->origin_seen) s->invalid_origin = true;
    s->origin_seen   = true;
    s->origin_offset = xBufferLen(s->request->headers_raw) - val.len - 2;
    s->origin_len    = val.len;
  } else if (s->webtransport && xWtFieldEquals(key, "sec-webtransport-http3-draft02")) {
    s->draft02      = !s->version_seen && xWtFieldEquals(val, "1");
    s->version_seen = true;
  }
}

static bool wt_origin(H3Stream *s, const char *allowed_origin) {
  if (!s->origin_seen || s->invalid_origin || !s->origin_len) return false;
  const char *headers = s->request->ctx.headers;
  const char *origin  = headers + s->origin_offset;
  if (allowed_origin)
    return strlen(allowed_origin) == s->origin_len &&
           !memcmp(origin, allowed_origin, s->origin_len) && xHttpClientValidOrigin(allowed_origin);
  return s->origin_len == 8 + s->authority_len && !memcmp(origin, "https://", 8) &&
         !memcmp(origin + 8, headers + s->authority_offset, s->authority_len);
}

static xErrno wt_shutdown(xWtPeer *peer, const uint8_t *buf, size_t len) {
  H3Connection *h3 = (H3Connection *)peer;
  H3Stream     *s  = find_stream(h3, (int64_t)xWtSessionId(peer));
  if (!s || s->error || s->conn->closed) return xErrno_InvalidState;
  struct xHttpConn_ *conn = s->conn;
  xHttpCtx          *ctx  = &s->request->ctx;
  /* A flush may close the request. Queue the capsule and FIN together. */
  ++conn->dispatch_depth;
  xErrno err = len ? xHttpCtxWrite(ctx, (const char *)buf, len) : xErrno_Ok;
  if (!err) err = xHttpCtxEndStream(ctx);
  int rc = !err && conn->dispatch_depth == 1 ? h3_flush(conn) : 0;
  xHttpConnFinishDispatch(conn, rc);
  return rc < 0 ? xErrno_SysError : err;
}

static xErrno wt_reject(xHttpCtx *ctx, int status, xErrno error) {
  xHttpCtxSetStatus(ctx, status);
  xErrno err = xHttpCtxSend(ctx, NULL, 0);
  return err ? err : error;
}

static void wt_unassociated(xWtPeer *peer, uint64_t id) {
  H3Connection *h3 = (H3Connection *)peer;
  H3Stream     *s  = find_stream(h3, (int64_t)id);
  if (!s || !s->request || !s->request->route_info || s->webtransport || s->eof || s->error) return;
  /* RFC 9297 section 2 scopes a datagram on an ordinary open request
   * to that request. The stream notification drives cancellation. */
  s->error = X_WT_DATAGRAM_ERROR;
  xQuicStreamStop(s->quic, s->error);
}

xErrno xWebTransportAccept(xHttpCtx *ctx, const char *allowed_origin, xWebTransport *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (!ctx || !ctx->internal_) return xErrno_InvalidArg;
  struct xHttpStream_ *request = ctx->internal_;
  struct xHttpConn_   *conn    = request->conn;
  if (conn->server->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  if (conn->closed || request->writer.sent || request->writer.streaming) return xErrno_InvalidState;
  if (ctx->http_version != xHttpVersion_H3) return wt_reject(ctx, 400, xErrno_NotSupported);
  H3Stream     *s    = request->proto_data;
  H3Connection *h3   = conn->proto.state;
  xWtPeer      *peer = &h3->wt;
  if (!s->webtransport || !s->https || !s->authority_len || !s->draft02 ||
      strcmp(ctx->method, "CONNECT") || !peer->settings.webtransport || !peer->settings.datagram ||
      !xQuicConnMaxDatagramSize(h3->quic))
    return wt_reject(ctx, 400, xErrno_NotSupported);
  if (!wt_origin(s, allowed_origin)) return wt_reject(ctx, 403, xErrno_InvalidArg);
  if (peer->session || h3->draining) return wt_reject(ctx, 503, xErrno_Busy);
  if (s->eof || s->error || (s->early && s->early->parser.closed))
    return wt_reject(ctx, 400, xErrno_InvalidState);
  xErrno err = xHttpCtxSetHeader(ctx, "sec-webtransport-http3-draft", "draft02");
  if (err) return wt_reject(ctx, 500, err);
  xWebTransport session = xWtAttach(peer, (uint64_t)request->stream_id);
  if (!session) return wt_reject(ctx, 500, xErrno_NoMemory);
  if (s->early) {
    xWtResumeInput(peer, s->early);
    free(s->early);
    s->early = NULL;
  }
  xHttpCtxSetStatus(ctx, 200);
  xWtReady(peer);
  err = xHttpCtxWrite(ctx, NULL, 0);
  if (err) {
    xWebTransportDestroy(session);
    return err;
  }
  *out = session;
  return xErrno_Ok;
}
#endif

/* nghttp3 can unblock another request while reading a QPACK stream. Always
 * charge DATA and deferred consumption to the stream named by the callback. */
static int begin_headers(nghttp3_conn *session, int64_t id, void *user, void *data) {
  (void)data;
  H3Stream *s = find_stream(user, id);
  if (!s || !s->request || nghttp3_conn_set_stream_user_data(session, id, s))
    return NGHTTP3_ERR_CALLBACK_FAILURE;
  return 0;
}

static int recv_header(nghttp3_conn *session, int64_t id, int32_t token, nghttp3_rcbuf *name,
                       nghttp3_rcbuf *value, uint8_t flags, void *user, void *data) {
  (void)session;
  (void)id;
  (void)token;
  (void)flags;
  (void)user;
  H3Stream   *s   = data;
  nghttp3_vec key = nghttp3_rcbuf_get_buf(name);
  nghttp3_vec val = nghttp3_rcbuf_get_buf(value);
  if (xHttpStreamAddField(s->request, key.base, key.len, val.base, val.len) < 0)
    return NGHTTP3_ERR_CALLBACK_FAILURE;
#ifdef X_HAS_WEBTRANSPORT
  if (!s->request->pending_error) wt_header(s, key, val);
#endif
  return 0;
}

static int recv_trailer(nghttp3_conn *session, int64_t id, int32_t token, nghttp3_rcbuf *name,
                        nghttp3_rcbuf *value, uint8_t flags, void *user, void *data) {
  (void)session;
  (void)id;
  (void)token;
  (void)flags;
  (void)user;
  H3Stream *s = data;
  /* The application still borrows the original header section. */
  if (xHttpStreamAcceptHeaderBytes(s->request, nghttp3_rcbuf_get_buf(name).len))
    xHttpStreamAcceptHeaderBytes(s->request, nghttp3_rcbuf_get_buf(value).len);
  return 0;
}

static int end_headers(nghttp3_conn *session, int64_t id, int fin, void *user, void *data) {
  (void)session;
  (void)id;
  (void)fin;
  (void)user;
  H3Stream *s = data;
  if (s->conn->server->draining) {
    s->error = NGHTTP3_H3_REQUEST_REJECTED;
    return 0;
  }
#ifdef X_HAS_WEBTRANSPORT
  if (s->webtransport) {
    /* CONNECT and the peer's control stream can arrive in either order.
     * Run the route outside nghttp3 once both header sections are known. */
    H3Connection *h3   = user;
    h3->had_connect    = true;
    s->resolve_connect = true;
    return 0;
  }
#endif
  if (!s->request->pending_error) xHttpStreamResolve(s->request);
  return s->conn->closed || s->conn->write_failed ? NGHTTP3_ERR_CALLBACK_FAILURE : 0;
}

static int recv_data(nghttp3_conn *session, int64_t id, const uint8_t *buf, size_t len, void *user,
                     void *data) {
  (void)session;
  (void)id;
  (void)user;
  H3Stream *s = data;
  if (s->error) return 0;
#ifdef X_HAS_WEBTRANSPORT
  if (s->webtransport) {
    H3Connection *h3 = user;
    if (xWtSessionId(&h3->wt) == (uint64_t)id) {
      if (!xWtCapsules(&h3->wt, buf, len, false)) s->error = NGHTTP3_H3_MESSAGE_ERROR;
    } else {
      /* Chromium sends padding capsules in the same flight as CONNECT.
       * Retain only parser state while the asynchronous route decides. */
      if (!s->early) s->early = calloc(1, sizeof(*s->early));
      if (!s->early) return NGHTTP3_ERR_CALLBACK_FAILURE;
      if (!xWtFeed(s->early, buf, len)) s->error = NGHTTP3_H3_MESSAGE_ERROR;
    }
    s->credit += len;
    return 0;
  }
#endif
  if (xHttpStreamReceiveBody(s->request, (const char *)buf, len) < 0)
    return NGHTTP3_ERR_CALLBACK_FAILURE;
  if (s->request->body_paused)
    s->withheld += len;
  else
    s->credit += len;
  return 0;
}

static int deferred_consume(nghttp3_conn *session, int64_t id, size_t len, void *user, void *data) {
  (void)session;
  H3Stream *s = data ? data : find_stream(user, id);
  if (!s) return NGHTTP3_ERR_CALLBACK_FAILURE;
  s->credit += len;
  return 0;
}

static int end_request(nghttp3_conn *session, int64_t id, void *user, void *data) {
  (void)session;
  (void)id;
  (void)user;
  H3Stream *s = data;
#ifdef X_HAS_WEBTRANSPORT
  if (s && s->webtransport) {
    H3Connection *h3 = user;
    if (xWtSessionId(&h3->wt) == (uint64_t)id && !xWtCapsules(&h3->wt, NULL, 0, true))
      s->error = NGHTTP3_H3_MESSAGE_ERROR;
    return 0;
  }
#endif
  if (s) s->request->request_complete = 1;
  return 0;
}

/* A rejection can precede begin_headers. Stop both halves of a rejected
 * request after the parser has released its borrowed receive buffer. */
static int reject_stream(nghttp3_conn *session, int64_t id, uint64_t code, void *user, void *data) {
  (void)session;
  H3Stream *s = data ? data : find_stream(user, id);
  if (s) s->error = code ? code : NGHTTP3_H3_REQUEST_CANCELLED;
  return 0;
}

static int read_stream(H3Stream *s) {
  H3Connection *h3 = s->conn->proto.state;
#ifdef X_HAS_WEBTRANSPORT
  if (!s->probe.classified) {
    bool bidi = !(xQuicStreamId(s->quic) & 2);
    int  rc   = xWtClassify(&h3->wt, &s->probe, s->quic);
    if (rc == X_WT_MORE) return 0;
    if (rc < 0 && rc != X_WT_OTHER) return protocol_error(h3, rc);
    if (rc != X_WT_OTHER) {
      /* nghttp3 only observes request streams, but its stream ID limit
       * covers every bidirectional stream including those we demultiplex. */
      if (bidi) nghttp3_conn_set_max_client_streams_bidi(h3->session, ++h3->max_requests);
      s->quic = NULL;
      return 0;
    }
    if (bidi && start_request(s) < 0) return -1;
  }
#endif
  while (!s->eof && !s->error && (!s->request || !s->request->body_paused)) {
    const uint8_t *buf;
    size_t         len;
    xErrno         rc = xQuicStreamPeek(s->quic, &buf, &len);
    if (rc == xErrno_Again) break;
    if (rc != xErrno_Ok) {
      s->error = NGHTTP3_H3_REQUEST_CANCELLED;
      break;
    }
    s->eof = len == 0;
#ifdef X_HAS_WEBTRANSPORT
    int status = xWtReadH3(&h3->wt, &s->probe, s->quic, buf, len);
    if (status) return protocol_error(h3, status);
#else
    nghttp3_ssize consumed =
      nghttp3_conn_read_stream2(h3->session, xQuicStreamId(s->quic), buf, len, s->eof, xMonoNs());
    if (consumed < 0) return protocol_error(h3, (int)consumed);
    /* nghttp3 accepted the entire span. Its return value covers only the
     * immediately consumed framing, excluding DATA and blocked fields. */
    if (xQuicStreamAdvance(s->quic, len, (size_t)consumed) != xErrno_Ok) return -1;
#endif
  }
  return 0;
}

static int h3_resume_body(struct xHttpStream_ *request) {
  H3Stream *s = request->proto_data;
  s->credit += s->withheld;
  s->withheld = 0;
  if (read_stream(s) < 0) return -1;
  return h3_flush(request->conn);
}

/* The response buffer owns both queued DATA and the prefix retained for
 * retransmission. Its blocks do not move when another chunk is appended. */
static nghttp3_ssize read_body(nghttp3_conn *session, int64_t id, nghttp3_vec *vec, size_t count,
                               uint32_t *flags, void *user, void *data) {
  (void)session;
  (void)id;
  (void)user;
  H3Stream *s    = data;
  size_t    skip = s->offered;
  size_t    used = 0;
  for (size_t i = 0; i < s->body.nrefs && used < count; ++i) {
    const xIOBufferRef *ref = &s->body.refs[i];
    if (ref->length <= skip) {
      skip -= ref->length;
      continue;
    }
    vec[used].base = (uint8_t *)ref->block->data + ref->offset + skip;
    vec[used].len  = ref->length - skip;
    s->offered += vec[used].len;
    ++used;
    skip = 0;
  }
  if (s->request->writer.sent && s->offered == xIOBufferLen(&s->body))
    *flags |= NGHTTP3_DATA_FLAG_EOF;
  else if (!used)
    return NGHTTP3_ERR_WOULDBLOCK;
  return (nghttp3_ssize)used;
}

static int ack_body(nghttp3_conn *session, int64_t id, uint64_t len, void *user, void *data) {
  (void)session;
  (void)id;
  H3Connection *h3 = user;
  H3Stream     *s  = data;
  if (len > s->offered) return NGHTTP3_ERR_CALLBACK_FAILURE;
  xIOBufferConsume(&s->body, (size_t)len);
  s->offered -= (size_t)len;
  h3->buffered -= (size_t)len;
  return 0;
}

/* A tiny DATA frame can cost multiple QUIC references. Bound these
 * independently of bytes, leaving control and QPACK their own slots. */
static bool can_borrow(const H3Connection *h3, const H3Stream *s) {
  return s->borrowed < H3_STREAM_SPANS && (!s->request || h3->request_spans < H3_REQUEST_SPANS);
}

static int h3_writable(struct xHttpStream_ *request) {
  H3Stream     *s  = request->proto_data;
  H3Connection *h3 = s->conn->proto.state;
  return !s->error && can_borrow(h3, s) && xIOBufferLen(&s->body) < XHTTP_WRITE_HIGH_WATER &&
         h3->buffered < H3_SEND_WINDOW;
}

static int queue_body(H3Stream *s, const char *body, size_t len) {
  if (!len || s->omit_body) return 0;
  H3Connection *h3 = s->conn->proto.state;
  if (!body || len > SIZE_MAX - h3->buffered) return -1;
  size_t before = xIOBufferLen(&s->body);
  xErrno rc     = xIOBufferAppend(&s->body, body, len);
  h3->buffered += xIOBufferLen(&s->body) - before;
  return rc == xErrno_Ok ? 0 : -1;
}

static nghttp3_nv field(const char *name, const char *value) {
  nghttp3_nv nv = {(uint8_t *)name, (uint8_t *)value, strlen(name), strlen(value),
                   NGHTTP3_NV_FLAG_NONE};
  return nv;
}

static int h3_send_response(struct xHttpStream_ *request, int status, struct xHttpHeader_ *headers,
                            const char *body, size_t len) {
  H3Connection *h3    = request->conn->proto.state;
  H3Stream     *s     = request->proto_data;
  size_t        count = 2;
  for (struct xHttpHeader_ *h = headers; h; h = h->next)
    ++count;
  nghttp3_nv *nv = calloc(count, sizeof(*nv));
  if (!nv) return -1;

  char code[16], length[3 * sizeof(size_t) + 1];
  snprintf(code, sizeof(code), "%d", status);
  nv[0]               = field(":status", code);
  size_t n            = 1;
  bool   allow_length = status >= 200 && status != 204;
  bool   add_length   = !request->writer.streaming && allow_length && status != 304;
  s->omit_body =
    !allow_length || status == 304 || (request->method && !strcmp(request->method, "HEAD"));
  for (struct xHttpHeader_ *h = headers; h; h = h->next) {
    for (char *p = h->key; *p; ++p)
      *p = (char)tolower((unsigned char)*p);
    if (!strcmp(h->key, "connection") || !strcmp(h->key, "keep-alive") ||
        !strcmp(h->key, "transfer-encoding") || !strcmp(h->key, "proxy-connection") ||
        !strcmp(h->key, "upgrade") || !strcmp(h->key, "te"))
      continue;
    if (!strcmp(h->key, "content-length")) {
      if (!allow_length || request->writer.framed) continue;
      add_length = false;
    }
    nv[n++] = field(h->key, h->value);
  }
  if (add_length) {
    snprintf(length, sizeof(length), "%zu", len);
    nv[n++] = field("content-length", length);
  }
  const nghttp3_data_reader reader = {read_body};
  /* A streaming writer still owns the request until EndStream, even if
   * its DATA is suppressed for a bodyless response. */
  bool send_data = request->writer.streaming || (len && !s->omit_body);
  int  rc        = nghttp3_conn_submit_response(h3->session, request->stream_id, nv, n,
                                        send_data ? &reader : NULL);
  free(nv);
  if (rc) return protocol_error(h3, rc);
  return queue_body(s, body, len);
}

static int h3_write_data(struct xHttpStream_ *request, const char *data, size_t len) {
  struct xHttpResponseWriter_ *writer = &request->writer;
  if (!writer->streaming) {
    writer->streaming = 1;
    return h3_send_response(request, writer->status_code, writer->headers, data, len);
  }
  H3Connection *h3 = request->conn->proto.state;
  if (queue_body(request->proto_data, data, len) < 0) return -1;
  return nghttp3_conn_resume_stream(h3->session, request->stream_id);
}

static int h3_end_stream(struct xHttpStream_ *request) {
  H3Connection *h3     = request->conn->proto.state;
  request->writer.sent = 1;
  return nghttp3_conn_resume_stream(h3->session, request->stream_id);
}

static int h3_abort_stream(struct xHttpStream_ *request) {
  H3Connection *h3  = request->conn->proto.state;
  H3Stream     *s   = request->proto_data;
  s->error          = NGHTTP3_H3_INTERNAL_ERROR;
  h3->pending_abort = true;
  return 0;
}

/* nghttp3 retains its encoded frames and our DATA blocks until ACK. QUIC
 * releases each borrowed span before delivering that ACK or a reset. */
static void release_span(void *arg) {
  H3Stream *s = arg;
  --s->borrowed;
  if (s->request) {
    H3Connection *h3 = s->conn->proto.state;
    --h3->request_spans;
  }
}

static int flush_output(H3Connection *h3) {
  /* A reset later in the stream list can release slots for an earlier writer. */
  for (H3Stream *s = h3->streams; s; s = s->next) {
    if (!s->blocked || s->error || !can_borrow(h3, s) || !xQuicStreamWriteCapacity(s->quic))
      continue;
    int rc = nghttp3_conn_unblock_stream(h3->session, xQuicStreamId(s->quic));
    if (rc) return protocol_error(h3, rc);
    s->blocked = false;
  }
  for (;;) {
    int64_t       id;
    int           fin;
    nghttp3_vec   vec[16];
    nghttp3_ssize count = nghttp3_conn_writev_stream(h3->session, &id, &fin, vec, 16);
    if (count < 0) return protocol_error(h3, (int)count);
    if (id == -1) return 0;
    H3Stream *s = find_stream(h3, id);
    if (!s) return -1;
    size_t accepted = 0;
    for (nghttp3_ssize i = 0; i < count; ++i) {
      if (!vec[i].len) continue;
      size_t n = 0;
      if (can_borrow(h3, s)) {
        xErrno rc = xQuicStreamWriteRef(s->quic, vec[i].base, vec[i].len, release_span, s, &n);
        if (rc != xErrno_Ok && rc != xErrno_Again) return -1;
        if (n) {
          ++s->borrowed;
          if (s->request) ++h3->request_spans;
        }
      }
      accepted += n;
      if (n < vec[i].len) {
        nghttp3_conn_block_stream(h3->session, id);
        s->blocked = true;
        break;
      }
    }
    if (fin && !s->blocked) {
      if (xQuicStreamFinish(s->quic) != xErrno_Ok) return -1;
      s->fin = true;
    }
    /* A FIN without data is itself a successful zero-byte write. */
    int rc = nghttp3_conn_add_write_offset(h3->session, id, accepted);
    if (rc) return protocol_error(h3, rc);
  }
}

static int cancel_stream(H3Connection *h3, H3Stream *s) {
  int64_t id = xQuicStreamId(s->quic);
  if (s->request) {
    nghttp3_conn_shutdown_stream_write(h3->session, id);
    int rc = nghttp3_conn_shutdown_stream_read(h3->session, id);
    if (rc) return protocol_error(h3, rc);
    if (!s->fin && !xQuicStreamWriteError(s->quic).status &&
        xQuicStreamReset(s->quic, s->error) != xErrno_Ok)
      return -1;
  }
  if (!s->eof && !xQuicStreamReadError(s->quic).status &&
      xQuicStreamStop(s->quic, s->error) != xErrno_Ok)
    return -1;
  s->cancelled = true;
  xHttpStreamNotifyClose(s->request);
  return 0;
}

/* Run application completion outside nghttp3. A reset can cancel another
 * stream in the same receive batch. A clean early reply still owes the
 * application any paused request bytes and its final on_done. */
static int finish_streams(struct xHttpConn_ *conn) {
  H3Connection *h3   = conn->proto.state;
  H3Stream    **link = &h3->streams;
  while (*link) {
    H3Stream *s = *link;
#ifdef X_HAS_WEBTRANSPORT
    if (!s->quic) {
      /* The application stream now belongs to the session's accept queue. */
      *link = s->next;
      free_stream(h3, s);
      continue;
    }
#endif
    int64_t              id      = xQuicStreamId(s->quic);
    struct xHttpStream_ *request = s->request;
    if (!s->error) {
      xQuicError read  = xQuicStreamReadError(s->quic);
      xQuicError write = xQuicStreamWriteError(s->quic);
      if (read.status || write.status) {
        if ((id & 3) == 3) return protocol_error(h3, NGHTTP3_ERR_H3_CLOSED_CRITICAL_STREAM);
        s->error = read.code ? read.code : NGHTTP3_H3_REQUEST_CANCELLED;
      }
    }
    if (!s->error && s->credit) {
      if (xQuicStreamAdvance(s->quic, 0, s->credit) != xErrno_Ok) return -1;
      s->credit = 0;
    }
#ifdef X_HAS_WEBTRANSPORT
    if (!s->error && s->resolve_connect && h3->wt.settings.done) {
      s->resolve_connect = false;
      if (!request->pending_error) xHttpStreamResolve(request);
      if (conn->closed || conn->write_failed) return -1;
      /* End the application request body now. Subsequent DATA belongs to
       * the capsule parser and CONNECT stays open for the session. */
      request->request_complete = 1;
    }
    if (s->error && xWtSessionId(&h3->wt) == (uint64_t)id) {
      xQuicError error = {.kind = xQuicError_Reset, .code = s->error, .remote = true};
      xWtDetach(&h3->wt, error);
    }
#endif
    if (!s->error && request && request->request_complete && !request->body_paused) {
      request->request_complete = 0;
      conn->stream              = request;
      xHttpConnDispatchRequest(conn);
      conn->stream = NULL;
      if (conn->closed || conn->write_failed) return -1;
    }
    if (s->error && !s->cancelled) {
      if (cancel_stream(h3, s) < 0 || conn->closed) return -1;
    }
    bool complete = s->eof && (!request || (s->closed && !request->body_paused));
#ifdef X_HAS_WEBTRANSPORT
    /* The peer may retire its dedicated connection without acknowledging
     * a final, empty FIN. Once all borrowed spans are gone, QUIC can finish
     * that FIN independently of the CONNECT request and its session slot. */
    if (s->webtransport && s->eof && s->fin) complete = true;
#endif
    if (s->borrowed || (!s->cancelled && !complete)) {
      link = &s->next;
      continue;
    }
    int rc = nghttp3_conn_close_stream(h3->session, id, s->error ? s->error : NGHTTP3_H3_NO_ERROR);
    if (rc && rc != NGHTTP3_ERR_STREAM_NOT_FOUND) return protocol_error(h3, rc);
    if (request) {
      --conn->active_requests;
      nghttp3_conn_set_max_client_streams_bidi(h3->session, ++h3->max_requests);
    }
    *link = s->next;
#ifdef X_HAS_WEBTRANSPORT
    if (xWtSessionId(&h3->wt) == (uint64_t)id) {
      xQuicError error = {.kind = xQuicError_Application, .remote = true};
      xWtDetach(&h3->wt, error);
    }
#endif
    xHttpStreamNotifyClose(request);
    free_stream(h3, s);
    if (conn->closed || conn->write_failed) return -1;
  }
  return 0;
}

static int h3_flush(struct xHttpConn_ *conn) {
  H3Connection *h3 = conn->proto.state;
#ifdef X_HAS_WEBTRANSPORT
  xWtDispatch(&h3->wt);
  if (conn->closed || conn->write_failed) return -1;
#endif
  bool notified;
  do {
    /* A handler can abort a sibling that finish_streams already visited.
     * Deliver those resets before offering more output to QUIC. */
    do {
      h3->pending_abort = false;
      if (finish_streams(conn) < 0) return -1;
    } while (h3->pending_abort);
#ifdef X_HAS_WEBTRANSPORT
    if (h3->draining && h3->had_connect && !conn->active_requests) {
      /* No response needs draining. A browser that has left the session
       * may never acknowledge QPACK instructions or a new GOAWAY. */
      h3->close_code = NGHTTP3_H3_NO_ERROR;
      xHttpConnClose(conn);
      return 0;
    }
#endif
    if (h3->draining && !h3->goaway) {
      int rc = nghttp3_conn_shutdown(h3->session);
      if (rc) return protocol_error(h3, rc);
      h3->goaway = true;
    }
    if (flush_output(h3) < 0) return -1;
    notified = false;
    for (H3Stream *s = h3->streams; conn->waiting_writers && s; s = s->next) {
      if (s->request && xHttpStreamNotifyWritable(s->request)) notified = true;
      if (conn->closed || conn->write_failed) return -1;
    }
  } while (notified);
  if (h3->draining && !xQuicConnBuffered(h3->quic)) {
    for (H3Stream *s = h3->streams; s; s = s->next)
      if (s->request || s->blocked) return 0;
    h3->close_code = NGHTTP3_H3_NO_ERROR;
    xHttpConnClose(conn);
  }
  return 0;
}

static void stream_event(void *arg, unsigned events) {
  H3Stream          *s    = arg;
  struct xHttpConn_ *conn = s->conn;
  H3Connection      *h3   = conn->proto.state;
  if (xQuicConnStatus(h3->quic) != xErrno_Ok) {
    xHttpConnClose(conn);
    return;
  }
  ++conn->dispatch_depth;
  int rc = 0;
  if (events & xQuicEvent_Closed) s->closed = true;
  if (events & xQuicEvent_Acked) {
#ifdef X_HAS_WEBTRANSPORT
    uint64_t ack = xWtAckOffset(&h3->wt, s->quic);
#else
    uint64_t ack = xQuicStreamAcked(s->quic);
#endif
    rc = nghttp3_conn_update_ack_offset(h3->session, xQuicStreamId(s->quic), ack);
    if (rc) rc = protocol_error(h3, rc);
  }
  if (!rc && (events & xQuicEvent_Readable)) rc = read_stream(s);
  if (!rc && !conn->closed) rc = h3_flush(conn);
  xHttpConnFinishDispatch(conn, rc);
}

static int accept_streams(struct xHttpConn_ *conn, xQuicDirection dir) {
  H3Connection *h3 = conn->proto.state;
  for (;;) {
    xQuicStream stream;
    xErrno      rc = xQuicConnAccept(h3->quic, dir, &stream);
    if (rc == xErrno_Again) return 0;
    if (rc != xErrno_Ok) return -1;
    H3Stream *s = add_stream(conn, stream);
    if (!s) {
      xQuicStreamDestroy(stream);
      return -1;
    }
    /* Drain bytes received before the observer was installed. Count
     * requests with paused input even after an early reply closed QUIC. */
#ifndef X_HAS_WEBTRANSPORT
    if (dir == xQuicDirection_Bidi && start_request(s) < 0) return -1;
#endif
    if (read_stream(s) < 0 || conn->closed) return -1;
  }
}

static void connection_event(void *arg, unsigned events) {
  struct xHttpConn_ *conn = arg;
  if (events & xQuicEvent_Closed) {
    xHttpConnClose(conn);
    return;
  }
  ++conn->dispatch_depth;
#ifdef X_HAS_WEBTRANSPORT
  H3Connection *h3 = conn->proto.state;
  xWtSignal(&h3->wt, events & (xQuicEvent_Writable | xQuicEvent_Datagram));
  if (!(events & xQuicEvent_Readable)) {
    xHttpConnFinishDispatch(conn, 0);
    return;
  }
#endif
  int rc = accept_streams(conn, xQuicDirection_Uni);
  if (!rc) rc = accept_streams(conn, xQuicDirection_Bidi);
  if (!rc) rc = h3_flush(conn);
  xHttpConnFinishDispatch(conn, rc);
}

static void drain_timeout(void *arg) {
  struct xHttpConn_ *conn = arg;
  H3Connection      *h3   = conn->proto.state;
  h3->deadline            = NULL;
  h3->close_code          = NGHTTP3_H3_NO_ERROR;
  xHttpConnClose(conn);
}

static int h3_shutdown(struct xHttpConn_ *conn) {
  H3Connection *h3 = conn->proto.state;
  h3->draining     = true;
#ifdef X_HAS_WEBTRANSPORT
  if (h3->wt.session && !xWebTransportStatus(h3->wt.session)) {
    H3Stream *s = find_stream(h3, (int64_t)xWtSessionId(&h3->wt));
    uint8_t   drain[X_WT_DRAIN_SIZE];
    size_t    n = xWtDrainWrite(drain, sizeof(drain));
    if (!s || xHttpCtxWrite(&s->request->ctx, (const char *)drain, n) ||
        xWebTransportClose(h3->wt.session, 0, NULL, 0))
      return -1;
  }
#endif
  h3->deadline = xTimerStart(drain_timeout, conn, drain_timeout, H3_DRAIN_TIMEOUT_MS, 0);
  if (!h3->deadline) return -1;
  return conn->dispatch_depth > 1 ? 0 : h3_flush(conn);
}

static void h3_close_streams(struct xHttpConn_ *conn) {
  H3Connection *h3 = conn->proto.state;
#ifdef X_HAS_WEBTRANSPORT
  xQuicError error = xQuicConnError(h3->quic);
  if (!error.status) error.kind = xQuicError_Local;
  xWtDetach(&h3->wt, error);
#endif
  for (H3Stream *s = h3->streams; s; s = s->next)
    xHttpStreamNotifyClose(s->request);
}

static void h3_destroy(struct xHttpConn_ *conn) {
  H3Connection *h3 = conn->proto.state;
  if (h3->deadline) xTimerStop(h3->deadline);
  /* Release ngtcp2's retransmission references before nghttp3's output
   * vectors and the application's remaining DATA blocks. */
  xQuicConnSetNotify(h3->quic, NULL, NULL);
  xQuicConnClose(h3->quic, h3->close_code, NULL);
  nghttp3_conn_del(h3->session);
  while (h3->streams) {
    H3Stream *s = h3->streams;
    h3->streams = s->next;
    free_stream(h3, s);
  }
  xQuicConnDestroy(h3->quic);
  free(h3);
}

static int open_control_streams(struct xHttpConn_ *conn) {
  H3Connection *h3 = conn->proto.state;
  int64_t       ids[3];
  for (size_t i = 0; i < 3; ++i) {
    xQuicStream stream;
    if (xQuicConnOpen(h3->quic, xQuicDirection_Uni, &stream) != xErrno_Ok)
      return protocol_error(h3, NGHTTP3_ERR_H3_STREAM_CREATION_ERROR);
    if (!add_stream(conn, stream)) {
      xQuicStreamDestroy(stream);
      return -1;
    }
    ids[i] = xQuicStreamId(stream);
  }
#ifdef X_HAS_WEBTRANSPORT
  int rc = xWtBindControl(&h3->wt, find_stream(h3, ids[0])->quic);
#else
  int rc = nghttp3_conn_bind_control_stream(h3->session, ids[0]);
#endif
  if (!rc) rc = nghttp3_conn_bind_qpack_streams(h3->session, ids[1], ids[2]);
  return rc ? protocol_error(h3, rc) : 0;
}

static void accept_connection(struct xHttpServer_ *server, xQuicConn quic) {
  static const nghttp3_callbacks callbacks = {
    .acked_stream_data = ack_body,
    .recv_data         = recv_data,
    .deferred_consume  = deferred_consume,
    .begin_headers     = begin_headers,
    .recv_header       = recv_header,
    .end_headers       = end_headers,
    .recv_trailer      = recv_trailer,
    .end_stream        = end_request,
    .stop_sending      = reject_stream,
    .reset_stream      = reject_stream,
  };
  struct xHttpConn_ *conn = calloc(1, sizeof(*conn));
  H3Connection      *h3   = calloc(1, sizeof(*h3));
  nghttp3_settings   settings;
  nghttp3_settings_default(&settings);
  if (server->max_header_size < settings.max_field_section_size)
    settings.max_field_section_size = server->max_header_size;
  settings.qpack_max_dtable_capacity = 4096;
  settings.qpack_blocked_streams     = 8;
#ifdef X_HAS_WEBTRANSPORT
  settings.enable_connect_protocol = 1;
  settings.h3_datagram             = 1;
#endif
  if (!conn || !h3 || nghttp3_conn_server_new(&h3->session, &callbacks, &settings, NULL, h3)) {
    free(conn);
    free(h3);
    xQuicConnClose(quic, NGHTTP3_H3_INTERNAL_ERROR, NULL);
    xQuicConnDestroy(quic);
    return;
  }
  h3->quic = quic;
#ifdef X_HAS_WEBTRANSPORT
  h3->wt.quic         = quic;
  h3->wt.h3           = h3->session;
  h3->wt.unassociated = wt_unassociated;
  h3->wt.shutdown     = wt_shutdown;
#endif
  h3->close_code   = NGHTTP3_H3_INTERNAL_ERROR;
  h3->max_requests = H3_REQUESTS;
  nghttp3_conn_set_max_client_streams_bidi(h3->session, h3->max_requests);
  nghttp3_conn_set_max_concurrent_streams(h3->session, H3_REQUESTS + H3_UNI_STREAMS);
  conn->proto.version       = xHttpVersion_H3;
  conn->proto.state         = h3;
  conn->proto.resume_body   = h3_resume_body;
  conn->proto.shutdown      = h3_shutdown;
  conn->proto.close_streams = h3_close_streams;
  conn->proto.destroy       = h3_destroy;
  conn->proto.flush_frames  = h3_flush;
  conn->proto.writable      = h3_writable;
  conn->proto.send_response = h3_send_response;
  conn->proto.write_data    = h3_write_data;
  conn->proto.end_stream    = h3_end_stream;
  conn->proto.abort_stream  = h3_abort_stream;
  xHttpConnAttach(server, conn);
  if (open_control_streams(conn) < 0) {
    xHttpConnClose(conn);
    return;
  }
  xQuicConnSetNotify(quic, connection_event, conn);
  connection_event(conn, xQuicEvent_Readable);
}

static void endpoint_event(void *arg, unsigned events) {
  struct xHttpServer_ *server = arg;
  if (events & xQuicEvent_Closed) {
    xQuicEndpointDestroy(server->h3_endpoint);
    server->h3_endpoint = NULL;
    return;
  }
  /* A synchronous request callback may shut down or destroy the server. */
  ++server->closing;
  xQuicConn quic;
  while (server->h3_endpoint && xQuicEndpointAccept(server->h3_endpoint, &quic) == xErrno_Ok)
    accept_connection(server, quic);
  xHttpServerFinishClose(server);
}

xErrno xHttpProtoH3Listen(struct xHttpServer_ *server, const char *host, uint16_t port,
                          xQuicDispatcher dispatcher, size_t worker, const xTlsConf *config) {
  static const char *alpn[] = {"h3", NULL};
  xTlsConf           tls    = *config;
  tls.alpn                  = alpn;
  /* Even if all uploads are paused, the peer can advance QPACK and the
   * control stream without waiting for application consumption. */
  xQuicOptions options          = {0};
  options.idle_timeout_ms       = (uint64_t)server->idle_timeout_ms;
  options.max_streams_bidi      = H3_REQUESTS;
  options.max_streams_uni       = H3_UNI_STREAMS;
  options.stream_receive_window = H3_STREAM_WINDOW;
  options.receive_window        = (H3_REQUESTS + H3_UNI_STREAMS) * H3_STREAM_WINDOW;
  options.stream_send_buffer    = XHTTP_WRITE_HIGH_WATER;
  options.send_buffer           = H3_SEND_WINDOW;
#ifdef X_HAS_WEBTRANSPORT
  options.datagram_queue = X_WT_DATAGRAMS;
#endif
  xErrno rc =
    dispatcher
      ? xQuicEndpointJoin(dispatcher, worker, &tls, &options, &server->h3_endpoint)
      : xQuicEndpointBind(host, port, xQuicRole_Server, &tls, &options, &server->h3_endpoint);
  if (rc == xErrno_Ok) {
    snprintf(server->alt_svc, sizeof(server->alt_svc), "h3=\":%u\"",
             (unsigned)xQuicEndpointPort(server->h3_endpoint));
    xQuicEndpointSetNotify(server->h3_endpoint, endpoint_event, server);
  }
  return rc;
}
