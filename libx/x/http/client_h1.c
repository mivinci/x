/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * client_h1.c - HTTP/1.1 client request framing and response parsing
 */

#include "client_proto.h"

#include <llhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <strings.h>
#endif

#include <x/buf/buf.h>

typedef struct {
  xClientCodec   base;
  xClientStream *stream;
  llhttp_t       parser;
  xBuffer        headers;
  int            headers_pending;
  uint8_t       *upload; /* Allocated only for a streaming request body. */
  size_t         remaining;
  int            deferred;
  xBuffer        field; /* Reason phrase or one name/value pair, possibly fragmented. */
  size_t         name_len;
  size_t         header_bytes;
  size_t         paused;
  int            received;
  int            eof;
  int            complete;
  int            draining;
  int            h2c;
  int            offered_upgrade;
} xClientH1;

static void h1_drain(xClientH1 *h1) {
  if (h1->draining) return;
  h1->draining = 1;
  xClientDrain(h1->base.conn);
}

static int h1_fail(xClientH1 *h1, xHttpClientError code, const char *message) {
  h1_drain(h1);
  if (!h1->stream->finished) xClientFail(h1->stream, code, message);
  return -1;
}

static int request_pending(xClientH1 *h1) {
  return h1->remaining || h1->headers_pending;
}

/* Request writer */

/* The shared fields are lowercase. Keep conventional HTTP/1.x spelling
 * for handlers that inspect the raw request (e.g. Content-Length). */
static int write_field_name(xBuffer *out, const char *name) {
  while (*name) {
    char first = *name++;
    if (first >= 'a' && first <= 'z') first -= 'a' - 'A';
    size_t rest = strcspn(name, "-");
    if (name[rest]) rest++; /* Include the hyphen before the next word. */
    if (xBufferAppend(out, &first, 1) || xBufferAppend(out, name, rest)) return -1;
    name += rest;
  }
  return 0;
}

static int write_headers(xClientH1 *h1, const xClientStream *s) {
  xBuffer *out = &h1->headers;
  if (xBufferAppendStr(out, s->method) || xBufferAppendStr(out, " ") ||
      xBufferAppendStr(out, s->path) || xBufferAppendStr(out, " HTTP/1.1\r\nHost: ") ||
      xBufferAppendStr(out, s->authority) || xBufferAppendStr(out, "\r\n"))
    return -1;

  for (size_t i = 0; i < s->nfields; i++) {
    const xClientField *field = &s->fields[i];
    if (write_field_name(out, field->name) || xBufferAppendStr(out, ": ") ||
        xBufferAppendStr(out, field->value) || xBufferAppendStr(out, "\r\n"))
      return -1;
  }
  if (s->close && xBufferAppendStr(out, "Connection: close\r\n")) return -1;
  if (s->h2c && !s->close) {
    char settings[64];
    if (xClientH2Settings(settings, sizeof(settings)) ||
        xBufferAppendStr(
          out, "Connection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\nHTTP2-Settings: ") ||
        xBufferAppendStr(out, settings) || xBufferAppendStr(out, "\r\n"))
      return -1;
  }
  if (h1->remaining == SIZE_MAX && xBufferAppendStr(out, "Transfer-Encoding: chunked\r\n"))
    return -1;
  return xBufferAppendStr(out, "\r\n");
}

static int h1_output(xClientCodec *codec, xIovec out[2]) {
  xClientH1     *h1 = (xClientH1 *)codec;
  xClientStream *s  = h1->stream;
  if (!s || s->finished || s->stopped || h1->complete || h1->deferred) return 0;
  int count = 0;
  if (h1->headers_pending) {
    out[count++]        = (xIovec){(void *)xBufferData(h1->headers), xBufferLen(h1->headers)};
    h1->headers_pending = 0;
  }
  if (!h1->remaining) return count;
  if (s->bytes) {
    size_t n     = h1->remaining < X_CLIENT_IO_SIZE ? h1->remaining : X_CLIENT_IO_SIZE;
    out[count++] = (xIovec){(void *)(s->bytes + (s->length - h1->remaining)), n};
    h1->remaining -= n;
    return count;
  }
  /* Flush the headers before polling a possibly suspended producer. */
  if (count) return count;
  if (!h1->upload) {
    h1->upload = malloc(X_CLIENT_IO_SIZE);
    if (!h1->upload) return h1_fail(h1, xHttpClientError_NoMemory, "Cannot buffer HTTP upload");
  }

  /* Reserve the chunk prefix up front so framing never moves body bytes. */
  char     prefix[2 * sizeof(size_t) + 3];
  int      chunked = h1->remaining == SIZE_MAX;
  size_t   padding = chunked ? sizeof(prefix) - 1 : 0;
  uint8_t *data    = h1->upload + padding;
  size_t   cap     = chunked ? X_CLIENT_IO_SIZE - padding - 2 : X_CLIENT_IO_SIZE;
  if (cap > h1->remaining) cap = h1->remaining;
  size_t n = xClientUpload(s, data, cap);
  if (s->finished || s->stopped) return 0;
  if (n == X_HTTP_READ_PAUSE) {
    h1->deferred = 1;
    return 0;
  }
  if (n == X_HTTP_READ_ABORT) return h1_fail(h1, xHttpClientError_Aborted, "HTTP upload aborted");
  if (chunked) {
    size_t size = (size_t)snprintf(prefix, sizeof(prefix), "%zx\r\n", n);
    memcpy(data - size, prefix, size);
    memcpy(data + n, "\r\n", 2);
    if (!n) h1->remaining = 0;
    out[0] = (xIovec){data - size, size + n + 2};
  } else {
    h1->remaining -= n;
    out[0] = (xIovec){data, n};
  }
  return 1;
}

static int h1_resume_upload(xClientCodec *codec, xClientStream *s) {
  xClientH1 *h1 = (xClientH1 *)codec;
  if (h1->stream == s) h1->deferred = 0;
  return 0;
}

/* Response parser */

static int on_header_part(llhttp_t *parser, const char *at, size_t len) {
  xClientH1 *h1 = parser->data;
  if (len > X_HTTP_CLIENT_HEADERS - h1->header_bytes)
    return h1_fail(h1, xHttpClientError_Protocol, "HTTP response headers too large");
  h1->header_bytes += len;
  if (parser->flags & F_TRAILING) return HPE_OK;
  if (xBufferAppend(&h1->field, at, len))
    return h1_fail(h1, xHttpClientError_NoMemory, "Cannot buffer HTTP response header");
  return HPE_OK;
}

static int on_status_complete(llhttp_t *parser) {
  xClientH1 *h1 = parser->data;
  if (parser->http_major != 1 || parser->http_minor > 1 || parser->status_code < 100 ||
      parser->status_code > 599)
    return h1_fail(h1, xHttpClientError_Protocol, "Invalid HTTP/1.x response status line");
  if (parser->status_code == 101 && h1->stream->h2c && !h1->stream->close) {
    xBufferReset(h1->field);
    return HPE_OK;
  }
  int stop =
    xClientStatus(h1->stream, parser->status_code, xBufferData(h1->field), xBufferLen(h1->field));
  xBufferReset(h1->field);
  return stop ? HPE_PAUSED : HPE_OK;
}

static int on_header_field_complete(llhttp_t *parser) {
  xClientH1 *h1 = parser->data;
  h1->name_len  = xBufferLen(h1->field);
  return HPE_OK;
}

static int on_header_value_complete(llhttp_t *parser) {
  if (parser->flags & F_TRAILING) return HPE_OK;
  xClientH1  *h1   = parser->data;
  const char *name = xBufferData(h1->field);
  if (parser->status_code == 101) {
    if (h1->name_len == 7 && !strncasecmp(name, "upgrade", 7)) {
      const char *value = name + h1->name_len;
      size_t      len   = xBufferLen(h1->field) - h1->name_len;
      while (len && (value[len - 1] == ' ' || value[len - 1] == '\t'))
        --len;
      if (h1->h2c || len != 3 || strncasecmp(value, "h2c", 3))
        return h1_fail(h1, xHttpClientError_Protocol, "Unexpected upgrade protocol");
      h1->h2c = 1;
    }
    xBufferReset(h1->field);
    return HPE_OK;
  }
  int stop = xClientHeader(h1->stream, name, h1->name_len, name + h1->name_len,
                           xBufferLen(h1->field) - h1->name_len);
  xBufferReset(h1->field);
  return stop ? HPE_PAUSED : HPE_OK;
}

static int on_headers_complete(llhttp_t *parser) {
  xClientH1 *h1     = parser->data;
  int        status = parser->status_code;
  if (status == 101) {
    if (!h1->stream->h2c || !h1->h2c || !(parser->flags & F_CONNECTION_UPGRADE) ||
        request_pending(h1))
      return h1_fail(h1, xHttpClientError_Protocol, "Invalid HTTP/2 upgrade");
    h1->base.upgraded = 1;
    return HPE_PAUSED;
  }
  if (xClientHeaders(h1->stream)) return HPE_PAUSED;
  if (h1->stream->stopped && request_pending(h1)) h1_drain(h1);
  return status < 200 || status == 204 || status == 304 || !strcmp(h1->stream->method, "HEAD");
}

static int on_body(llhttp_t *parser, const char *at, size_t len) {
  if (!len) return HPE_OK;
  xClientH1 *h1     = parser->data;
  int        result = xClientData(h1->stream, (const uint8_t *)at, len);
  if (result > 0) h1->paused = len;
  return result ? HPE_PAUSED : HPE_OK;
}

static int on_message_complete(llhttp_t *parser) {
  xClientH1 *h1 = parser->data;
  /* HEAD's skip-body flag is in effect only after on_headers_complete. */
  if (!llhttp_should_keep_alive(parser)) h1_drain(h1);
  if (parser->status_code < 200) return HPE_PAUSED;
  h1->complete = 1;
  if (request_pending(h1)) h1_drain(h1);
  xClientEnd(h1->stream);
  return HPE_PAUSED;
}

static const llhttp_settings_t settings = {
  .on_status                = on_header_part,
  .on_status_complete       = on_status_complete,
  .on_header_field          = on_header_part,
  .on_header_field_complete = on_header_field_complete,
  .on_header_value          = on_header_part,
  .on_header_value_complete = on_header_value_complete,
  .on_headers_complete      = on_headers_complete,
  .on_body                  = on_body,
  .on_message_complete      = on_message_complete,
};

static ptrdiff_t parse_response(xClientH1 *h1, const char *src, size_t len) {
  const char *pos = src;
  const char *end = src + len;
  do {
    llhttp_errno_t err = llhttp_execute(&h1->parser, pos, (size_t)(end - pos));
    if (err == HPE_OK) return (ptrdiff_t)len;
    if (err != HPE_PAUSED) {
      const char *reason = llhttp_get_error_reason(&h1->parser);
      return h1_fail(h1, xHttpClientError_Protocol, reason ? reason : llhttp_errno_name(err));
    }
    pos = llhttp_get_error_pos(&h1->parser);
    if (h1->base.upgraded) return pos - src;
    if (h1->paused) {
      /* The driver owns the delivered span. Any suffix after the last
       * Content-Length byte cannot belong to this single-flight response. */
      if (pos != end && (h1->parser.flags & F_CONTENT_LENGTH)) h1_drain(h1);
      return pos - src;
    }
    if (h1->complete || h1->stream->finished) {
      if (!h1->complete || pos != end) h1_drain(h1);
      return (ptrdiff_t)len;
    }
    /* A provisional message ended. Start a fresh response even when the
     * peer announced Connection: close in that informational block. */
    llhttp_reset(&h1->parser);
    h1->header_bytes = 0;
  } while (pos != end);
  return (ptrdiff_t)len;
}

static int finish_response(xClientH1 *h1) {
  if (!h1->received)
    return h1_fail(h1, xHttpClientError_Empty, "Peer closed without an HTTP response");
  /* Only a close-delimited final response can complete here. llhttp also
   * accepts EOF between an informational response and the final one. */
  llhttp_finish(&h1->parser);
  if (!h1->complete)
    return h1_fail(h1, xHttpClientError_Truncated, "Peer closed before HTTP response completed");
  return 0;
}

static int h1_consume(xClientCodec *codec, xClientStream *s, size_t accepted) {
  xClientH1 *h1 = (xClientH1 *)codec;
  if (h1->stream != s || s->finished || !h1->paused) return 0;
  if (accepted < h1->paused) {
    h1->paused -= accepted;
    return 0;
  }
  h1->paused = 0;
  llhttp_resume(&h1->parser);
  /* A pause at the last fixed-length body byte leaves message completion
   * pending, even if no more network bytes will arrive on this connection. */
  if (parse_response(h1, "", 0) < 0) return -1;
  if (h1->eof && !h1->complete) return finish_response(h1);
  return 0;
}

static ptrdiff_t h1_input(xClientCodec *codec, const uint8_t *src, size_t len) {
  xClientH1 *h1 = (xClientH1 *)codec;
  if (!h1->stream || h1->complete || h1->stream->finished) {
    h1_drain(h1);
    return (ptrdiff_t)len;
  }
  if (!len) {
    h1_drain(h1);
    h1->eof = 1;
    return h1->paused ? 0 : finish_response(h1);
  }
  if (h1->paused) return 0;
  h1->received = 1;
  return parse_response(h1, (const char *)src, len);
}

/* One active exchange per connection. */

static size_t h1_capacity(xClientCodec *codec) {
  xClientH1 *h1 = (xClientH1 *)codec;
  return !h1->stream && !h1->draining;
}

static int h1_submit(xClientCodec *codec, xClientStream *s) {
  xClientH1 *h1 = (xClientH1 *)codec;
  if (!h1_capacity(codec)) return 1;
  /* A declined upgrade applies to the connection, not just the first URL. */
  s->h2c = s->h2c && !s->close && !h1->offered_upgrade;
  if (s->h2c) h1->offered_upgrade = 1;
  h1->remaining = s->has_body ? s->length : 0;
  if (write_headers(h1, s)) {
    h1_drain(h1);
    xClientFail(s, xHttpClientError_NoMemory, "Cannot buffer HTTP request headers");
    return -1;
  }
  h1->headers_pending = 1;
  h1->stream          = s;
  s->protocol_data    = h1;
  if (s->close) h1_drain(h1);
  return 0;
}

static void h1_detach(xClientCodec *codec, xClientStream *s, int abort) {
  xClientH1 *h1 = (xClientH1 *)codec;
  if (h1->stream != s) return;
  if (abort || !h1->complete || request_pending(h1)) h1_drain(h1);
  s->protocol_data = NULL;
  h1->stream       = NULL;
  xBufferReset(h1->headers);
  xBufferReset(h1->field);
  llhttp_reset(&h1->parser);
  h1->header_bytes = 0;
  h1->paused       = 0;
  h1->received     = 0;
  h1->eof          = 0;
  h1->complete     = 0;
  h1->deferred     = 0;
}

static void h1_destroy(xClientCodec *codec) {
  xClientH1 *h1 = (xClientH1 *)codec;
  free(h1->upload);
  xBufferDestroy(h1->headers);
  xBufferDestroy(h1->field);
  free(h1);
}

static const xClientProtocol protocol = {
  .destroy       = h1_destroy,
  .capacity      = h1_capacity,
  .submit        = h1_submit,
  .detach        = h1_detach,
  .resume_upload = h1_resume_upload,
  .consume       = h1_consume,
  .input         = h1_input,
  .output        = h1_output,
};

xClientCodec *xClientH1Create(xClientConn *conn) {
  xClientH1 *h1 = calloc(1, sizeof(*h1));
  if (!h1) return NULL;
  h1->base.ops  = &protocol;
  h1->base.conn = conn;
  h1->headers   = xBufferCreate(512);
  h1->field     = xBufferCreate(128);
  if (!h1->headers || !h1->field) {
    h1_destroy(&h1->base);
    return NULL;
  }
  llhttp_init(&h1->parser, HTTP_RESPONSE, &settings);
  h1->parser.data = h1;
  return &h1->base;
}
