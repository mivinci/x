/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * client_h2.c - HTTP/2 client codec
 */

#include "client_proto.h"
#include "field.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <nghttp2/nghttp2.h>

#include <x/base/base64.h>

/* Large transfers can borrow extra credit after the consumer has kept up
 * for half a window. Even if both pause, all siblings retain their credit. */
enum {
  H2_LARGE_STREAMS     = 2,
  H2_LARGE_WINDOW      = 512 * 1024,
  H2_CONNECTION_WINDOW = X_HTTP_CLIENT_STREAMS * X_HTTP_CLIENT_WINDOW +
                         H2_LARGE_STREAMS * (H2_LARGE_WINDOW - X_HTTP_CLIENT_WINDOW)
};

typedef struct {
  xClientStream *request;
  int32_t        id;
  int            status;
  size_t         remaining;
  size_t         withheld;
  size_t         accepted;
  size_t         header_bytes;
  bool           deferred;
  bool           final_headers;
  bool           ended;
  bool           closed;
} H2Stream;

typedef struct {
  xClientCodec     base;
  nghttp2_session *session;
  /* A response awaiting replay still owns its slot after nghttp2 closes
   * the stream. Only open and queued streams count against peer credit. */
  H2Stream streams[X_HTTP_CLIENT_STREAMS];
  size_t   attached;
  size_t   open;
  size_t   large;
  bool     draining;
  bool     failed;
} H2Client;

static void h2_drain(H2Client *h2) {
  if (h2->draining) return;
  h2->draining = true;
  xClientDrain(h2->base.conn);
}

/* After a fatal nghttp2 error the driver still detaches every request.
 * Only session_del may touch the session during that cleanup. */
static int h2_fatal(H2Client *h2) {
  h2->failed = true;
  return -1;
}

static size_t h2_capacity(xClientCodec *codec) {
  H2Client *h2 = (H2Client *)codec;
  if (h2->draining || h2->failed || !nghttp2_session_check_request_allowed(h2->session)) return 0;
  size_t limit =
    nghttp2_session_get_remote_settings(h2->session, NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS);
  if (limit <= h2->open) return 0;
  size_t slots = X_HTTP_CLIENT_STREAMS - h2->attached;
  return slots < limit - h2->open ? slots : limit - h2->open;
}

static H2Stream *h2_stream(nghttp2_session *session, int32_t id) {
  H2Stream *stream = nghttp2_session_get_stream_user_data(session, id);
  if (!stream || stream->id != id || stream->ended || stream->request->finished) return NULL;
  return stream;
}

static ssize_t h2_read(nghttp2_session *session, int32_t id, uint8_t *buf, size_t len,
                       uint32_t *flags, nghttp2_data_source *source, void *user_data) {
  (void)source;
  (void)user_data;
  H2Stream *stream = h2_stream(session, id);
  if (!stream) return NGHTTP2_ERR_DEFERRED;
  xClientStream *s = stream->request;
  if (s->stopped) {
    /* A short Content-Length upload would invalidate the stream. Wait
     * for the rest of the response before resetting the send half. */
    if (stream->remaining != SIZE_MAX && stream->remaining) return NGHTTP2_ERR_DEFERRED;
    *flags |= NGHTTP2_DATA_FLAG_EOF;
    return 0;
  }

  if (len > stream->remaining) len = stream->remaining;
  size_t n = len ? xClientUpload(s, buf, len) : 0;
  if (s->finished || s->stopped) return NGHTTP2_ERR_DEFERRED;
  if (n == X_HTTP_READ_PAUSE) {
    stream->deferred = true;
    return NGHTTP2_ERR_DEFERRED;
  }
  if (n == X_HTTP_READ_ABORT) {
    xClientFail(s, xHttpClientError_Aborted, "HTTP/2 upload aborted");
    return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
  }
  if (n > len || (!n && stream->remaining != SIZE_MAX && stream->remaining)) {
    xClientFail(s, xHttpClientError_Read, "Invalid HTTP/2 upload length");
    return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
  }
  if (stream->remaining != SIZE_MAX) stream->remaining -= n;
  if (!n || !stream->remaining) *flags |= NGHTTP2_DATA_FLAG_EOF;
  return (ssize_t)n;
}

static int h2_resume_upload(xClientCodec *codec, xClientStream *s) {
  H2Client *h2     = (H2Client *)codec;
  H2Stream *stream = s->protocol_data;
  if (h2->failed) return -1;
  if (!stream || !stream->deferred || stream->ended || stream->closed || s->finished) return 0;
  if (s->stopped && stream->remaining != SIZE_MAX) return 0;
  stream->deferred = false;
  if (nghttp2_session_resume_data(h2->session, stream->id)) return h2_fatal(h2);
  return 0;
}

static int h2_header(nghttp2_session *session, const nghttp2_frame *frame, const uint8_t *name,
                     size_t nlen, const uint8_t *value, size_t vlen, uint8_t flags,
                     void *user_data) {
  (void)flags;
  (void)user_data;
  if (frame->hd.type != NGHTTP2_HEADERS) return 0;
  H2Stream *stream = h2_stream(session, frame->hd.stream_id);
  if (!stream) return 0;
  /* SETTINGS_MAX_HEADER_LIST_SIZE counts decoded fields plus 32 bytes
   * per entry, including pseudo-headers and repeated indexed fields. */
  size_t remaining = X_HTTP_CLIENT_HEADERS - stream->header_bytes;
  if (remaining < 32 || nlen > remaining - 32 || vlen > remaining - 32 - nlen) {
    xClientFail(stream->request, xHttpClientError_Protocol, "HTTP/2 response headers too large");
    return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
  }
  bool first = stream->header_bytes == 0;
  stream->header_bytes += nlen + vlen + 32;

  int rc;
  if (first && !stream->final_headers) {
    /* nghttp2 validates status digits, but detects a missing :status only
     * at the end of the block. The driver needs it before any fields. */
    if (nlen != 7 || memcmp(name, ":status", 7) || vlen != 3 || value[0] < '1' || value[0] > '5') {
      xClientFail(stream->request, xHttpClientError_Protocol, "Missing or invalid HTTP/2 status");
      return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    stream->status = (value[0] - '0') * 100 + (value[1] - '0') * 10 + value[2] - '0';
    rc             = xClientStatus(stream->request, stream->status, NULL, 0);
  } else {
    const char *field = (const char *)name;
    if (stream->final_headers &&
        (xHttpConnectionField(field) || xHttpFramingOrRoutingField(field))) {
      xClientFail(stream->request, xHttpClientError_Protocol, "Forbidden HTTP/2 trailer");
      return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    rc = xClientHeader(stream->request, field, nlen, (const char *)value, vlen);
  }
  return rc ? NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE : 0;
}

static int h2_invalid_header(nghttp2_session *session, const nghttp2_frame *frame,
                             const uint8_t *name, size_t nlen, const uint8_t *value, size_t vlen,
                             uint8_t flags, void *user_data) {
  (void)name;
  (void)nlen;
  (void)value;
  (void)vlen;
  (void)flags;
  (void)user_data;
  H2Stream *stream = h2_stream(session, frame->hd.stream_id);
  /* nghttp2 can skip invalid regular fields. Never publish partial trailers. */
  if (stream)
    xClientFail(stream->request, xHttpClientError_Protocol,
                stream->final_headers ? "Invalid HTTP/2 trailer" : "Invalid HTTP/2 field");
  return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
}

static int h2_data(nghttp2_session *session, uint8_t flags, int32_t id, const uint8_t *data,
                   size_t len, void *user_data) {
  H2Client *h2     = user_data;
  H2Stream *stream = h2_stream(session, id);
  /* The driver copies every chunk behind a pause, including later DATA
   * in this same input batch. Keep the connection moving for siblings. */
  if (!len) return 0;
  int result = stream ? xClientData(stream->request, data, len) : -1;
  if (result > 0) stream->withheld += len;
  if (result == 0 && !(flags & NGHTTP2_FLAG_END_STREAM) && h2->large < H2_LARGE_STREAMS &&
      stream->request->receive_limit < H2_LARGE_WINDOW) {
    stream->accepted += len;
    if (stream->accepted >= X_HTTP_CLIENT_WINDOW / 2) {
      if (nghttp2_session_set_local_window_size(session, NGHTTP2_FLAG_NONE, id, H2_LARGE_WINDOW))
        return NGHTTP2_ERR_CALLBACK_FAILURE;
      stream->request->receive_limit = H2_LARGE_WINDOW;
      ++h2->large;
    }
  }
  int rc = result == 0 ? nghttp2_session_consume(session, id, len)
                       : nghttp2_session_consume_connection(session, len);
  return rc ? NGHTTP2_ERR_CALLBACK_FAILURE : 0;
}

static int h2_consume(xClientCodec *codec, xClientStream *s, size_t accepted) {
  H2Client *h2     = (H2Client *)codec;
  H2Stream *stream = s->protocol_data;
  if (!stream || accepted > stream->withheld) return -1;
  stream->withheld -= accepted;
  /* A complete response can still be replayed after a sibling's fatal
   * connection error. Its receive half needs no further WINDOW_UPDATE. */
  if (!accepted || stream->ended || stream->closed) return 0;
  if (h2->failed || nghttp2_session_consume_stream(h2->session, stream->id, accepted))
    return h2_fatal(h2);
  return 0;
}

static int h2_frame(nghttp2_session *session, const nghttp2_frame *frame, void *user_data) {
  H2Client *h2 = user_data;
  if (frame->hd.type == NGHTTP2_GOAWAY) {
    h2_drain(h2);
    /* nghttp2 closes open streams above last_stream_id with REFUSED_STREAM.
     * Queued HEADERS have an ID but no nghttp2 stream to close yet. */
    for (size_t i = 0; i < X_HTTP_CLIENT_STREAMS; ++i) {
      H2Stream *stream = &h2->streams[i];
      if (stream->request && !stream->closed && !stream->request->finished &&
          !nghttp2_session_get_stream_user_data(session, stream->id))
        xClientRefused(stream->request);
    }
    return 0;
  }
  if (frame->hd.type == NGHTTP2_SETTINGS && !(frame->hd.flags & NGHTTP2_FLAG_ACK))
    xClientWake(h2->base.conn);
  if (frame->hd.type == NGHTTP2_RST_STREAM) {
    H2Stream *reset = h2_stream(session, frame->hd.stream_id);
    if (reset) xClientH2Reset(reset->request, frame->rst_stream.error_code);
    return 0;
  }
  if (frame->hd.type != NGHTTP2_HEADERS && frame->hd.type != NGHTTP2_DATA) return 0;

  H2Stream *stream = h2_stream(session, frame->hd.stream_id);
  if (!stream) return 0;
  xClientStream *s = stream->request;
  /* After a 1xx, nghttp2 uses HCAT_HEADERS for both the next response
   * and trailers. Only blocks after the final status are trailers. */
  if (frame->hd.type == NGHTTP2_HEADERS && !stream->final_headers) {
    stream->header_bytes  = 0;
    stream->final_headers = stream->status >= 200;
    if (xClientHeaders(s)) return 0;
    if (s->stopped && h2_resume_upload(&h2->base, s)) return NGHTTP2_ERR_CALLBACK_FAILURE;
  }
  if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) {
    stream->ended = true;
    xClientEnd(s);
  }
  return 0;
}

static int h2_close(nghttp2_session *session, int32_t id, uint32_t code, void *user_data) {
  H2Client *h2     = user_data;
  H2Stream *stream = nghttp2_session_get_stream_user_data(session, id);
  if (!stream || stream->id != id) return 0;
  stream->closed = true;
  --h2->open;
  xClientStream *s = stream->request;
  if (stream->ended || s->finished) return 0;
  if (code == NGHTTP2_REFUSED_STREAM && !stream->status)
    xClientRefused(s);
  else if (code == NGHTTP2_NO_ERROR)
    xClientFail(s, xHttpClientError_Truncated, "HTTP/2 stream reset before END_STREAM");
  else
    xClientFail(s, xHttpClientError_H2, nghttp2_http2_strerror(code));
  return 0;
}

static int h2_not_sent(nghttp2_session *session, const nghttp2_frame *frame, int error,
                       void *user_data) {
  (void)session;
  if (frame->hd.type != NGHTTP2_HEADERS) return 0;
  H2Client *h2 = user_data;
  for (size_t i = 0; i < X_HTTP_CLIENT_STREAMS; ++i) {
    H2Stream *stream = &h2->streams[i];
    if (stream->request && stream->id == frame->hd.stream_id && !stream->request->finished) {
      xClientFail(stream->request, xHttpClientError_H2, nghttp2_strerror(error));
      break;
    }
  }
  return 0;
}

static nghttp2_nv h2_field(const char *name, const char *value) {
  nghttp2_nv field = {(uint8_t *)name, (uint8_t *)value, strlen(name), strlen(value),
                      NGHTTP2_NV_FLAG_NONE};
  if (xClientNeverIndex(name)) field.flags = NGHTTP2_NV_FLAG_NO_INDEX;
  return field;
}

static int h2_submit(xClientCodec *codec, xClientStream *s) {
  H2Client *h2 = (H2Client *)codec;
  if (!h2_capacity(codec)) return 1;
  if (s->nfields > SIZE_MAX / sizeof(nghttp2_nv) - 4) return -1;
  nghttp2_nv  local[16];
  nghttp2_nv *fields = local;
  if (s->nfields + 4 > sizeof(local) / sizeof(local[0])) {
    fields = malloc((s->nfields + 4) * sizeof(*fields));
    if (!fields) return -1;
  }
  fields[0] = h2_field(":method", s->method);
  fields[1] = h2_field(":scheme", s->scheme);
  fields[2] = h2_field(":authority", s->authority);
  fields[3] = h2_field(":path", s->path);
  for (size_t i = 0; i < s->nfields; ++i)
    fields[4 + i] = h2_field(s->fields[i].name, s->fields[i].value);

  H2Stream *stream = h2->streams;
  while (stream->request)
    ++stream;
  nghttp2_data_provider body = {.read_callback = h2_read};
  int32_t               id   = nghttp2_submit_request(h2->session, NULL, fields, 4 + s->nfields,
                                      s->has_body ? &body : NULL, stream);
  if (fields != local) free(fields);
  if (id < 0) return h2_fatal(h2);
  *stream          = (H2Stream){.request = s, .id = id, .remaining = s->length};
  s->protocol_data = stream;
  ++h2->attached;
  ++h2->open;
  if (id == INT32_MAX) h2_drain(h2);
  return 0;
}

static void h2_detach(xClientCodec *codec, xClientStream *s, int abort) {
  H2Client *h2     = (H2Client *)codec;
  H2Stream *stream = s->protocol_data;
  if (!stream) return;
  if (!stream->closed && !h2->failed) {
    /* Clear queued HEADERS as well as open streams. A provider always
     * looks up the current association, even after a partial write. */
    nghttp2_session_set_stream_user_data(h2->session, stream->id, NULL);
    uint32_t code = abort || !stream->ended ? NGHTTP2_CANCEL : NGHTTP2_NO_ERROR;
    if (nghttp2_submit_rst_stream(h2->session, NGHTTP2_FLAG_NONE, stream->id, code))
      h2->failed = true;
    --h2->open;
  }
  if (s->receive_limit == H2_LARGE_WINDOW) --h2->large;
  --h2->attached;
  s->protocol_data = NULL;
  *stream          = (H2Stream){0};
}

static ptrdiff_t h2_input(xClientCodec *codec, const uint8_t *src, size_t len) {
  H2Client *h2 = (H2Client *)codec;
  if (h2->failed) return -1;
  if (len) {
    ssize_t n = nghttp2_session_mem_recv(h2->session, src, len);
    return n < 0 ? h2_fatal(h2) : n;
  }
  h2_drain(h2);
  for (size_t i = 0; i < X_HTTP_CLIENT_STREAMS; ++i) {
    H2Stream *stream = &h2->streams[i];
    if (!stream->request || stream->ended || stream->request->finished) continue;
    xClientFail(stream->request,
                stream->status ? xHttpClientError_Truncated : xHttpClientError_Empty,
                "HTTP/2 connection closed before END_STREAM");
  }
  return 0;
}

static int h2_idle(H2Client *h2) {
  if (nghttp2_session_want_read(h2->session) || nghttp2_session_want_write(h2->session)) return 0;
  /* nghttp2 can signal a connection error by sending its own GOAWAY.
   * Even during a peer-initiated drain every accepted response must
   * reach END_STREAM or a terminal callback before the session stops. */
  if (!h2->draining) return h2_fatal(h2);
  for (size_t i = 0; i < X_HTTP_CLIENT_STREAMS; ++i) {
    H2Stream *stream = &h2->streams[i];
    if (stream->request && !stream->ended && !stream->request->finished) return h2_fatal(h2);
  }
  return 0;
}

static int h2_output(xClientCodec *codec, xIovec out[2]) {
  H2Client *h2 = (H2Client *)codec;
  if (h2->failed) return -1;
  /* nghttp2 retains the serialized frame until the next mem_send call. */
  const uint8_t *data;
  ssize_t        n = nghttp2_session_mem_send(h2->session, &data);
  if (n < 0) return h2_fatal(h2);
  if (!n) return h2_idle(h2);
  out[0] = (xIovec){(void *)data, (size_t)n};
  return 1;
}

static void h2_destroy(xClientCodec *codec) {
  H2Client *h2 = (H2Client *)codec;
  nghttp2_session_del(h2->session);
  free(h2);
}

static const xClientProtocol h2_protocol = {
  .destroy       = h2_destroy,
  .capacity      = h2_capacity,
  .submit        = h2_submit,
  .detach        = h2_detach,
  .resume_upload = h2_resume_upload,
  .consume       = h2_consume,
  .input         = h2_input,
  .output        = h2_output,
};

static const nghttp2_settings_entry settings[] = {
  {NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
  {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, X_HTTP_CLIENT_WINDOW},
  {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, X_HTTP_CLIENT_HEADERS},
};

enum {
  SETTINGS_COUNT = sizeof(settings) / sizeof(settings[0]),
  SETTINGS_LEN   = 6 * SETTINGS_COUNT
};

/* The Upgrade field and the initial SETTINGS frame describe the same
 * session. Each six-byte setting encodes to eight unpadded base64 digits. */
int xClientH2Settings(char *dst, size_t size) {
  uint8_t payload[SETTINGS_LEN];
  if (nghttp2_pack_settings_payload(payload, sizeof(payload), settings, SETTINGS_COUNT) !=
        SETTINGS_LEN ||
      xBase64Encode(payload, sizeof(payload), dst, &size))
    return -1;
  for (size_t i = 0; i < size; ++i) {
    if (dst[i] == '+') dst[i] = '-';
    if (dst[i] == '/') dst[i] = '_';
  }
  return 0;
}

static xClientCodec *create_session(xClientConn *conn, xClientStream *upgrade) {
  H2Client *h2 = calloc(1, sizeof(*h2));
  if (!h2) return NULL;
  h2->base.ops                         = &h2_protocol;
  h2->base.conn                        = conn;
  nghttp2_session_callbacks *callbacks = NULL;
  nghttp2_option            *options   = NULL;
  if (nghttp2_session_callbacks_new(&callbacks) || nghttp2_option_new(&options)) goto fail;
  nghttp2_option_set_no_auto_window_update(options, 1);
  nghttp2_session_callbacks_set_on_header_callback(callbacks, h2_header);
  nghttp2_session_callbacks_set_on_invalid_header_callback(callbacks, h2_invalid_header);
  nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, h2_data);
  nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, h2_frame);
  nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, h2_close);
  nghttp2_session_callbacks_set_on_frame_not_send_callback(callbacks, h2_not_sent);
  if (nghttp2_session_client_new2(&h2->session, callbacks, h2, options)) goto fail;
  if (upgrade) {
    uint8_t   payload[SETTINGS_LEN];
    H2Stream *stream = &h2->streams[0];
    if (nghttp2_pack_settings_payload(payload, sizeof(payload), settings, SETTINGS_COUNT) !=
          SETTINGS_LEN ||
        nghttp2_session_upgrade2(h2->session, payload, sizeof(payload),
                                 !strcmp(upgrade->method, "HEAD"), stream))
      goto fail;
    *stream                = (H2Stream){.request = upgrade, .id = 1};
    upgrade->protocol_data = stream;
    h2->attached = h2->open = 1;
  } else if (nghttp2_submit_settings(h2->session, NGHTTP2_FLAG_NONE, settings, SETTINGS_COUNT)) {
    goto fail;
  }
  if (nghttp2_session_set_local_window_size(h2->session, NGHTTP2_FLAG_NONE, 0,
                                            H2_CONNECTION_WINDOW))
    goto fail;
  nghttp2_session_callbacks_del(callbacks);
  nghttp2_option_del(options);
  return &h2->base;

fail:
  nghttp2_session_callbacks_del(callbacks);
  nghttp2_option_del(options);
  h2_destroy(&h2->base);
  return NULL;
}

xClientCodec *xClientH2Create(xClientConn *conn) {
  return create_session(conn, NULL);
}

xClientCodec *xClientH2Upgrade(xClientConn *conn, xClientStream *stream) {
  return create_session(conn, stream);
}
