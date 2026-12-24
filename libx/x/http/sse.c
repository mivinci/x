/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * sse.c - SSE (Server-Sent Events) support for xHttpClient
 *
 * Implements xHttpClientGetSse() using the W3C SSE specification:
 * https://html.spec.whatwg.org/multipage/server-sent-events.html
 */

#include "client_private.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* ───────────────────── SSE parser ───────────────────────────────────── */

XDEF_STRUCT(xSseParser_) {
  xBuffer buf;     /* raw incoming data                    */
  size_t  pos;     /* parse position within buf            */
  int     skip_lf; /* previous line ended with CR          */
  int     error;   /* allocation failure occurred          */

  /* Current event fields (reset after each dispatch) */
  char *event_type; /* "message" by default                 */
  char *data;       /* accumulated data lines, joined by \n */
  char *id;         /* last event ID                        */
  int   retry;      /* retry delay in ms, -1 if not set     */
};

static void sse_parser_init(struct xSseParser_ *p) {
  memset(p, 0, sizeof(*p));
  p->buf   = xBufferCreate(4096);
  p->retry = -1;
}

static void sse_parser_reset_event(struct xSseParser_ *p) {
  free(p->event_type);
  p->event_type = NULL;
  free(p->data);
  p->data = NULL;
  /* Keep id and retry across events per spec */
}

static void sse_parser_free(struct xSseParser_ *p) {
  xBufferDestroy(p->buf);
  p->buf = NULL;
  free(p->event_type);
  free(p->data);
  free(p->id);
}

/* Find end of line (\n, \r, or \r\n). Returns pointer to the terminator,
 * or NULL if no complete line is found. */
static const char *find_line_end(const char *s, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (s[i] == '\n' || s[i] == '\r') return s + i;
  }
  return NULL;
}

static void parse_sse_field(struct xSseParser_ *p, char *line, size_t len) {
  /* Comment line (starts with ':') — ignore */
  if (len > 0 && line[0] == ':') return;

  /* Find colon separator */
  char       *colon = memchr(line, ':', len);
  char       *field;
  const char *value;
  size_t      value_len;

  if (!colon) {
    /* Field with no value — treat value as empty string */
    field     = line;
    value     = "";
    value_len = 0;
  } else {
    *colon    = '\0';
    field     = line;
    value     = colon + 1;
    value_len = len - (size_t)(colon + 1 - line);
    /* Skip single leading space in value (per spec) */
    if (value_len > 0 && *value == ' ') {
      value++;
      value_len--;
    }
  }

  if (strcmp(field, "event") == 0) {
    free(p->event_type);
    p->event_type = strndup(value, value_len);
  } else if (strcmp(field, "data") == 0) {
    if (p->data) {
      /* Append \n + new value */
      size_t old_len = strlen(p->data);
      char  *tmp     = (char *)realloc(p->data, old_len + 1 + value_len + 1);
      if (tmp) {
        p->data          = tmp;
        p->data[old_len] = '\n';
        memcpy(p->data + old_len + 1, value, value_len);
        p->data[old_len + 1 + value_len] = '\0';
      }
    } else {
      p->data = strndup(value, value_len);
    }
  } else if (strcmp(field, "id") == 0) {
    /* Ignore if value contains embedded NUL (per spec: last-event-id
     * must not contain U+0000) — check via field length vs string len */
    if (value_len > 0 && strlen(value) == value_len) {
      free(p->id);
      p->id = strndup(value, value_len);
    }
  } else if (strcmp(field, "retry") == 0) {
    /* Must be all ASCII digits */
    int ok = 1;
    for (size_t i = 0; i < value_len; i++) {
      if (value[i] < '0' || value[i] > '9') {
        ok = 0;
        break;
      }
    }
    if (ok && value_len > 0) p->retry = atoi(value);
  }
  /* Unknown fields are ignored per spec */
}

/*
 * Feed raw data into the parser. Dispatches complete events via on_event.
 * Returns 0 to continue, non-zero if the user callback requested close.
 */
static int sse_parser_feed(struct xSseParser_ *p, const char *data, size_t len,
                           xSseEventFunc on_event, void *arg) {
  if (p->error) return -1; /* already failed, abort */

  if (xBufferAppend(&p->buf, data, len) != xErrno_Ok) {
    p->error = 1;
    return -1; /* abort the request */
  }

  const char *buf_data = (const char *)xBufferData(p->buf);
  size_t      buf_len  = xBufferLen(p->buf);

  while (p->pos < buf_len) {
    /* CR ends a line immediately. Its optional LF may arrive in the next chunk. */
    if (p->skip_lf) {
      p->skip_lf = 0;
      if (buf_data[p->pos] == '\n') {
        ++p->pos;
        continue;
      }
    }

    const char *start     = buf_data + p->pos;
    size_t      remaining = buf_len - p->pos;

    const char *eol = find_line_end(start, remaining);
    if (!eol) break; /* incomplete line — wait for more data */

    size_t line_len = (size_t)(eol - start);

    /* Make a mutable copy of the line for field parsing */
    char *line = (char *)malloc(line_len + 1);
    if (line) {
      memcpy(line, start, line_len);
      line[line_len] = '\0';
    }

    p->pos += line_len + 1;
    p->skip_lf = *eol == '\r';

    if (line_len == 0) {
      /* Empty line — dispatch accumulated event */
      if (p->data) {
        xSseEvent ev;
        ev.event = p->event_type ? p->event_type : "message";
        ev.data  = p->data;
        ev.id    = p->id;
        ev.retry = p->retry;

        int r = on_event(&ev, arg);
        sse_parser_reset_event(p);
        if (r != 0) {
          free(line);
          return r; /* user wants to close */
        }
      }
    } else if (line) {
      parse_sse_field(p, line, line_len);
    }

    free(line);
  }

  /* Compact buffer: discard already-parsed bytes */
  if (p->pos > 0) {
    xBufferConsume(p->buf, p->pos);
    p->pos = 0;
  }

  return 0;
}

/* ───────────────────── SSE request ──────────────────────────────────── */

XDEF_STRUCT(xSseReq_) {
  xSseParser_   parser;
  xSseEventFunc event;
  xSseDoneFunc  done;
  xHttpReadFunc read;
  void         *arg;
};

static int sse_data(const char *data, size_t len, void *arg) {
  xSseReq_ *req = arg;
  return sse_parser_feed(&req->parser, data, len, req->event, req->arg) ? -1 : 0;
}

static size_t sse_read(char *buf, size_t size, void *arg) {
  xSseReq_ *req = arg;
  return req->read(buf, size, req->arg);
}

static void sse_done(xHttpCtx *ctx, void *arg) {
  xSseReq_ *req = arg;
  if (req->done) req->done(ctx->curl_code, req->arg);
  sse_parser_free(&req->parser);
  free(req);
}

xErrno xHttpClientGetSse(xHttpClient client, const char *url, xSseEventFunc on_event,
                         xSseDoneFunc on_done, void *arg) {
  xHttpRequestConf config = {0};
  config.url              = url;
  return xHttpClientDoSse(client, &config, on_event, on_done, arg);
}

xErrno xHttpClientDoSse(xHttpClient client, const xHttpRequestConf *config, xSseEventFunc on_event,
                        xSseDoneFunc on_done, void *arg) {
  if (!client || !config || !config->url || !on_event) return xErrno_InvalidArg;
  xSseReq_ *req = calloc(1, sizeof(*req));
  if (!req) return xErrno_NoMemory;
  sse_parser_init(&req->parser);
  if (!req->parser.buf) {
    free(req);
    return xErrno_NoMemory;
  }
  req->event            = on_event;
  req->done             = on_done;
  req->arg              = arg;
  req->read             = config->on_read;
  xHttpRequestConf conf = *config;
  conf.on_data          = sse_data;
  conf.on_read          = req->read ? sse_read : NULL;
  conf.on_response      = NULL;
  conf.on_done          = sse_done;
  xErrno rc             = xClientSubmitSse(client, &conf, req, arg);
  if (rc != xErrno_Ok) {
    sse_parser_free(&req->parser);
    free(req);
  }
  return rc;
}
