/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * proto_h2.c - HTTP/2 protocol handler implementation (nghttp2)
 */

#include "proto_h2.h"

#include "server_private.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <nghttp2/nghttp2.h>

#include <x/base/log.h>

/* ═══════════════════════════════════════════════════════════════════════════
 *  Internal state for HTTP/2 protocol handler
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* The session owns the protocol state, while the server owns the C
 * callbacks and their per-stream buffers, even on an abrupt disconnect. */
XDEF_STRUCT(xH2StreamData) {
  struct xHttpStream_ *stream;
  char                *method;
  xIOBuffer            stream_buf;
  size_t               withheld;
  int                  closed;
  xH2StreamData       *next;
};

XDEF_STRUCT(xHttpProtoH2) {
  nghttp2_session *session;
  xH2StreamData   *streams;
  xH2StreamData  **tail;
  int              has_closed_streams;
};

/* ═══════════════════════════════════════════════════════════════════════════
 *  nghttp2 callbacks
 * ═══════════════════════════════════════════════════════════════════════════
 */

static ssize_t h2_send_callback(nghttp2_session *session, const uint8_t *data, size_t length,
                                int flags, void *user_data) {
  (void)session;
  (void)flags;
  struct xHttpConn_ *conn = (struct xHttpConn_ *)user_data;
  if (xIOBufferAppend(&conn->write_buf, data, length) != xErrno_Ok)
    return NGHTTP2_ERR_CALLBACK_FAILURE;
  return (ssize_t)length;
}

static int h2_on_begin_headers_callback(nghttp2_session *session, const nghttp2_frame *frame,
                                        void *user_data) {
  struct xHttpConn_ *conn = (struct xHttpConn_ *)user_data;

  if (frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST) {
    return 0;
  }
  /* A handler can initiate shutdown in the middle of a receive batch.
   * The queued GOAWAY will tell the peer which streams to retry. */
  if (conn->server->draining) return 0;

  struct xHttpStream_ *stream = xHttpStreamCreate(conn, frame->hd.stream_id);
  if (!stream) {
    return NGHTTP2_ERR_CALLBACK_FAILURE;
  }

  xH2StreamData *sd = (xH2StreamData *)calloc(1, sizeof(xH2StreamData));
  if (!sd) {
    xHttpStreamDestroy(stream);
    return NGHTTP2_ERR_CALLBACK_FAILURE;
  }
  if (nghttp2_session_set_stream_user_data(session, frame->hd.stream_id, sd) != 0) {
    xHttpStreamDestroy(stream);
    free(sd);
    return NGHTTP2_ERR_CALLBACK_FAILURE;
  }
  sd->stream = stream;
  xIOBufferInit(&sd->stream_buf);
  stream->writer.pending = &sd->stream_buf;
  xHttpProtoH2 *h2 = (xHttpProtoH2 *)conn->proto.state;
  *h2->tail        = sd;
  h2->tail         = &sd->next;
  return 0;
}

static int h2_on_header_callback(nghttp2_session *session, const nghttp2_frame *frame,
                                 const uint8_t *name, size_t namelen, const uint8_t *value,
                                 size_t valuelen, uint8_t flags, void *user_data) {
  (void)flags;
  (void)user_data;

  if (frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST) {
    return 0;
  }

  xH2StreamData *sd =
    (xH2StreamData *)nghttp2_session_get_stream_user_data(session, frame->hd.stream_id);
  if (!sd) return 0;

  struct xHttpStream_ *stream = sd->stream;

  if (stream->pending_error || !xHttpStreamAcceptHeaderBytes(stream, namelen) ||
      !xHttpStreamAcceptHeaderBytes(stream, valuelen))
    return 0;

  if (namelen > 0 && name[0] == ':') {
    if (namelen == 7 && memcmp(name, ":method", 7) == 0) {
      free(sd->method);
      sd->method = strndup((const char *)value, valuelen);
    } else if (namelen == 5 && memcmp(name, ":path", 5) == 0) {
      if (!stream->url) stream->url = xBufferCreate(256);
      if (!stream->url) return NGHTTP2_ERR_CALLBACK_FAILURE;
      xBufferReset(stream->url);
      if (xBufferAppend(&stream->url, (const char *)value, valuelen) != xErrno_Ok)
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
  } else {
    if (!stream->headers_raw) stream->headers_raw = xBufferCreate(512);
    if (!stream->headers_raw) return NGHTTP2_ERR_CALLBACK_FAILURE;

    if (xBufferAppend(&stream->headers_raw, (const char *)name, namelen) != xErrno_Ok)
      return NGHTTP2_ERR_CALLBACK_FAILURE;
    if (xBufferAppend(&stream->headers_raw, ": ", 2) != xErrno_Ok)
      return NGHTTP2_ERR_CALLBACK_FAILURE;
    if (xBufferAppend(&stream->headers_raw, (const char *)value, valuelen) != xErrno_Ok)
      return NGHTTP2_ERR_CALLBACK_FAILURE;
    if (xBufferAppend(&stream->headers_raw, "\r\n", 2) != xErrno_Ok)
      return NGHTTP2_ERR_CALLBACK_FAILURE;
  }

  return 0;
}

static int h2_on_data_chunk_recv_callback(nghttp2_session *session, uint8_t flags,
                                          int32_t stream_id, const uint8_t *data, size_t len,
                                          void *user_data) {
  (void)flags;
  (void)user_data;

  xH2StreamData *sd = (xH2StreamData *)nghttp2_session_get_stream_user_data(session, stream_id);
  if (sd && xHttpStreamReceiveBody(sd->stream, (const char *)data, len) < 0)
    return NGHTTP2_ERR_CALLBACK_FAILURE;

  /* Always return connection credit, including for an ignored stream.
   * A paused upload can only fill its existing stream window. */
  if (sd && sd->stream->body_paused) {
    sd->withheld += len;
    return nghttp2_session_consume_connection(session, len) ? NGHTTP2_ERR_CALLBACK_FAILURE : 0;
  }
  return nghttp2_session_consume(session, stream_id, len) ? NGHTTP2_ERR_CALLBACK_FAILURE : 0;
}

static int h2_on_frame_recv_callback(nghttp2_session *session, const nghttp2_frame *frame,
                                     void *user_data) {
  (void)user_data;
  if (frame->hd.type != NGHTTP2_HEADERS && frame->hd.type != NGHTTP2_DATA) return 0;

  xH2StreamData *sd =
    (xH2StreamData *)nghttp2_session_get_stream_user_data(session, frame->hd.stream_id);
  if (!sd) return 0;

  if (frame->hd.type == NGHTTP2_HEADERS && frame->headers.cat == NGHTTP2_HCAT_REQUEST) {
    if (!sd->stream->pending_error) xHttpStreamResolve(sd->stream);
    if (sd->stream->conn->closed) return NGHTTP2_ERR_CALLBACK_FAILURE;
  }
  if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) sd->stream->request_complete = 1;
  return 0;
}

static int h2_on_stream_close_callback(nghttp2_session *session, int32_t stream_id,
                                       uint32_t error_code, void *user_data) {
  struct xHttpConn_ *conn = (struct xHttpConn_ *)user_data;
  xH2StreamData     *sd = (xH2StreamData *)nghttp2_session_get_stream_user_data(session, stream_id);
  if (sd) {
    /* A reset can cancel a queued dispatch in this same receive batch.
     * After an early response, however, a clean END_STREAM closes both
     * halves and still owes the application its upload completion. */
    if (error_code != NGHTTP2_NO_ERROR || !sd->stream->writer.sent)
      sd->stream->request_complete = 0;
    sd->closed             = 1;
    xHttpProtoH2 *h2       = (xHttpProtoH2 *)conn->proto.state;
    h2->has_closed_streams = 1;
  }
  return 0;
}

static void h2_free_stream(xH2StreamData *sd) {
  xHttpStreamDestroy(sd->stream);
  xIOBufferDeinit(&sd->stream_buf);
  free(sd->method);
  free(sd);
}

static void h2_close_streams(struct xHttpConn_ *conn) {
  xHttpProtoH2 *h2 = (xHttpProtoH2 *)conn->proto.state;
  for (xH2StreamData *sd = h2->streams; sd; sd = sd->next)
    xHttpStreamNotifyClose(sd->stream);
}

static int h2_flush_frames(struct xHttpConn_ *conn) {
  xHttpProtoH2 *h2 = (xHttpProtoH2 *)conn->proto.state;
  do {
    if (nghttp2_session_send(h2->session) != 0) return -1;
    xHttpConnTryFlush(conn);
    if (conn->write_failed) return -1;
    /* Sending DATA can free stream capacity after WINDOW_UPDATE, even
     * when the socket has never blocked. Finish nghttp2's send first. */
    int notified = 0;
    if (conn->waiting_writers && xIOBufferLen(&conn->write_buf) < XHTTP_WRITE_HIGH_WATER) {
      for (xH2StreamData *sd = h2->streams; sd; sd = sd->next) {
        if (!sd->closed) notified |= xHttpStreamNotifyWritable(sd->stream);
        if (conn->closed) return 0;
        if (conn->write_failed) return -1;
        if (!conn->waiting_writers) break;
      }
    }
    if (!h2->has_closed_streams && !notified) break;
    if (!h2->has_closed_streams) continue;
    h2->has_closed_streams = 0;

    xH2StreamData **link = &h2->streams;
    while (*link) {
      xH2StreamData *sd = *link;
      /* An early reply can close the protocol stream while the application
       * still has buffered DATA to consume. A reset clears request_complete. */
      if (!sd->closed || (sd->stream->request_complete && sd->stream->body_paused)) {
        link = &sd->next;
        continue;
      }
      *link = sd->next;
      xHttpStreamNotifyClose(sd->stream);
      h2_free_stream(sd);
      if (conn->closed) return 0;
    }
    h2->tail = link;
    /* An on_close callback can queue another response. */
  } while (nghttp2_session_want_write(h2->session));
  if (conn->server->draining && !h2->streams) {
    /* The last DATA frame may still be waiting for a writable socket. */
    conn->keep_alive = 0;
    if (xIOBufferEmpty(&conn->write_buf)) xHttpConnClose(conn);
  }
  return 0;
}

static int h2_shutdown(struct xHttpConn_ *conn) {
  xHttpProtoH2 *h2   = (xHttpProtoH2 *)conn->proto.state;
  int32_t       last = nghttp2_session_get_last_proc_stream_id(h2->session);
  if (nghttp2_submit_goaway(h2->session, NGHTTP2_FLAG_NONE, last, NGHTTP2_NO_ERROR, NULL, 0))
    return -1;
  /* A route can initiate shutdown inside nghttp2_session_mem_recv. The
   * outer dispatch will send the frame after the parser returns. */
  return conn->dispatch_depth > 1 ? 0 : h2_flush_frames(conn);
}

static int h2_finish_input(struct xHttpConn_ *conn) {
  xHttpProtoH2 *h2 = (xHttpProtoH2 *)conn->proto.state;

  /* A handler may submit a response or close the entire server. Run it
   * outside nghttp2 and keep every stream alive through this dispatch. */
  for (xH2StreamData *sd = h2->streams; sd; sd = sd->next) {
    if (!sd->stream->request_complete || sd->stream->body_paused) continue;
    if (sd->closed) h2->has_closed_streams = 1;
    sd->stream->request_complete = 0;
    conn->stream                 = sd->stream;
    xHttpConnDispatchRequest(conn);
    conn->stream = NULL;
    if (conn->closed) return 0;
  }
  return h2_flush_frames(conn);
}

static int h2_resume_body(struct xHttpStream_ *stream) {
  xHttpProtoH2  *h2 = (xHttpProtoH2 *)stream->conn->proto.state;
  xH2StreamData *sd =
    (xH2StreamData *)nghttp2_session_get_stream_user_data(h2->session, stream->stream_id);
  if (sd && sd->withheld) {
    if (nghttp2_session_consume_stream(h2->session, stream->stream_id, sd->withheld)) return -1;
    sd->withheld = 0;
  }
  return h2_finish_input(stream->conn);
}

static int h2_on_data(struct xHttpConn_ *conn, const char *buf, size_t len) {
  xHttpProtoH2 *h2 = (xHttpProtoH2 *)conn->proto.state;
  ssize_t       rv = nghttp2_session_mem_recv(h2->session, (const uint8_t *)buf, len);
  if (conn->closed) return 0;
  if (rv < 0) {
    xLog(false, "xhttp h2: nghttp2_session_mem_recv error: %s", nghttp2_strerror((int)rv));
    return -1;
  }
  return h2_finish_input(conn);
}

static void h2_destroy(struct xHttpConn_ *conn) {
  xHttpProtoH2 *h2 = (xHttpProtoH2 *)conn->proto.state;
  nghttp2_session_del(h2->session);
  while (h2->streams) {
    xH2StreamData *sd = h2->streams;
    h2->streams       = sd->next;
    h2_free_stream(sd);
  }
  free(h2);
  conn->proto.state = NULL;
}

static const char *h2_method(struct xHttpStream_ *stream) {
  if (!stream || !stream->conn) return "GET";

  xHttpProtoH2 *h2 = (xHttpProtoH2 *)stream->conn->proto.state;
  if (!h2 || !h2->session) return "GET";

  xH2StreamData *sd =
    (xH2StreamData *)nghttp2_session_get_stream_user_data(h2->session, stream->stream_id);
  if (sd && sd->method) {
    return sd->method;
  }
  return "GET";
}

/* A stream owns its body until the last frame is sent or the peer
 * cancels it. Both one-shot and incremental writes use this provider. */
static ssize_t h2_streaming_read_callback(nghttp2_session *session, int32_t stream_id, uint8_t *buf,
                                          size_t length, uint32_t *data_flags,
                                          nghttp2_data_source *source, void *user_data) {
  (void)session;
  (void)stream_id;
  (void)user_data;
  xH2StreamData *sd = (xH2StreamData *)source->ptr;

  size_t avail = xIOBufferLen(&sd->stream_buf);
  if (avail == 0) {
    if (sd->stream->writer.sent) {
      *data_flags |= NGHTTP2_DATA_FLAG_EOF;
      return 0;
    }
    return NGHTTP2_ERR_DEFERRED;
  }

  size_t to_copy = avail < length ? avail : length;
  xIOBufferRead(&sd->stream_buf, buf, to_copy);

  if (sd->stream->writer.sent && xIOBufferEmpty(&sd->stream_buf)) {
    *data_flags |= NGHTTP2_DATA_FLAG_EOF;
  }

  return (ssize_t)to_copy;
}

static int h2_send_response(struct xHttpStream_ *stream, int status, struct xHttpHeader_ *headers,
                            const char *body, size_t body_len) {
  xHttpProtoH2  *h2 = (xHttpProtoH2 *)stream->conn->proto.state;
  xH2StreamData *sd =
    (xH2StreamData *)nghttp2_session_get_stream_user_data(h2->session, stream->stream_id);
  if (!sd) return -1;
  if (body_len && xIOBufferAppend(&sd->stream_buf, body, body_len) != xErrno_Ok) return -1;

  /* Publish the known size of a one-shot reply, including when an upload
   * is still open. A streaming writer has no final size yet. */
  int    add_length = !stream->writer.streaming && body_len > 0;
  size_t count = 1;
  for (struct xHttpHeader_ *h = headers; h; h = h->next)
    ++count;
  nghttp2_nv *nva = (nghttp2_nv *)calloc(count + add_length, sizeof(nghttp2_nv));
  if (!nva) return -1;

  char status_str[16];
  int  status_len = snprintf(status_str, sizeof(status_str), "%d", status);
  nva[0].name     = (uint8_t *)":status";
  nva[0].namelen  = 7;
  nva[0].value    = (uint8_t *)status_str;
  nva[0].valuelen = (size_t)status_len;
  nva[0].flags    = NGHTTP2_NV_FLAG_NO_COPY_NAME;

  size_t i = 1;
  for (struct xHttpHeader_ *h = headers; h; h = h->next) {
    for (char *p = h->key; *p; p++)
      *p = (char)tolower((unsigned char)*p);
    if (strcmp(h->key, "content-length") == 0) {
      if (stream->writer.framed) continue;
      add_length = 0;
    }
    if (stream->writer.framed &&
        (strcmp(h->key, "transfer-encoding") == 0 || strcmp(h->key, "connection") == 0))
      continue;
    nva[i].name     = (uint8_t *)h->key;
    nva[i].namelen  = strlen(h->key);
    nva[i].value    = (uint8_t *)h->value;
    nva[i].valuelen = strlen(h->value);
    nva[i].flags    = NGHTTP2_NV_FLAG_NO_COPY_NAME | NGHTTP2_NV_FLAG_NO_COPY_VALUE;
    ++i;
  }
  char length[3 * sizeof(size_t) + 1];
  if (add_length) {
    nva[i].name     = (uint8_t *)"content-length";
    nva[i].namelen  = sizeof("content-length") - 1;
    nva[i].value    = (uint8_t *)length;
    nva[i].valuelen = (size_t)snprintf(length, sizeof(length), "%zu", body_len);
    nva[i].flags    = NGHTTP2_NV_FLAG_NO_COPY_NAME;
    ++i;
  }

  nghttp2_data_provider provider;
  provider.source.ptr    = sd;
  provider.read_callback = h2_streaming_read_callback;
  int has_body           = stream->writer.streaming || body_len > 0;
  int rv =
    nghttp2_submit_response(h2->session, stream->stream_id, nva, i, has_body ? &provider : NULL);
  free(nva);
  return rv;
}

static int h2_write_data(struct xHttpStream_ *stream, const char *data, size_t len) {
  struct xHttpResponseWriter_ *w = &stream->writer;
  if (!w->streaming) {
    w->streaming = 1;
    return h2_send_response(stream, w->status_code, w->headers, data, len);
  }

  xHttpProtoH2  *h2 = (xHttpProtoH2 *)stream->conn->proto.state;
  xH2StreamData *sd =
    (xH2StreamData *)nghttp2_session_get_stream_user_data(h2->session, stream->stream_id);
  if (!sd) return -1;
  if (len && xIOBufferAppend(&sd->stream_buf, data, len) != xErrno_Ok) return -1;
  nghttp2_session_resume_data(h2->session, stream->stream_id);
  return 0;
}

static int h2_end_stream(struct xHttpStream_ *stream) {
  xHttpProtoH2 *h2    = (xHttpProtoH2 *)stream->conn->proto.state;
  stream->writer.sent = 1;
  nghttp2_session_resume_data(h2->session, stream->stream_id);
  return 0;
}

static int h2_abort_stream(struct xHttpStream_ *stream) {
  xHttpProtoH2 *h2 = (xHttpProtoH2 *)stream->conn->proto.state;
  return nghttp2_submit_rst_stream(h2->session, NGHTTP2_FLAG_NONE, stream->stream_id,
                                   NGHTTP2_INTERNAL_ERROR);
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Initialization
 * ═══════════════════════════════════════════════════════════════════════════
 */

int xHttpProtoH2Init(struct xHttpConn_ *conn) {
  xHttpProtoH2 *h2 = (xHttpProtoH2 *)calloc(1, sizeof(xHttpProtoH2));
  if (!h2) return -1;

  nghttp2_session_callbacks *callbacks;
  int                        rv = nghttp2_session_callbacks_new(&callbacks);
  if (rv != 0) {
    free(h2);
    return -1;
  }

  nghttp2_session_callbacks_set_send_callback(callbacks, h2_send_callback);
  nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks, h2_on_begin_headers_callback);
  nghttp2_session_callbacks_set_on_header_callback(callbacks, h2_on_header_callback);
  nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks,
                                                            h2_on_data_chunk_recv_callback);
  nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, h2_on_frame_recv_callback);
  nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, h2_on_stream_close_callback);

  nghttp2_option *options = NULL;
  rv                      = nghttp2_option_new(&options);
  if (rv == 0) {
    nghttp2_option_set_no_auto_window_update(options, 1);
    rv = nghttp2_session_server_new2(&h2->session, callbacks, conn, options);
    nghttp2_option_del(options);
  }
  nghttp2_session_callbacks_del(callbacks);

  if (rv != 0) {
    free(h2);
    return -1;
  }

  nghttp2_settings_entry settings[] = {
    {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 100},
  };
  rv = nghttp2_submit_settings(h2->session, NGHTTP2_FLAG_NONE, settings, 1);
  if (rv != 0) {
    nghttp2_session_del(h2->session);
    free(h2);
    return -1;
  }

  rv = nghttp2_session_send(h2->session);
  if (rv != 0) {
    nghttp2_session_del(h2->session);
    free(h2);
    return -1;
  }

  conn->proto.on_data       = h2_on_data;
  conn->proto.resume_body   = h2_resume_body;
  h2->tail                  = &h2->streams;
  conn->proto.close_streams = h2_close_streams;
  conn->proto.shutdown      = h2_shutdown;
  conn->proto.flush_frames  = h2_flush_frames;
  conn->proto.destroy       = h2_destroy;
  conn->proto.method        = h2_method;
  conn->proto.send_response = h2_send_response;
  conn->proto.write_data    = h2_write_data;
  conn->proto.end_stream    = h2_end_stream;
  conn->proto.abort_stream  = h2_abort_stream;
  conn->proto.state         = h2;

  conn->keep_alive = 1;

  return 0;
}
