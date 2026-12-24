/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * HTTP/3 client on an established QUIC connection. Only the driver enters
 * the codec. Stream notifications coalesce work for its next pump.
 */

#include "client_proto.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <nghttp3/nghttp3.h>

#include <x/base/time.h>
#include <x/buf/io.h>

enum {
  H3_UNI_STREAMS      = 8,
  H3_UPLOAD_WINDOW    = 1024 * 1024,
  H3_STREAM_SPANS     = 64,
  H3_CONNECTION_SPANS = 1024,
  H3_PUMP_LIMIT       = 128
};

typedef enum {
  H3_UPLOAD_READY,
  H3_UPLOAD_PAUSED,   /* Wait for the driver's resume_upload. */
  H3_UPLOAD_DEFERRED, /* Wait for buffer space or the next pump. */
  H3_UPLOAD_STOPPED
} H3UploadState;

typedef enum {
  H3_REQUEST,
  H3_LOCAL_UNI,
  H3_PEER_UNI
} H3StreamKind;

typedef struct H3Stream H3Stream;

typedef struct {
  xClientCodec  base;
  xQuicConn     quic;
  nghttp3_conn *session;
  H3Stream     *streams;
  size_t        requests;
  size_t        buffered;
  size_t        borrowed;
  size_t        pulls;
  bool          draining;
  bool          failed;
  bool          destroyed;
  bool          waiting;
  xQuicStream   spare;
} H3Client;

struct H3Stream {
  H3Stream      *next;
  H3Client      *client;
  xQuicStream    quic;
  int64_t        id;
  H3StreamKind   kind;
  xClientStream *request; /* NULL on unidirectional streams and after detach. */
  xIOBuffer      upload;
  size_t         remaining;
  size_t         borrowed;
  uint64_t       acked;
  size_t         credit;
  size_t         withheld;
  size_t         header_bytes;
  int            status;
  uint64_t       error;
  H3UploadState  source;
  bool           blocked;
  bool           final_headers;
  bool           fin;
  bool           eof;
  bool           ended;
};

static H3Stream *find_stream(H3Client *h3, int64_t id) {
  for (H3Stream *s = h3->streams; s; s = s->next)
    if (s->id == id) return s;
  return NULL;
}

static bool active(const H3Stream *s) {
  return s->request && !s->request->finished && !s->error && !s->ended;
}

static void stream_event(void *arg, unsigned events) {
  (void)events;
  H3Stream *s = arg;
  xClientWake(s->client->base.conn);
}

static H3Stream *add_stream(H3Client *h3, xQuicStream stream, H3StreamKind kind) {
  H3Stream *s = calloc(1, sizeof(*s));
  if (!s) {
    xQuicStreamDestroy(stream);
    return NULL;
  }
  s->client = h3;
  s->quic   = stream;
  s->id     = xQuicStreamId(stream);
  s->kind   = kind;
  xIOBufferInit(&s->upload);
  s->next     = h3->streams;
  h3->streams = s;
  xQuicStreamSetNotify(stream, stream_event, s);
  return s;
}

static void free_client(H3Client *h3) {
  nghttp3_conn_del(h3->session);
  while (h3->streams) {
    H3Stream *s = h3->streams;
    h3->streams = s->next;
    xIOBufferDeinit(&s->upload);
    free(s);
  }
  free(h3);
}

/* A queued FIN can outlive both detach and destroy. QUIC still borrows
 * nghttp3's framing and our DATA until it ACKs or discards the last span.
 * The storage finalizer never calls QUIC or touches the driver. */
static void release_span(void *arg) {
  H3Stream *s  = arg;
  H3Client *h3 = s->client;
  --s->borrowed;
  --h3->borrowed;
  if (h3->destroyed && !h3->borrowed) free_client(h3);
}

static void h3_destroy(xClientCodec *codec) {
  H3Client *h3 = (H3Client *)codec;
  xQuicStreamDestroy(h3->spare);
  for (H3Stream *s = h3->streams; s; s = s->next) {
    xQuicStreamSetNotify(s->quic, NULL, NULL);
    xQuicStreamDestroy(s->quic);
  }
  h3->destroyed = true;
  if (!h3->borrowed) free_client(h3);
}

static int recv_header(nghttp3_conn *session, int64_t id, int32_t token, nghttp3_rcbuf *name,
                       nghttp3_rcbuf *value, uint8_t flags, void *user, void *data) {
  (void)session;
  (void)id;
  (void)flags;
  (void)user;
  H3Stream *s = data;
  if (!active(s)) return 0;
  nghttp3_vec key = nghttp3_rcbuf_get_buf(name);
  nghttp3_vec val = nghttp3_rcbuf_get_buf(value);
  /* SETTINGS_MAX_FIELD_SECTION_SIZE counts decoded fields, including
   * pseudo-headers and indexed repetitions, plus 32 bytes per field. */
  size_t bytes = key.len + val.len + 32;
  if (bytes > X_HTTP_CLIENT_HEADERS - s->header_bytes) {
    s->error = NGHTTP3_H3_EXCESSIVE_LOAD;
    xClientFail(s->request, xHttpClientError_Protocol, "HTTP/3 response headers too large");
    return 0;
  }
  bool first = !s->header_bytes;
  s->header_bytes += bytes;
  if (s->final_headers) return 0; /* Trailers count against their own field section limit. */
  int rc;
  if (first) {
    if (token != NGHTTP3_QPACK_TOKEN__STATUS || val.len != 3) {
      s->error = NGHTTP3_H3_MESSAGE_ERROR;
      xClientFail(s->request, xHttpClientError_Protocol, "Missing or invalid HTTP/3 status");
      return 0;
    }
    /* nghttp3 has validated the three decimal digits. */
    s->status = (val.base[0] - '0') * 100 + (val.base[1] - '0') * 10 + val.base[2] - '0';
    rc        = xClientStatus(s->request, s->status, NULL, 0);
  } else {
    rc =
      xClientHeader(s->request, (const char *)key.base, key.len, (const char *)val.base, val.len);
  }
  if (rc) s->error = NGHTTP3_H3_REQUEST_CANCELLED;
  return 0;
}

static int end_headers(nghttp3_conn *session, int64_t id, int fin, void *user, void *data) {
  (void)session;
  (void)id;
  (void)fin;
  (void)user;
  H3Stream *s      = data;
  s->header_bytes  = 0;
  s->final_headers = s->status >= 200;
  if (active(s) && xClientHeaders(s->request)) s->error = NGHTTP3_H3_REQUEST_CANCELLED;
  return 0;
}

/* Decoding QPACK instructions may deliver DATA and deferred framing for
 * several other streams. Credit always belongs to the named stream. */
static int recv_data(nghttp3_conn *session, int64_t id, const uint8_t *buf, size_t len, void *user,
                     void *data) {
  (void)session;
  (void)id;
  (void)user;
  H3Stream *s = data;
  if (!active(s)) return 0;
  int rc = xClientData(s->request, buf, len);
  if (rc < 0)
    s->error = NGHTTP3_H3_REQUEST_CANCELLED;
  else if (rc)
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

static int end_response(nghttp3_conn *session, int64_t id, void *user, void *data) {
  (void)session;
  (void)id;
  (void)user;
  H3Stream *s = data;
  if (active(s)) {
    s->ended = true;
    xClientEnd(s->request);
  }
  return 0;
}

static int reject_stream(nghttp3_conn *session, int64_t id, uint64_t code, void *user, void *data) {
  (void)session;
  H3Stream *s = data ? data : find_stream(user, id);
  if (!s) return NGHTTP3_ERR_CALLBACK_FAILURE;
  if (active(s)) xClientFail(s->request, xHttpClientError_H3, "HTTP/3 stream rejected by nghttp3");
  s->error = code ? code : NGHTTP3_H3_REQUEST_CANCELLED;
  return 0;
}

static void refused(H3Stream *s) {
  s->error = NGHTTP3_H3_REQUEST_CANCELLED;
  if (s->status)
    xClientFail(s->request, xHttpClientError_H3, "HTTP/3 refusal after response started");
  else
    xClientRefused(s->request);
}

static int goaway(nghttp3_conn *session, int64_t id, void *user) {
  (void)session;
  H3Client *h3 = user;
  if (!h3->draining) {
    h3->draining = true;
    xClientDrain(h3->base.conn);
  }
  /* Later GOAWAY frames may lower the first rejected stream ID. */
  for (H3Stream *s = h3->streams; s; s = s->next)
    if (active(s) && s->id >= id) refused(s);
  return 0;
}

/* Read into the tail of a stable block. Only acknowledged DATA leaves the
 * chain, even when the application no longer owns the original C buffer. */
static size_t upload_room(const H3Stream *s) {
  size_t room     = X_HTTP_CLIENT_WINDOW - xIOBufferLen(&s->upload);
  size_t total    = H3_UPLOAD_WINDOW - s->client->buffered;
  size_t writable = xQuicStreamWriteCapacity(s->quic);
  if (room > total) room = total;
  if (room > writable) room = writable;
  return room;
}

static ssize_t pull_upload(void *arg, void *dst, size_t len) {
  H3Stream *s    = arg;
  size_t    room = upload_room(s);
  if (len > room) len = room;
  if (len > s->remaining) len = s->remaining;
  size_t n = len ? xClientUpload(s->request, dst, len) : 0;
  if (s->request->finished || s->request->stopped) return 0;
  if (n == X_HTTP_READ_PAUSE) {
    s->source = H3_UPLOAD_PAUSED;
    return 0;
  }
  if (n == X_HTTP_READ_ABORT) {
    xClientFail(s->request, xHttpClientError_Aborted, "HTTP/3 upload aborted");
    s->error = NGHTTP3_H3_REQUEST_CANCELLED;
    return 0;
  }
  if (n > len || (!n && s->remaining != SIZE_MAX && s->remaining)) {
    xClientFail(s->request, xHttpClientError_Read, "Invalid HTTP/3 upload length");
    s->error = NGHTTP3_H3_REQUEST_CANCELLED;
    return 0;
  }
  if (s->remaining != SIZE_MAX) s->remaining -= n;
  return (ssize_t)n;
}

static nghttp3_ssize read_body(nghttp3_conn *session, int64_t id, nghttp3_vec *vec, size_t count,
                               uint32_t *flags, void *user, void *data) {
  (void)session;
  (void)id;
  (void)count;
  H3Client *h3 = user;
  H3Stream *s  = data;
  if (!active(s) || s->source != H3_UPLOAD_READY) return NGHTTP3_ERR_WOULDBLOCK;
  if (s->request->stopped) {
    *flags |= NGHTTP3_DATA_FLAG_EOF;
    return 0;
  }
  if (h3->pulls >= H3_PUMP_LIMIT || !upload_room(s)) {
    s->source = H3_UPLOAD_DEFERRED;
    return NGHTTP3_ERR_WOULDBLOCK;
  }
  ++h3->pulls;
  ssize_t n = xIOBufferReadWith(&s->upload, pull_upload, s);
  if (n < 0) {
    s->error = NGHTTP3_H3_INTERNAL_ERROR;
    xClientFail(s->request, xHttpClientError_NoMemory, "HTTP/3 upload buffer allocation failed");
    return NGHTTP3_ERR_WOULDBLOCK;
  }
  h3->buffered += (size_t)n;
  if (!active(s) || s->source == H3_UPLOAD_PAUSED) return NGHTTP3_ERR_WOULDBLOCK;
  if (!n || !s->remaining) *flags |= NGHTTP3_DATA_FLAG_EOF;
  if (!n) return 0;
  const xIOBufferRef *tail = &s->upload.refs[s->upload.nrefs - 1];
  vec[0].base              = (uint8_t *)tail->block->data + tail->offset + tail->length - n;
  vec[0].len               = (size_t)n;
  return 1;
}

static int ack_body(nghttp3_conn *session, int64_t id, uint64_t len, void *user, void *data) {
  (void)session;
  (void)id;
  H3Client *h3 = user;
  H3Stream *s  = data;
  if (len > xIOBufferLen(&s->upload)) return NGHTTP3_ERR_CALLBACK_FAILURE;
  xIOBufferConsume(&s->upload, (size_t)len);
  h3->buffered -= (size_t)len;
  return 0;
}

static int h3_resume_upload(xClientCodec *codec, xClientStream *request) {
  H3Client *h3 = (H3Client *)codec;
  H3Stream *s  = request->protocol_data;
  if (h3->failed) return -1;
  if (s && s->source == H3_UPLOAD_PAUSED) s->source = H3_UPLOAD_DEFERRED;
  return 0;
}

static int h3_consume(xClientCodec *codec, xClientStream *request, size_t accepted) {
  H3Client *h3 = (H3Client *)codec;
  H3Stream *s  = request->protocol_data;
  if (h3->failed || !s || accepted > s->withheld) return -1;
  s->withheld -= accepted;
  /* A reset already refunded all outstanding credit. A final replay
   * can be followed by detach before the next pump. */
  if (accepted && !xQuicStreamReadError(s->quic).status &&
      xQuicStreamAdvance(s->quic, 0, accepted) != xErrno_Ok)
    return -1;
  return 0;
}

static size_t h3_capacity(xClientCodec *codec) {
  H3Client *h3 = (H3Client *)codec;
  if (h3->failed || h3->draining || h3->waiting) return 0;
  return X_HTTP_CLIENT_STREAMS - h3->requests;
}

/* xquic reports peer MAX_STREAMS exhaustion through Open. After Again
 * reserve the first available stream before advertising capacity again. */
static int reserve_request(H3Client *h3) {
  if (h3->spare) return 0;
  xErrno rc   = xQuicConnOpen(h3->quic, xQuicDirection_Bidi, &h3->spare);
  h3->waiting = rc == xErrno_Again;
  if (h3->waiting) return 1;
  return rc == xErrno_Ok ? 0 : -1;
}

static nghttp3_nv field(const char *name, const char *value) {
  nghttp3_nv nv = {(uint8_t *)name, (uint8_t *)value, strlen(name), strlen(value),
                   NGHTTP3_NV_FLAG_NONE};
  if (xClientNeverIndex(name)) nv.flags = NGHTTP3_NV_FLAG_NEVER_INDEX;
  return nv;
}

static int h3_submit(xClientCodec *codec, xClientStream *request) {
  H3Client *h3 = (H3Client *)codec;
  if (!h3_capacity(codec)) return 1;
  int rc = reserve_request(h3);
  if (rc) return rc;
  if (request->nfields > SIZE_MAX / sizeof(nghttp3_nv) - 4) return -1;
  nghttp3_nv  local[16];
  nghttp3_nv *fields = local;
  if (request->nfields + 4 > sizeof(local) / sizeof(local[0])) {
    fields = malloc((request->nfields + 4) * sizeof(*fields));
    if (!fields) return -1;
  }
  fields[0] = field(":method", request->method);
  fields[1] = field(":scheme", request->scheme);
  fields[2] = field(":authority", request->authority);
  fields[3] = field(":path", request->path);
  for (size_t i = 0; i < request->nfields; ++i)
    fields[4 + i] = field(request->fields[i].name, request->fields[i].value);

  H3Stream *s                      = add_stream(h3, h3->spare, H3_REQUEST);
  h3->spare                        = NULL;
  const nghttp3_data_reader reader = {read_body};
  if (s)
    rc = nghttp3_conn_submit_request(h3->session, s->id, fields, 4 + request->nfields,
                                     request->has_body ? &reader : NULL, s);
  if (fields != local) free(fields);
  if (!s || rc) {
    h3->failed = true;
    return -1;
  }
  s->request             = request;
  s->remaining           = request->length;
  request->protocol_data = s;
  ++h3->requests;
  return 0;
}

static void h3_detach(xClientCodec *codec, xClientStream *request, int abort) {
  H3Client *h3 = (H3Client *)codec;
  H3Stream *s  = request->protocol_data;
  if (!s) return;
  request->protocol_data = NULL;
  s->request             = NULL;
  if (h3->failed) return;
  if (!s->error) s->error = abort || !s->ended ? NGHTTP3_H3_REQUEST_CANCELLED : NGHTTP3_H3_NO_ERROR;

  /* A response may finish before the upload. Reset only an open sender
   * and never discard a response while waiting for the driver to replay it. */
  nghttp3_conn_shutdown_stream_write(h3->session, s->id);
  if (!s->ended && nghttp3_conn_shutdown_stream_read(h3->session, s->id)) h3->failed = true;
  if (!s->fin && !xQuicStreamWriteError(s->quic).status &&
      xQuicStreamReset(s->quic, s->error) != xErrno_Ok)
    h3->failed = true;
  if (!s->eof && !xQuicStreamReadError(s->quic).status &&
      xQuicStreamStop(s->quic, s->error) != xErrno_Ok)
    h3->failed = true;
}

static int accept_streams(H3Client *h3) {
  xQuicStream stream;
  xErrno      rc = xQuicConnAccept(h3->quic, xQuicDirection_Bidi, &stream);
  if (rc == xErrno_Ok) xQuicStreamDestroy(stream);
  if (rc != xErrno_Again) return -1; /* HTTP/3 forbids server-initiated bidirectional streams. */
  for (;;) {
    rc = xQuicConnAccept(h3->quic, xQuicDirection_Uni, &stream);
    if (rc == xErrno_Again) return 0;
    if (rc || !add_stream(h3, stream, H3_PEER_UNI)) return -1;
  }
}

static int read_stream(H3Stream *s, size_t *budget) {
  while (*budget && !s->eof && !s->error) {
    const uint8_t *buf;
    size_t         len;
    xErrno         rc = xQuicStreamPeek(s->quic, &buf, &len);
    if (rc == xErrno_Again) break;
    if (rc) return -1;
    if (len && s->request && s->request->paused) break;
    --*budget;
    s->eof = !len;
    nghttp3_ssize consumed =
      nghttp3_conn_read_stream2(s->client->session, s->id, buf, len, s->eof, xMonoNs());
    if (consumed < 0) return -1;
    /* The entire span has been parsed or buffered by nghttp3. Its result
     * excludes DATA and any bytes still blocked on QPACK. */
    if (xQuicStreamAdvance(s->quic, len, (size_t)consumed) != xErrno_Ok) return -1;
  }
  return 0;
}

/* Handle resets before parsing. A QPACK update can otherwise wake a reset
 * request whose buffered input and receive credit QUIC already discarded. */
static int check_stream(H3Client *h3, H3Stream *s) {
  if (s->kind != H3_PEER_UNI) {
    uint64_t acked = xQuicStreamAcked(s->quic);
    if (acked != s->acked) {
      if (nghttp3_conn_update_ack_offset(h3->session, s->id, acked)) return -1;
      s->acked = acked;
    }
    xQuicError write = xQuicStreamWriteError(s->quic);
    if (write.status && s->source != H3_UPLOAD_STOPPED) {
      if (s->kind == H3_LOCAL_UNI) return -1; /* Control and QPACK streams are critical. */
      nghttp3_conn_shutdown_stream_write(h3->session, s->id);
      s->source = H3_UPLOAD_STOPPED;
      if (active(s)) {
        if (write.remote && write.code == NGHTTP3_H3_REQUEST_REJECTED)
          refused(s);
        else
          xClientStopUpload(s->request);
      }
    }
  }
  if (s->error || s->kind == H3_LOCAL_UNI) return 0;
  xQuicError read = xQuicStreamReadError(s->quic);
  if (!read.status) return 0;
  if (active(s)) {
    if (read.remote && read.code == NGHTTP3_H3_REQUEST_REJECTED)
      refused(s);
    else if (read.code == NGHTTP3_H3_NO_ERROR)
      xClientFail(s->request, xHttpClientError_Truncated, "HTTP/3 reset before end of response");
    else
      xClientFail(s->request, xHttpClientError_H3, "HTTP/3 response stream reset");
  }
  s->error = NGHTTP3_H3_REQUEST_CANCELLED;
  return 0;
}

static int finish_streams(H3Client *h3) {
  H3Stream **link = &h3->streams;
  while (*link) {
    H3Stream *s = *link;
    if (!s->error && s->credit) {
      if (xQuicStreamAdvance(s->quic, 0, s->credit) != xErrno_Ok) return -1;
      s->credit = 0;
    }
    if (s->request || s->borrowed || (!s->error && !s->eof)) {
      link = &s->next;
      continue;
    }
    if (s->kind == H3_PEER_UNI && s->error && !s->eof && !xQuicStreamReadError(s->quic).status &&
        xQuicStreamStop(s->quic, s->error) != xErrno_Ok)
      return -1;
    int rc = nghttp3_conn_close_stream(h3->session, s->id, s->error);
    if (rc && rc != NGHTTP3_ERR_STREAM_NOT_FOUND) return -1;
    if (s->kind == H3_REQUEST) --h3->requests;
    h3->buffered -= xIOBufferLen(&s->upload);
    *link = s->next;
    xQuicStreamDestroy(s->quic);
    xIOBufferDeinit(&s->upload);
    free(s);
  }
  return 0;
}

/* Cap references as well as bytes for producers returning tiny chunks.
 * Leave the control and QPACK streams independent of the request limit. */
static bool can_borrow(const H3Stream *s) {
  return s->borrowed < H3_STREAM_SPANS &&
         (s->kind == H3_LOCAL_UNI || s->client->borrowed < H3_CONNECTION_SPANS);
}

static int prepare_output(H3Client *h3) {
  for (H3Stream *s = h3->streams; s; s = s->next) {
    if (s->fin || s->source == H3_UPLOAD_STOPPED || s->kind == H3_PEER_UNI) continue;
    /* An early refusal can finish an unknown-length body with FIN. A
     * short Content-Length would invalidate the request, so leave that
     * half for detach to reset after the response arrives. */
    if (s->kind == H3_REQUEST &&
        (!active(s) || (s->request->stopped && s->remaining != SIZE_MAX))) {
      nghttp3_conn_shutdown_stream_write(h3->session, s->id);
      s->source = H3_UPLOAD_STOPPED;
      continue;
    }
    if (s->blocked && can_borrow(s) && xQuicStreamWriteCapacity(s->quic)) {
      if (nghttp3_conn_unblock_stream(h3->session, s->id)) return -1;
      s->blocked = false;
    }
    if (!s->request || s->blocked || s->source == H3_UPLOAD_READY) continue;
    if (s->request->stopped || (s->source == H3_UPLOAD_DEFERRED && upload_room(s))) {
      if (nghttp3_conn_resume_stream(h3->session, s->id)) return -1;
      s->source = H3_UPLOAD_READY;
    }
  }
  return 0;
}

static int flush_output(H3Client *h3) {
  if (prepare_output(h3)) return -1;
  h3->pulls = 0;
  for (size_t turn = 0; turn < H3_PUMP_LIMIT; ++turn) {
    int64_t       id;
    int           fin;
    nghttp3_vec   vec[16];
    nghttp3_ssize count = nghttp3_conn_writev_stream(h3->session, &id, &fin, vec, 16);
    if (count < 0) return -1;
    if (id == -1) {
      if (h3->pulls >= H3_PUMP_LIMIT) xClientWake(h3->base.conn);
      return 0;
    }
    H3Stream *s = find_stream(h3, id);
    if (!s) return -1;
    size_t accepted = 0;
    for (nghttp3_ssize i = 0; i < count; ++i) {
      if (!vec[i].len) continue;
      size_t n = 0;
      if (can_borrow(s)) {
        xErrno rc = xQuicStreamWriteRef(s->quic, vec[i].base, vec[i].len, release_span, s, &n);
        if (rc != xErrno_Ok && rc != xErrno_Again) return -1;
        if (n) {
          ++s->borrowed;
          ++h3->borrowed;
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
    /* An accepted FIN can advance the stream with no accompanying bytes. */
    if (nghttp3_conn_add_write_offset(h3->session, id, accepted)) return -1;
  }
  xClientWake(h3->base.conn);
  return 0;
}

static int open_control_streams(H3Client *h3) {
  int64_t ids[3];
  for (size_t i = 0; i < 3; ++i) {
    xQuicStream stream;
    if (xQuicConnOpen(h3->quic, xQuicDirection_Uni, &stream) != xErrno_Ok) return -1;
    H3Stream *s = add_stream(h3, stream, H3_LOCAL_UNI);
    if (!s) return -1;
    ids[i] = s->id;
  }
  if (nghttp3_conn_bind_control_stream(h3->session, ids[0])) return -1;
  return nghttp3_conn_bind_qpack_streams(h3->session, ids[1], ids[2]);
}

static int pump(H3Client *h3) {
  if (xQuicConnStatus(h3->quic) != xErrno_Ok || accept_streams(h3)) return -1;
  for (H3Stream *s = h3->streams; s; s = s->next)
    if (check_stream(h3, s)) return -1;

  size_t budget = H3_PUMP_LIMIT;
  for (H3Stream *s = h3->streams; s; s = s->next)
    if (s->kind == H3_PEER_UNI && read_stream(s, &budget)) return -1;
  for (H3Stream *s = h3->streams; s; s = s->next)
    if (active(s) && read_stream(s, &budget)) return -1;
  if (!budget) xClientWake(h3->base.conn);

  if (finish_streams(h3)) return -1;
  if (h3->waiting && !h3->draining && reserve_request(h3) < 0) return -1;
  return flush_output(h3);
}

static int h3_pump(xClientCodec *codec) {
  H3Client *h3 = (H3Client *)codec;
  /* A fatal parser error permits only nghttp3_conn_del, including while
   * the driver detaches the remaining requests. */
  if (!h3->failed && pump(h3)) h3->failed = true;
  return h3->failed ? -1 : 0;
}

xClientCodec *xClientH3Create(xClientConn *conn, xQuicConn quic) {
  static const xClientProtocol protocol = {
    .destroy       = h3_destroy,
    .capacity      = h3_capacity,
    .submit        = h3_submit,
    .detach        = h3_detach,
    .resume_upload = h3_resume_upload,
    .consume       = h3_consume,
    .pump          = h3_pump,
  };
  static const nghttp3_callbacks callbacks = {
    .acked_stream_data = ack_body,
    .recv_data         = recv_data,
    .deferred_consume  = deferred_consume,
    .recv_header       = recv_header,
    .end_headers       = end_headers,
    .recv_trailer      = recv_header,
    .stop_sending      = reject_stream,
    .end_stream        = end_response,
    .reset_stream      = reject_stream,
    .shutdown          = goaway,
  };
  H3Client *h3 = calloc(1, sizeof(*h3));
  if (!h3) return NULL;
  h3->base.ops  = &protocol;
  h3->base.conn = conn;
  h3->quic      = quic;
  nghttp3_settings settings;
  nghttp3_settings_default(&settings);
  settings.max_field_section_size    = X_HTTP_CLIENT_HEADERS;
  settings.qpack_max_dtable_capacity = 4096;
  settings.qpack_blocked_streams     = H3_UNI_STREAMS;
  if (nghttp3_conn_client_new(&h3->session, &callbacks, &settings, NULL, h3)) {
    free(h3);
    return NULL;
  }
  nghttp3_conn_set_max_concurrent_streams(h3->session, X_HTTP_CLIENT_STREAMS + H3_UNI_STREAMS);
  if (open_control_streams(h3)) {
    h3_destroy(&h3->base);
    return NULL;
  }
  return &h3->base;
}
