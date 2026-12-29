/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "client.h"

#include "client_private.h"
#include "field.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <strings.h>
#endif

#include <x/base/time.h>

static const char *const methods[] = {
  "GET", "POST", "PUT", "DELETE", "PATCH", "HEAD", "OPTIONS", "TRACE",
};

int xHttpClientSupportsHttp3(void) {
#ifdef X_HAS_HTTP3
  return 1;
#else
  return 0;
#endif
}

static int copy_option(const char **out, const char *s) {
  *out = s ? strdup(s) : NULL;
  return s && !*out;
}

void xClientFree(xClient *c) {
  if (c->wake) xTimerStop(c->wake);
  if (c->idle) xTimerStop(c->idle);
#ifdef X_HAS_HTTP3
  for (int i = 0; i < 2; i++) {
    if (c->endpoints[i]) {
      xQuicEndpointClose(c->endpoints[i]);
      xQuicEndpointDestroy(c->endpoints[i]);
    }
  }
#endif
  for (int i = 0; i < 3; ++i)
    xTlsCtxDestroy(c->contexts[i]);
  free((void *)c->conf.user_agent);
  free((void *)c->conf.proxy);
  free((void *)c->conf.no_proxy);
  free((void *)c->tls.ca);
  free((void *)c->tls.cert);
  free((void *)c->tls.key);
  free((void *)c->tls.key_password);
  if (c->hooks.destroy) c->hooks.destroy(c->hooks.arg);
  free(c);
}

xHttpClient xHttpClientCreate(const xHttpClientConf *conf) {
  xEventLoop loop = xEventLoopCurrent();
  if (!loop) return NULL;
  xClient *c = calloc(1, sizeof(*c));
  if (!c) return NULL;
  c->loop = loop;
  xListInit(&c->routes);
  xListInit(&c->requests);
  xListInit(&c->completed);

  xHttpClientConf *cfg = &c->conf;
  if (conf) {
    *cfg            = *conf;
    cfg->user_agent = cfg->proxy = cfg->no_proxy = NULL;
    if ((conf->user_agent && !xHttpValidFieldValue(conf->user_agent, strlen(conf->user_agent))) ||
        copy_option(&cfg->user_agent, conf->user_agent) || copy_option(&cfg->proxy, conf->proxy) ||
        copy_option(&cfg->no_proxy, conf->no_proxy))
      goto fail;
    if (conf->tls) {
      const xTlsConf *tls = conf->tls;
      c->tls.skip_verify  = tls->skip_verify;
      if (copy_option(&c->tls.ca, tls->ca) || copy_option(&c->tls.cert, tls->cert) ||
          copy_option(&c->tls.key, tls->key) ||
          copy_option(&c->tls.key_password, tls->key_password))
        goto fail;
    }
  } else {
    cfg->follow_location = 1;
  }
  cfg->tls = &c->tls;
  if (cfg->max_redirects <= 0) cfg->max_redirects = 10;
  if (cfg->connect_timeout_ms <= 0) cfg->connect_timeout_ms = 300000;
  if (cfg->idle_timeout_ms <= 0) cfg->idle_timeout_ms = 30000;
  if (!cfg->max_requests) cfg->max_requests = X_HTTP_DEFAULT_REQUESTS;
  if (!cfg->max_connections) cfg->max_connections = X_HTTP_DEFAULT_CONNECTIONS;
  if (!cfg->max_connections_per_origin) cfg->max_connections_per_origin = X_HTTP_DEFAULT_PER_ORIGIN;
  if (!cfg->max_concurrent_streams || cfg->max_concurrent_streams > X_HTTP_CLIENT_STREAMS)
    cfg->max_concurrent_streams = X_HTTP_CLIENT_STREAMS;
  return c;
fail:
  xClientFree(c);
  return NULL;
}

void xHttpClientDestroy(xHttpClient client) {
  xClient *c = client;
  if (!c || c->closing) return;
  c->closing = 1;
  if (!c->running) xClientRun(c);
}

/* Distinguish an explicit zero-byte value ("Name;") from suppressing
 * a default ("Name:") without another flag in every prepared field. */
static const char explicit_empty[] = "";

static int copy_fields(xClientRequest *r, const char **headers, char *storage) {
  for (size_t i = 0; i < r->nsupplied; i++) {
    const char *line  = headers[i];
    const char *colon = strchr(line, ':');
    if (!colon) {
      size_t size = strlen(line);
      if (!size || line[size - 1] != ';') return -1;
      colon = line + size - 1;
    }
    if (!xHttpValidFieldName(line, (size_t)(colon - line))) return -1;
    xClientField *field = &r->supplied[i];
    field->name         = storage;
    while (line != colon) {
      char ch    = *line++;
      *storage++ = ch >= 'A' && ch <= 'Z' ? (char)(ch + 'a' - 'A') : ch;
    }
    *storage++ = 0;
    if (!strcmp(field->name, "connection")) r->has_connection = 1;
    if (*colon == ';') {
      field->value = explicit_empty;
      continue;
    }
    line = colon + 1;
    while (*line == ' ' || *line == '\t')
      ++line;
    size_t len = strlen(line);
    if (!xHttpValidFieldValue(line, len)) return -1;
    while (len && (line[len - 1] == ' ' || line[len - 1] == '\t'))
      --len;
    field->value = storage;
    memcpy(storage, line, len);
    storage[len] = 0;
    storage += len + 1;
  }
  return 0;
}

static void add_field(xClientRequest *r, const char *name, const char *value) {
  xClientField *field = &r->fields[r->stream.nfields++];
  field->name         = name;
  field->value        = value;
}

static int has_token(const char *list, const char *token) {
  size_t n = strlen(token);
  while (*list) {
    list += strspn(list, " \t,");
    size_t len = strcspn(list, " \t,");
    if (len == n && !strncasecmp(list, token, n)) return 1;
    list += len;
  }
  return 0;
}

static int hop_header(const xClientRequest *r, const char *name) {
  if (xHttpConnectionField(name)) return 1;
  if (!r->has_connection) return 0;
  for (size_t i = 0; i < r->nsupplied; ++i) {
    const xClientField *f = &r->supplied[i];
    if (!strcmp(f->name, "connection") && has_token(f->value, name)) return 1;
  }
  return 0;
}

/* Rebuild per hop. Input framing always follows the chosen source. */
int xClientPrepareFields(xClientRequest *r) {
  xClientStream     *s     = &r->stream;
  const xHttpProxy_ *proxy = &r->route->proxy;
  s->method                = methods[r->conf.method];
  s->scheme                = r->url.secure ? "https" : "http";
  s->authority             = r->url.authority;
  s->path                  = proxy->forward ? r->url.effective : r->url.path;
  s->h2c           = !r->url.secure && (r->protocols & X_CLIENT_H2) && (r->protocols & X_CLIENT_H1);
  s->fields        = r->fields;
  s->has_body      = !r->discarded && !r->empty_reader && (r->size || r->conf.on_read);
  s->bytes         = s->has_body ? r->bytes : NULL;
  s->receive_limit = X_HTTP_CLIENT_WINDOW + 1;
  s->length        = s->has_body ? (r->size ? r->size : SIZE_MAX) : 0;
  int user_agent = 0, accept = 0, cache = 0, host = 0, framed = 0;
  for (size_t i = 0; i < r->nsupplied; i++) {
    const char *k = r->supplied[i].name, *v = r->supplied[i].value;
#if X_TRACING
    if (r->attempt && (!strcmp(k, "traceparent") || !strcmp(k, "tracestate"))) continue;
#endif
    /* A reverse proxy selects its own authority, framing and transport.
     * Apply this after client defaults have been merged. hop_header below
     * also drops every field nominated by a Connection option. */
    if (r->forward && xHttpFramingOrRoutingField(k)) continue;
    if (r->cross_origin && (!strcmp(k, "authorization") || !strcmp(k, "cookie") ||
                            !strcmp(k, "cookie2") || !strcmp(k, "host")))
      continue;
    if (!strcmp(k, "host")) {
      if (host++ || !*v || strpbrk(v, " \t/@?#")) return -1;
      s->authority = v;
      continue;
    }
    if (!strcmp(k, "content-length") || !strcmp(k, "transfer-encoding")) {
      if (r->discarded || !*v) continue;
      if (framed++) return -1;
      if (k[0] == 'c') {
        snprintf(r->content_length, sizeof(r->content_length), "%zu", s->length);
        if (s->length == SIZE_MAX || strcmp(v, r->content_length)) return -1;
      } else if (s->length != SIZE_MAX || strcasecmp(v, "chunked")) {
        return -1;
      }
      continue;
    }
    if (!strcmp(k, "proxy-authorization")) {
      if (proxy->forward && !proxy->authorization && !r->cross_origin) add_field(r, k, v);
      continue;
    }
    if (!r->forward && !strcmp(k, "connection") && has_token(v, "close")) s->close = 1;
    if (hop_header(r, k) || (!strcmp(k, "te") && strcasecmp(v, "trailers"))) continue;
    if (r->discarded && (!strcmp(k, "expect") || !strcmp(k, "trailer") ||
                         !strcmp(k, "content-encoding") || !strcmp(k, "content-type")))
      continue;
    if (!strcmp(k, "user-agent")) user_agent = 1;
    if (!strcmp(k, "accept")) accept = 1;
    if (!strcmp(k, "cache-control")) cache = 1;
    /* An explicit empty value suppresses a default, e.g. Last-Event-ID
     * after a server resets the SSE reconnect cursor. */
    if (*v || r->forward || v == explicit_empty) add_field(r, k, v);
  }
#if X_TRACING
  /* Install this hop's own fields after removing inbound Connection options. */
  const xHttpClientTrace *trace = r->attempt;
  if (trace && !r->cross_origin && trace->traceparent[0]) {
    const size_t length = sizeof(trace->traceparent) - 1;
    if (trace->traceparent[length] || !xHttpValidFieldValue(trace->traceparent, length)) return -1;
    add_field(r, "traceparent", trace->traceparent);
    if (trace->tracestate_len) add_field(r, "tracestate", trace->tracestate);
  }
#endif
  const char *agent = r->client->conf.user_agent;
  if (!user_agent && agent && *agent) add_field(r, "user-agent", agent);
  if (!accept) add_field(r, "accept", r->sse ? "text/event-stream" : "*/*");
  if (r->sse && !cache) add_field(r, "cache-control", "no-cache");
  if (proxy->forward && proxy->authorization)
    add_field(r, "proxy-authorization", proxy->authorization);
  if (s->length != SIZE_MAX &&
      (s->has_body || framed || r->conf.method == xHttpMethod_POST ||
       r->conf.method == xHttpMethod_PUT || r->conf.method == xHttpMethod_PATCH)) {
    snprintf(r->content_length, sizeof(r->content_length), "%zu", s->length);
    add_field(r, "content-length", r->content_length);
  }
  return 0;
}

static xClientRequest *request_of(xClientStream *s) {
  return xContainerOf(s, xClientRequest, stream);
}

void xClientH2Reset(xClientStream *s, uint32_t code) {
  xHttpCtx *ctx      = &request_of(s)->ctx;
  ctx->h2_reset      = 1;
  ctx->h2_reset_code = code;
}

static void complete(xClientRequest *r) {
  if (r->stream.finished) return;
  r->stream.finished = 1;
  xListAddTail(&r->client->completed, &r->completed);
  r->client->again = 1;
}

void xClientFail(xClientStream *s, xHttpClientError code, const char *message) {
  if (s->finished) return;
  xClientRequest *r = request_of(s);
  r->ctx.curl_code  = code;
  snprintf(r->error, sizeof(r->error), "%s", message ? message : "HTTP transfer failed");
  r->ctx.curl_error = r->error;
  complete(r);
}

static void deadline_expired(void *arg) {
  xClientRequest *r = arg;
  r->deadline       = NULL;
  xClientFail(&r->stream, xHttpClientError_Timeout, "Request timed out");
  xClientRun(r->client);
}

static void read_expired(void *arg) {
  xClientRequest *r       = arg;
  uint64_t        elapsed = xMonoMs() - r->last_data;
  r->read_timer           = NULL;
  if (elapsed < (uint64_t)r->read_timeout) {
    r->read_timer = xTimerStart(read_expired, r, NULL, r->read_timeout - elapsed, 0);
    if (r->read_timer) return;
    xClientFail(&r->stream, xHttpClientError_NoMemory, "Cannot schedule read timeout");
  } else {
    xClientFail(&r->stream, xHttpClientError_Timeout, "Response read timed out");
  }
  xClientRun(r->client);
}

void xClientProgress(xClientRequest *r) {
  if (r->read_timeout <= 0) return;
  r->last_data = xMonoMs();
  if (!r->read_timer) {
    r->read_timer = xTimerStart(read_expired, r, NULL, (uint64_t)r->read_timeout, 0);
    if (!r->read_timer)
      xClientFail(&r->stream, xHttpClientError_NoMemory, "Cannot schedule read timeout");
  }
}

size_t xClientUpload(xClientStream *s, uint8_t *dst, size_t len) {
  xClientRequest *r = request_of(s);
  if (s->stopped || s->finished || r->client->closing || !s->has_body) return 0;
  if (r->upload_paused) return X_HTTP_READ_PAUSE;
  if (s->length != SIZE_MAX && len > s->length - r->sent) len = s->length - r->sent;
  if (!len) return 0;
  if (r->bytes) {
    memcpy(dst, r->bytes + r->sent, len);
    r->sent += len;
    return len;
  }
  r->client->in_callback++;
  size_t n = r->conf.on_read((char *)dst, len, r->arg);
  r->client->in_callback--;
  if (r->client->closing) return X_HTTP_READ_ABORT;
  if (n == X_HTTP_READ_PAUSE) {
    r->upload_paused = 1;
    return n;
  }
  if (n > len || (!n && s->length != SIZE_MAX)) {
    xClientFail(s, xHttpClientError_Read, n > len ? "Upload source failed" : "Short upload");
    return X_HTTP_READ_ABORT;
  }
  r->sent += n;
  if (!n && !r->sent) r->empty_reader = 1;
  return n;
}

static int header_bytes(xClientRequest *r, xBuffer *out, const char *p, size_t n) {
  if (!n) return 0;
  if (n > X_HTTP_CLIENT_HEADERS - xBufferLen(*out)) {
    xClientFail(&r->stream, xHttpClientError_Protocol, "Response headers too large");
    return -1;
  }
  if (xBufferAppend(out, p, n) != xErrno_Ok) {
    xClientFail(&r->stream, xHttpClientError_NoMemory, "Cannot buffer response headers");
    return -1;
  }
  return 0;
}

int xClientStatus(xClientStream *s, int status, const char *reason, size_t len) {
  xClientRequest *r = request_of(s);
  if (s->finished) return -1;
  if (r->final_headers || status < 100 || status > 599 || status == 101 ||
      (len && (!reason || !xHttpValidFieldValue(reason, len)))) {
    xClientFail(s, xHttpClientError_Protocol, "Invalid response status");
    return -1;
  }
  xBufferReset(r->headers);
  r->ctx.status_code  = status;
  r->location_len     = 0;
  const char *version = r->ctx.http_version == xHttpVersion_H1   ? "1.1"
                        : r->ctx.http_version == xHttpVersion_H2 ? "2"
                                                                 : "3";
  char        line[32];
  int         n = snprintf(line, sizeof(line), "HTTP/%s %d%s", version, status, len ? " " : "");
  return header_bytes(r, &r->headers, line, (size_t)n) ||
         header_bytes(r, &r->headers, reason, len) || header_bytes(r, &r->headers, "\r\n", 2);
}

int xClientHeader(xClientStream *s, const char *name, size_t nlen, const char *value, size_t vlen) {
  xClientRequest *r = request_of(s);
  if (s->finished) return -1;
  if (!xHttpValidFieldName(name, nlen) || !xHttpValidFieldValue(value, vlen)) {
    xClientFail(s, xHttpClientError_Protocol, "Invalid response field");
    return -1;
  }
  xBuffer *out = &r->headers;
  if (r->final_headers) {
    if (!r->conf.on_done) return 0;
    out = &r->trailers;
    if (!*out) *out = xBufferCreate(128);
    if (!*out) {
      xClientFail(s, xHttpClientError_NoMemory, "Cannot buffer response trailers");
      return -1;
    }
  }
  if (header_bytes(r, out, name, nlen) || header_bytes(r, out, ": ", 2)) return -1;
  if (!r->final_headers && nlen == 8 && !strncasecmp(name, "location", 8)) {
    size_t i = 0, j = vlen;
    while (i < j && (value[i] == ' ' || value[i] == '\t'))
      ++i;
    while (j > i && (value[j - 1] == ' ' || value[j - 1] == '\t'))
      --j;
    r->location     = xBufferLen(r->headers) + i;
    r->location_len = j - i;
  }
  return header_bytes(r, out, value, vlen) || header_bytes(r, out, "\r\n", 2);
}

static int replayable(const xClientRequest *r) {
  return !r->conf.on_read || r->empty_reader || r->discarded;
}

void xClientRefused(xClientStream *s) {
  xClientRequest *r = request_of(s);
  if (s->finished) return;
  if (r->published || r->retried || !replayable(r) || r->conf.method == xHttpMethod_POST ||
      r->conf.method == xHttpMethod_PATCH) {
    xClientFail(s, xHttpClientError_Receive, "Peer refused the request stream");
    return;
  }
  r->retried = r->retry = 1;
  complete(r);
}

void xClientStopUpload(xClientStream *s) {
  if (s->stopped) return;
  s->stopped        = 1;
  xClientRequest *r = request_of(s);
  xClient        *c = r->client;
  if (r->conf.on_read && c->hooks.stop_upload) {
    ++c->in_callback;
    c->hooks.stop_upload(r->arg);
    --c->in_callback;
  }
}

int xClientHeaders(xClientStream *s) {
  xClientRequest *r = request_of(s);
  if (s->finished) return -1;
  long status = r->ctx.status_code;
  if (!status || r->final_headers) {
    xClientFail(s, xHttpClientError_Protocol, "Expected a final response");
    return -1;
  }
  if (status < 200) {
    r->ctx.status_code = 0;
    return 0;
  }
  if (header_bytes(r, &r->headers, "\r\n", 3)) return -1;
  r->final_headers   = 1;
  r->ctx.headers     = xBufferData(r->headers);
  r->ctx.headers_len = xBufferLen(r->headers) - 1;
  if (status >= 400 || status == 303) xClientStopUpload(s);
  if (r->sse && status >= 400) {
    xClientFail(s, xHttpClientError_Status, "SSE request rejected");
    return -1;
  }
  if (r->sse || r->forward || !r->client->conf.follow_location || !r->location_len ||
      (status != 301 && status != 302 && status != 303 && status != 307 && status != 308))
    return 0;
  if (r->redirects >= r->client->conf.max_redirects) {
    xClientFail(s, xHttpClientError_Redirect, "Too many redirects");
    return -1;
  }
  if (xHttpUrlResolve(&r->redirect, &r->url, r->ctx.headers + r->location, r->location_len)) {
    xClientFail(s, xHttpClientError_Url, "Invalid redirect target");
    return -1;
  }
  if (status == 303) r->discarded = 1;
  if (!replayable(r)) {
    xClientFail(s, xHttpClientError_Replay, "Redirect requires replaying a one-shot upload");
    return -1;
  }
  ++r->redirects;
  complete(r);
  return -1;
}

static int publish(xClientRequest *r) {
  if (r->published) return 0;
  r->published = 1;
  if (!r->conf.on_response) return 0;
  r->client->in_callback++;
  int result = r->conf.on_response(&r->ctx, r->arg);
  r->client->in_callback--;
  return result;
}

static int deliver(xClientRequest *r, const char *data, size_t len) {
  if (!r->conf.on_data) return 0;
  r->client->in_callback++;
  int status = r->conf.on_data(data, len, r->arg);
  r->client->in_callback--;
  if (status < 0) xClientFail(&r->stream, xHttpClientError_Write, "Response body rejected");
  return status;
}

int xClientData(xClientStream *s, const uint8_t *data, size_t len) {
  xClientRequest *r = request_of(s);
  if (s->finished || r->client->closing) return -1;
  if (!len) return 0;
  if (!r->final_headers) {
    xClientFail(s, xHttpClientError_Protocol, "Response body before final headers");
    return -1;
  }
  xClientProgress(r);
  if (s->finished) return -1;
  if (publish(r)) {
    xClientFail(s, xHttpClientError_Write, "Response rejected");
    return -1;
  }
  if (r->client->closing) return -1;
  if (!s->paused) {
    int rc = deliver(r, (const char *)data, len);
    if (rc <= 0) return rc;
  }
  if (len > s->receive_limit - r->buffered) {
    xClientFail(s, xHttpClientError_Protocol, "Response exceeded the receive window");
    return -1;
  }
  xClientChunk *chunk = malloc(sizeof(*chunk) + len);
  if (!chunk) {
    xClientFail(s, xHttpClientError_NoMemory, "Cannot retain paused response");
    return -1;
  }
  chunk->next = NULL;
  chunk->len  = len;
  memcpy(chunk->data, data, len);
  if (r->last)
    r->last->next = chunk;
  else
    r->first = chunk;
  r->last = chunk;
  r->buffered += len;
  s->paused = 1;
  return 1;
}

void xClientEnd(xClientStream *s) {
  if (s->finished) return;
  xClientRequest *r = request_of(s);
  if (!r->final_headers) {
    xClientFail(s, xHttpClientError_Empty, "Missing final response");
    return;
  }
  if (r->trailers && header_bytes(r, &r->trailers, "", 1)) return;
  r->ended = 1;
  xClientStopUpload(s);
  if (!s->paused) complete(r);
}

static void release_request(xClientRequest *r) {
  if (r->deadline) xTimerStop(r->deadline);
  if (r->read_timer) xTimerStop(r->read_timer);
  xHttpUrlFree(&r->url);
  xBufferDestroy(r->headers);
  if (r->trailers) xBufferDestroy(r->trailers);
  xHttpUrlFree(&r->redirect);
  while (r->first) {
    xClientChunk *next = r->first->next;
    free(r->first);
    r->first = next;
  }
  free(r);
}

static xErrno next_attempt(xClientRequest *r) {
  if (r->redirect.host) {
    if (r->redirect.secure != r->url.secure || r->redirect.port != r->url.port ||
        strcmp(r->redirect.host, r->url.host))
      r->cross_origin = 1;
    xHttpUrlFree(&r->url);
    r->url = r->redirect;
    memset(&r->redirect, 0, sizeof(r->redirect));
  }
  r->retry         = 0;
  r->sent          = 0;
  r->upload_paused = 0;
  r->final_headers = 0;
  memset(&r->ctx, 0, sizeof(r->ctx));
  memset(&r->stream, 0, sizeof(r->stream));
  r->ctx.url = r->url.effective;
  xBufferReset(r->headers);
  /* The trace hook can destroy the client while closing the prior attempt. */
  return r->client->closing ? xErrno_InvalidState : xClientRouteRequest(r, 0);
}

#if X_TRACING
static void trace_request_begin(xClientRequest *r) {
  int           saved_errno = errno;
  xTraceContext context     = r->attempt ? r->attempt->context : xTraceCurrent();
  if (context.sink) {
    r->trace    = context;
    r->trace_id = xTraceNextId();
    xTraceRetain(context);
    X_TRACE_AT(context, xTraceKind_HttpRequestBegin, r->trace_id, 0);
  }
  errno = saved_errno;
}

static void trace_request_end(xClientRequest *r, long status, xHttpClientTrace *next) {
  int           saved_errno = errno;
  xTraceContext context     = r->trace;
  if (context.sink) {
    uint64_t trace_id = r->trace_id;
    uint64_t value    = r->ctx.curl_code ? 0 : (uint64_t)(unsigned)r->ctx.status_code;
    memset(&r->trace, 0, sizeof(r->trace));
    r->trace_id = 0;
    X_TRACE_AT(context, xTraceKind_HttpRequestEnd, trace_id, value);
  }
  if (r->attempt && r->attempt->on_attempt_end) {
    ++r->client->in_callback;
    r->attempt->on_attempt_end(next, status, r->ctx.curl_code, r->arg);
    --r->client->in_callback;
  }
  /* The hook can reuse the same borrowed sink for the next attempt. */
  if (next) trace_request_begin(r);
  if (context.sink) xTraceRelease(context);
  errno = saved_errno;
}
#endif

/* Detach before invoking callbacks. The callback can cancel another request,
 * submit a new one with the same identity or release the client. */
void xClientFinish(xClientRequest *r) {
  xClient *c = r->client;
  xListDel(&r->completed);
  xClientDetach(r);
  if (!c->closing && !r->ctx.curl_code && (r->redirect.host || r->retry)) {
#if X_TRACING
    if (r->attempt && r->attempt->on_attempt_end)
      trace_request_end(r, r->retry ? 0 : r->ctx.status_code, r->attempt);
#endif
    xErrno rc = next_attempt(r);
    if (rc == xErrno_Ok) return;
    r->ctx.curl_code =
      rc == xErrno_NoMemory ? xHttpClientError_NoMemory : xHttpClientError_Unsupported;
    r->ctx.curl_error = "Cannot route redirect or retry";
  }
  xListDel(&r->all);
  --c->count;
  if (c->closing) {
    r->ctx.curl_code  = xHttpClientError_Aborted;
    r->ctx.curl_error = "Request aborted: client destroyed";
  }
#if X_TRACING
  /* The public completion context reports zero on failure, even when we
   * received a final status before a redirect, body or trailer error. */
  long status = r->final_headers ? r->ctx.status_code : 0;
#endif
  if (r->ctx.curl_code) r->ctx.status_code = 0;
  if (!r->ctx.headers) r->ctx.headers = "";
  if (r->deadline) xTimerStop(r->deadline);
  if (r->read_timer) xTimerStop(r->read_timer);
  r->read_timer = r->deadline = NULL;
  publish(r);
#if X_TRACING
  trace_request_end(r, status, NULL);
#endif
  /* A bodyless response can publish its initial headers just above. A paused
   * response can still fail or be cancelled after its wire END_STREAM. */
  if (r->trailers && !r->ctx.curl_code) {
    r->ctx.trailers     = xBufferData(r->trailers);
    r->ctx.trailers_len = xBufferLen(r->trailers) - 1;
  }
  if (r->conf.on_done) r->conf.on_done(&r->ctx, r->arg);
  release_request(r);
}

typedef enum {
  Ordinary,
  Subscription,
  Forward
} RequestMode;

static xErrno submit(xClient *c, const xHttpRequestConf *conf, const void *data, size_t len,
                     void *arg, void *identity, RequestMode mode, uint64_t generation) {
  int sse = mode == Subscription;
  if (!c || !conf || !conf->url) return xErrno_Unknown;
  if (c->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  if (c->closing) return xErrno_InvalidState;
  if (c->count >= c->conf.max_requests) return xErrno_Busy;
  if ((unsigned)conf->method >= sizeof(methods) / sizeof(methods[0]) || len > INT64_MAX ||
      conf->content_length > INT64_MAX)
    return xErrno_InvalidArg;

  size_t count = 0, storage = 0;
  if (conf->headers) {
    while (conf->headers[count]) {
      size_t n = strlen(conf->headers[count++]) + 1;
      if (n > X_HTTP_CLIENT_HEADERS - storage || count > 1024) return xErrno_InvalidArg;
      storage += n;
    }
  }
  /* One allocation owns the request, the original fields, a per-hop view
   * with room for default fields and the copied strings. */
  size_t capacity = count + 5;
#if X_TRACING
  const xHttpClientTrace *trace = sse ? NULL : conf->trace;
  if (trace) {
    if (trace->tracestate_len > 512 ||
        (trace->tracestate_len &&
         (!trace->tracestate || !xHttpValidFieldValue(trace->tracestate, trace->tracestate_len))))
      return xErrno_InvalidArg;
    capacity += 2;
    storage += sizeof(*trace) + trace->tracestate_len + 1;
  }
#endif
  xClientRequest *r = calloc(1, sizeof(*r) + (count + capacity) * sizeof(xClientField) + storage);
  if (!r) return xErrno_NoMemory;
  r->conf       = *conf;
  r->nsupplied  = count;
  r->supplied   = (xClientField *)(r + 1);
  r->fields     = r->supplied + count;
  char *strings = (char *)(r->fields + capacity);
#if X_TRACING
  r->conf.trace = NULL;
  if (trace) {
    r->attempt  = (xHttpClientTrace *)strings;
    *r->attempt = *trace;
    strings     = (char *)(r->attempt + 1);
    if (trace->tracestate_len) memcpy(strings, trace->tracestate, trace->tracestate_len);
    r->attempt->tracestate = strings;
    strings += trace->tracestate_len + 1;
  }
#endif
  xErrno rc = xErrno_InvalidArg;
  if (copy_fields(r, conf->headers, strings) ||
      (mode == Forward ? xHttpUrlParseForward(&r->url, conf->url)
                       : xHttpUrlParse(&r->url, conf->url)))
    goto fail;
  r->client          = c;
  r->arg             = arg;
  r->identity        = identity;
  r->sse             = sse;
  r->forward         = mode == Forward;
  r->conf.headers    = NULL;
  r->conf.url        = NULL;
  r->bytes           = data;
  r->size            = conf->on_read ? conf->content_length : len;
  r->connect_timeout = sse && conf->timeout_ms > 0 ? conf->timeout_ms : c->conf.connect_timeout_ms;
  r->read_timeout    = sse ? 30000 : c->conf.read_timeout_ms;
  rc                 = xErrno_NoMemory;
  r->headers         = xBufferCreate(512);
  if (!r->headers) goto fail;
  r->ctx.url = r->url.effective;
  xListInit(&r->link);
  long timeout = conf->timeout_ms > 0 ? conf->timeout_ms : c->conf.timeout_ms;
  if (!sse && timeout > 0) {
    r->deadline = xTimerStart(deadline_expired, r, NULL, (uint64_t)timeout, 0);
    if (!r->deadline) goto fail;
  }
  if (xClientSchedule(c)) goto fail;
  rc = xClientRouteRequest(r, generation);
  if (rc != xErrno_Ok) goto fail;
  xListAddTail(&c->requests, &r->all);
  ++c->count;
#if X_TRACING
  trace_request_begin(r);
#endif
  return xErrno_Ok;
fail:
  release_request(r);
  return rc;
}

xErrno xHttpClientDo(xHttpClient client, const xHttpRequestConf *conf, void *arg) {
  return submit(client, conf, NULL, 0, arg, arg, Ordinary, 0);
}

xErrno xHttpClientDoBytes(xHttpClient client, const xHttpRequestConf *conf, const void *data,
                          size_t len, void *arg) {
  if (!conf || conf->on_read || (!data && len) ||
      (conf->content_length && conf->content_length != len))
    return xErrno_InvalidArg;
  return submit(client, conf, data, len, arg, arg, Ordinary, 0);
}

xErrno xHttpClientTrySession(xHttpClient client, uint64_t generation, const xHttpRequestConf *conf,
                             const void *data, size_t len, void *arg) {
  if (!generation || !conf || conf->on_read || (!data && len) ||
      (conf->content_length && conf->content_length != len))
    return xErrno_InvalidArg;
  return submit(client, conf, data, len, arg, arg, Ordinary, generation);
}

xErrno xHttpClientForward(xHttpClient client, uint64_t generation, const xHttpRequestConf *conf,
                          const void *data, size_t len, void *arg) {
  if (!conf || (!data && len) || (conf->on_read && (data || len || generation)) ||
      (!conf->on_read && conf->content_length && conf->content_length != len))
    return xErrno_InvalidArg;
  return submit(client, conf, data, len, arg, arg, Forward, generation);
}

xErrno xClientSubmitSse(xHttpClient client, const xHttpRequestConf *conf, void *adapter,
                        void *identity) {
  return submit(client, conf, NULL, 0, adapter, identity, Subscription, 0);
}

xErrno xHttpClientGet(xHttpClient client, const xHttpRequestConf *conf, void *arg) {
  if (!conf) return xErrno_InvalidArg;
  xHttpRequestConf c = *conf;
  c.method           = xHttpMethod_GET;
  return xHttpClientDo(client, &c, arg);
}

xErrno xHttpClientPost(xHttpClient client, const xHttpRequestConf *conf, void *arg) {
  if (!conf) return xErrno_InvalidArg;
  xHttpRequestConf c = *conf;
  c.method           = xHttpMethod_POST;
  return xHttpClientDo(client, &c, arg);
}

static xErrno lookup(xClient *c, void *identity, xClientRequest **out) {
  if (!c) return xErrno_InvalidArg;
  if (c->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  if (c->in_callback) return xErrno_InvalidState;
  xList *p;
  xListForEach(p, &c->requests) {
    xClientRequest *r = xContainerOf(p, xClientRequest, all);
    if (r->identity != identity || r->stream.finished) continue;
    *out = r;
    return xErrno_Ok;
  }
  return xErrno_Unknown;
}

xErrno xHttpClientCancel(xHttpClient client, void *arg) {
  xClientRequest *r;
  xErrno          rc = lookup(client, arg, &r);
  if (rc != xErrno_Ok) return rc;
  if (r->sse) return xErrno_InvalidArg;
  xClientFail(&r->stream, xHttpClientError_Aborted, "Request cancelled");
  xClientRun(client);
  return xErrno_Ok;
}

xErrno xHttpClientResumeUpload(xHttpClient client, void *arg) {
  xClientRequest *r;
  xErrno          rc = lookup(client, arg, &r);
  if (rc != xErrno_Ok) return rc;
  if (r->stream.stopped) return xErrno_Ok;
  if (!r->upload_paused) return xErrno_Unknown;
  r->upload_paused    = 0;
  xClientCodec *codec = r->conn->codec;
  if (codec->ops->resume_upload(codec, &r->stream) < 0)
    xClientFail(&r->stream, xHttpClientError_Send, "Cannot resume upload");
  r->conn->dirty = 1;
  xClientRun(client);
  return xErrno_Ok;
}

xErrno xHttpClientResume(xHttpClient client, void *arg) {
  xClientRequest *r;
  xErrno          rc = lookup(client, arg, &r);
  if (rc != xErrno_Ok) return rc;
  if (!r->first) return xErrno_Unknown;
  xClient *c      = r->client;
  int      outer  = !c->running;
  c->running      = 1;
  size_t accepted = 0;
  while (r->first && !c->closing) {
    xClientChunk *chunk = r->first;
    if (deliver(r, chunk->data, chunk->len)) break;
    accepted += chunk->len;
    r->first = chunk->next;
    free(chunk);
  }
  r->buffered -= accepted;
  if (!r->first) {
    r->last          = NULL;
    r->stream.paused = 0;
  }
  if (accepted && !c->closing && !r->stream.finished) {
    xClientCodec *codec = r->conn->codec;
    if (!r->conn->dead && codec->ops->consume(codec, &r->stream, accepted) < 0)
      xClientFail(&r->stream, xHttpClientError_Receive, "Cannot resume response");
    if (r->ended && !r->stream.paused) complete(r);
    r->conn->dirty = 1;
  }
  if (outer) c->running = 0;
  /* Redelivery is synchronous. Pump additional network data on the next
   * turn so the caller can install its next waiter before a fresh pause. */
  if (c->closing || r->stream.finished || xClientSchedule(c)) xClientRun(client);
  return xErrno_Ok;
}
