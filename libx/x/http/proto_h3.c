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

enum {
  H3_REQUESTS         = 64,
  H3_UNI_STREAMS      = 8,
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
};

typedef struct {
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
  h3->buffered -= xIOBufferLen(&s->body);
  xQuicStreamDestroy(s->quic);
  xIOBufferDeinit(&s->body);
  xHttpStreamDestroy(s->request);
  free(s);
}

static H3Stream *add_stream(struct xHttpConn_ *conn, xQuicStream stream, bool request) {
  H3Connection *h3 = conn->proto.state;
  H3Stream     *s  = calloc(1, sizeof(*s));
  if (!s) return NULL;
  if (request) {
    s->request = xHttpStreamCreate(conn, xQuicStreamId(stream));
    if (!s->request) {
      free(s);
      return NULL;
    }
    s->request->proto_data = s;
    ++conn->active_requests;
  }
  s->quic = stream;
  s->conn = conn;
  xIOBufferInit(&s->body);
  s->next     = h3->streams;
  h3->streams = s;
  xQuicStreamSetNotify(stream, stream_event, s);
  return s;
}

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
    nghttp3_ssize consumed =
      nghttp3_conn_read_stream2(h3->session, xQuicStreamId(s->quic), buf, len, s->eof, xMonoNs());
    if (consumed < 0) return protocol_error(h3, (int)consumed);
    /* nghttp3 accepted the entire span. Its return value covers only the
     * immediately consumed framing, excluding DATA and blocked fields. */
    if (xQuicStreamAdvance(s->quic, len, (size_t)consumed) != xErrno_Ok) return -1;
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
    H3Stream            *s       = *link;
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
    xHttpStreamNotifyClose(request);
    free_stream(h3, s);
    if (conn->closed || conn->write_failed) return -1;
  }
  return 0;
}

static int h3_flush(struct xHttpConn_ *conn) {
  H3Connection *h3 = conn->proto.state;
  bool          notified;
  do {
    /* A handler can abort a sibling that finish_streams already visited.
     * Deliver those resets before offering more output to QUIC. */
    do {
      h3->pending_abort = false;
      if (finish_streams(conn) < 0) return -1;
    } while (h3->pending_abort);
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
    rc = nghttp3_conn_update_ack_offset(h3->session, xQuicStreamId(s->quic),
                                        xQuicStreamAcked(s->quic));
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
    H3Stream *s = add_stream(conn, stream, dir == xQuicDirection_Bidi);
    if (!s) {
      xQuicStreamDestroy(stream);
      return -1;
    }
    /* Drain bytes received before the observer was installed. Count
     * requests with paused input even after an early reply closed QUIC. */
    if (s->request && (conn->server->draining || conn->active_requests > H3_REQUESTS))
      s->error = NGHTTP3_H3_REQUEST_REJECTED;
    else if (read_stream(s) < 0 || conn->closed)
      return -1;
  }
}

static void connection_event(void *arg, unsigned events) {
  struct xHttpConn_ *conn = arg;
  if (events & xQuicEvent_Closed) {
    xHttpConnClose(conn);
    return;
  }
  ++conn->dispatch_depth;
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
  h3->deadline     = xTimerStart(drain_timeout, conn, drain_timeout, H3_DRAIN_TIMEOUT_MS, 0);
  if (!h3->deadline) return -1;
  return conn->dispatch_depth > 1 ? 0 : h3_flush(conn);
}

static void h3_close_streams(struct xHttpConn_ *conn) {
  H3Connection *h3 = conn->proto.state;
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
    if (!add_stream(conn, stream, false)) {
      xQuicStreamDestroy(stream);
      return -1;
    }
    ids[i] = xQuicStreamId(stream);
  }
  int rc = nghttp3_conn_bind_control_stream(h3->session, ids[0]);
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
  if (!conn || !h3 || nghttp3_conn_server_new(&h3->session, &callbacks, &settings, NULL, h3)) {
    free(conn);
    free(h3);
    xQuicConnClose(quic, NGHTTP3_H3_INTERNAL_ERROR, NULL);
    xQuicConnDestroy(quic);
    return;
  }
  h3->quic         = quic;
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
