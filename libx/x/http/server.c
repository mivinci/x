/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * server.c - Asynchronous HTTP server implementation
 */

#include "field.h"
#include "proto_h1.h"
#include "proto_h2.h"
#include "server_private.h"
#include "ws_private.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <x/base/log.h>
#include <x/base/net_io.h>
#include <x/net/transport_private.h>

/* ═══════════════════════════════════════════════════════════════════════════
 *  Forward declarations
 * ═══════════════════════════════════════════════════════════════════════════
 */

static void on_tcp_accept(xTcpListener listener, xTcpConn tcp, const struct sockaddr *addr,
                          socklen_t len, void *arg);
static void on_conn_event(xSocket sock, xEventMask mask, void *arg);

/* Internal helpers */
static void conn_reset_request_state(struct xHttpConn_ *conn);
static void conn_dispatch_request(struct xHttpConn_ *conn);
static int  conn_write_ready(struct xHttpConn_ *conn);
static void conn_after_response(struct xHttpConn_ *conn);

/* ═══════════════════════════════════════════════════════════════════════════
 *  HTTP status reason phrases
 * ═══════════════════════════════════════════════════════════════════════════
 */

const char *xHttpStatusReason(int code) {
  switch (code) {
  case 200:
    return "OK";
  case 201:
    return "Created";
  case 204:
    return "No Content";
  case 206:
    return "Partial Content";
  case 301:
    return "Moved Permanently";
  case 302:
    return "Found";
  case 304:
    return "Not Modified";
  case 400:
    return "Bad Request";
  case 403:
    return "Forbidden";
  case 404:
    return "Not Found";
  case 405:
    return "Method Not Allowed";
  case 408:
    return "Request Timeout";
  case 413:
    return "Content Too Large";
  case 431:
    return "Request Header Fields Too Large";
  case 500:
    return "Internal Server Error";
  case 502:
    return "Bad Gateway";
  case 503:
    return "Service Unavailable";
  default:
    return "Unknown";
  }
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Route parsing helpers (shared with mux)
 * ═══════════════════════════════════════════════════════════════════════════
 */

int xHttpRouteParseSegments_(const char *path, struct xHttpRouteSegment_ **out) {
  int         count = 0;
  const char *p     = path;
  while (*p) {
    if (*p == '/') {
      p++;
      continue;
    }
    count++;
    while (*p && *p != '/')
      p++;
  }

  if (count == 0) {
    *out = NULL;
    return 0;
  }

  struct xHttpRouteSegment_ *segs =
    (struct xHttpRouteSegment_ *)calloc((size_t)count, sizeof(struct xHttpRouteSegment_));
  if (!segs) return -1;

  int i = 0;
  p     = path;
  while (*p) {
    if (*p == '/') {
      p++;
      continue;
    }
    const char *start = p;
    while (*p && *p != '/')
      p++;
    size_t len = (size_t)(p - start);

    if (start[0] == ':' && len > 1) {
      segs[i].text  = NULL;
      segs[i].param = strndup(start + 1, len - 1);
      if (!segs[i].param) goto fail;
    } else {
      segs[i].text  = strndup(start, len);
      segs[i].param = NULL;
      if (!segs[i].text) goto fail;
    }
    i++;
  }

  *out = segs;
  return count;

fail:
  for (int j = 0; j < i; j++) {
    free((void *)segs[j].text);
    free((void *)segs[j].param);
  }
  free(segs);
  return -1;
}

void xHttpRouteFreeSegments_(struct xHttpRouteSegment_ *segs, int count) {
  if (!segs) return;
  for (int i = 0; i < count; i++) {
    free((void *)segs[i].text);
    free((void *)segs[i].param);
  }
  free(segs);
}

int xHttpRouteMatch_(const struct xHttpRouteSegment_ *segments, int segment_count, const char *url,
                     struct xHttpParam_ *params, int *param_count) {
  *param_count = 0;

  const char *p       = url;
  int         seg_idx = 0;

  while (*p == '/')
    p++;

  for (seg_idx = 0; seg_idx < segment_count; seg_idx++) {
    if (*p == '\0') return 0;

    const char *seg_start = p;
    while (*p && *p != '/' && *p != '?')
      p++;
    size_t seg_len = (size_t)(p - seg_start);

    const struct xHttpRouteSegment_ *rs = &segments[seg_idx];
    if (rs->param) {
      if (seg_len == 0) return 0;
      if (*param_count >= XHTTP_MAX_PARAMS) return 0;
      params[*param_count].name      = rs->param;
      params[*param_count].value     = seg_start;
      params[*param_count].value_len = seg_len;
      (*param_count)++;
    } else {
      if (seg_len != strlen(rs->text) || memcmp(seg_start, rs->text, seg_len) != 0) {
        return 0;
      }
    }

    while (*p == '/')
      p++;
  }

  if (*p != '\0' && *p != '?') return 0;

  return 1;
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  xHttpMux (built-in router)
 * ═══════════════════════════════════════════════════════════════════════════
 */

xHttpMux xHttpMuxCreate(void) {
  struct xHttpMux_ *m = (struct xHttpMux_ *)calloc(1, sizeof(*m));
  return (xHttpMux)m;
}

void xHttpMuxDestroy(xHttpMux mux) {
  if (!mux) return;
  struct xHttpMux_      *m = (struct xHttpMux_ *)mux;
  struct xHttpMuxRoute_ *r = m->routes;
  while (r) {
    struct xHttpMuxRoute_ *next = r->next;
    free((void *)r->method);
    free((void *)r->path);
    xHttpRouteFreeSegments_(r->segments, r->segment_count);
    free(r);
    r = next;
  }
  free(m);
}

xErrno xHttpMuxHandle(xHttpMux mux, const xHttpRouteConf *conf) {
  if (!mux || !conf || !conf->pattern) return xErrno_InvalidArg;
  struct xHttpMux_ *m = (struct xHttpMux_ *)mux;

  /* Parse pattern: "METHOD /path" or "/path" */
  const char *method_str = NULL;
  const char *path       = conf->pattern;

  if (conf->pattern[0] != '/') {
    const char *space = strchr(conf->pattern, ' ');
    if (!space || space[1] != '/') return xErrno_InvalidArg;
    size_t method_len = (size_t)(space - conf->pattern);
    char  *mt         = (char *)malloc(method_len + 1);
    if (!mt) return xErrno_NoMemory;
    memcpy(mt, conf->pattern, method_len);
    mt[method_len] = '\0';
    method_str     = mt;
    path           = space + 1;
  }

  struct xHttpMuxRoute_ *route = (struct xHttpMuxRoute_ *)calloc(1, sizeof(*route));
  if (!route) {
    free((void *)method_str);
    return xErrno_NoMemory;
  }

  route->method          = method_str;
  route->path            = strdup(path);
  route->info.on_request = conf->on_request;
  route->info.on_data    = conf->on_data;
  route->info.on_done    = conf->on_done;
  route->info.on_close   = conf->on_close;
  route->info.arg        = conf->arg;

  if (!route->path) {
    free((void *)route->method);
    free(route);
    return xErrno_NoMemory;
  }

  int seg_count = xHttpRouteParseSegments_(path, &route->segments);
  if (seg_count < 0) {
    free((void *)route->method);
    free((void *)route->path);
    free(route);
    return xErrno_NoMemory;
  }
  route->segment_count = seg_count;

  if (m->routes_tail) {
    m->routes_tail->next = route;
  } else {
    m->routes = route;
  }
  m->routes_tail = route;

  return xErrno_Ok;
}

const xHttpRouteInfo *xHttpMuxResolve(void *router, xHttpCtx *ctx) {
  struct xHttpMux_ *m = (struct xHttpMux_ *)router;
  if (!m || !ctx || !ctx->internal_) return NULL;

  struct xHttpStream_ *stream = (struct xHttpStream_ *)ctx->internal_;

  int                    path_matched = 0;
  struct xHttpMuxRoute_ *r            = m->routes;
  struct xHttpParam_     params[XHTTP_MAX_PARAMS + 1];
  int                    param_count = 0;

  while (r) {
    if (xHttpRouteMatch_(r->segments, r->segment_count, ctx->url, params, &param_count)) {
      path_matched = 1;
      if (!r->method || strcasecmp(r->method, ctx->method) == 0) {
        /* Copy matched params to stream */
        for (int i = 0; i < param_count; i++) {
          stream->params[i] = params[i];
        }
        stream->params[param_count].name      = NULL;
        stream->params[param_count].value     = NULL;
        stream->params[param_count].value_len = 0;
        stream->param_count                   = param_count;
        return &r->info;
      }
    }
    r = r->next;
  }

  /* Path matched but no route's method matched → 405 Method Not Allowed.
   * Signal via the stream's pending_error so the server dispatches a 405
   * instead of the default 404. */
  if (path_matched) {
    stream->pending_error        = 405;
    stream->pending_error_reason = "Method Not Allowed";
  }
  return NULL;
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Server lifecycle
 * ═══════════════════════════════════════════════════════════════════════════
 */

xHttpServer xHttpServerCreate(const xHttpServerConf *conf) {
  xEventLoop loop = xEventLoopCurrent();
  if (!loop) return NULL;

  xNetIgnoreSigPipe();

  struct xHttpServer_ *s = (struct xHttpServer_ *)calloc(1, sizeof(*s));
  if (!s) return NULL;

  s->loop = loop;

  /* Apply configuration */
  if (conf) {
    s->resolve = conf->resolve;
    s->router  = conf->router;
#if X_TRACING
    s->manual_response_trace = conf->manual_response_trace;
#endif
    s->idle_timeout_ms =
      conf->idle_timeout_ms > 0 ? conf->idle_timeout_ms : XHTTP_DEFAULT_IDLE_TIMEOUT_MS;
    s->max_header_size =
      conf->max_header_size > 0 ? conf->max_header_size : XHTTP_DEFAULT_MAX_HEADER_SIZE;
  } else {
    s->resolve         = NULL;
    s->router          = NULL;
    s->idle_timeout_ms = XHTTP_DEFAULT_IDLE_TIMEOUT_MS;
    s->max_header_size = XHTTP_DEFAULT_MAX_HEADER_SIZE;
  }

  return (xHttpServer)s;
}

xErrno xHttpServerListen(xHttpServer server, const char *host, uint16_t port) {
  struct xHttpServer_ *s = (struct xHttpServer_ *)server;
  if (!s) return xErrno_InvalidArg;
  if (s->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  if (s->listener || s->draining || s->destroying) return xErrno_InvalidState;
  struct in_addr addr;
  if (host && inet_pton(AF_INET, host, &addr) != 1) return xErrno_InvalidArg;

  xTcpListenerConf conf = {0};
  conf.backlog          = SOMAXCONN;
  s->listener           = xTcpListenerCreate(host, port, &conf, on_tcp_accept, s);
  return s->listener ? xErrno_Ok : xErrno_SysError;
}

xErrno xHttpServerListenOn(xHttpServer server, xTcpListener listener) {
  struct xHttpServer_ *s = (struct xHttpServer_ *)server;
  if (!s || !listener) return xErrno_InvalidArg;
  if (s->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  if (s->listener || s->draining || s->destroying) return xErrno_InvalidState;
  xErrno rc = xTcpListenerSetCallback(listener, on_tcp_accept, s);
  if (rc == xErrno_Ok) s->listener = listener;
  return rc;
}

static uint16_t listener_port(xTcpListener listener) {
  int fd = xSocketFd(xTcpListenerSocket(listener));
  if (fd < 0) return 0;
  struct sockaddr_in addr;
  socklen_t          len = sizeof(addr);
  if (xNetGetSockName(fd, (struct sockaddr *)&addr, &len) != 0) return 0;
  return ntohs(addr.sin_port);
}

uint16_t xHttpServerPort(xHttpServer server) {
  struct xHttpServer_ *s = (struct xHttpServer_ *)server;
  if (!s) return 0;
  return listener_port(s->listener ? s->listener : s->tls_listener);
}

static void stop_https(struct xHttpServer_ *s) {
  xTcpListenerDestroy(s->tls_listener);
  s->tls_listener = NULL;
}

static void server_stop_listening(struct xHttpServer_ *s) {
  xTcpListenerDestroy(s->listener);
  s->listener = NULL;
  stop_https(s);
#ifdef X_HAS_HTTP3
  /* Existing QUIC sessions retain the UDP socket through their drain. */
  xQuicEndpointDestroy(s->h3_endpoint);
  s->h3_endpoint = NULL;
#endif
}

/* Multiple connections can close each other from their route callbacks.
 * Deliver the drain notification (or free the server) only after the
 * outermost close, when no callback still borrows the server. */
void xHttpServerFinishClose(struct xHttpServer_ *s) {
  if (--s->closing) return;
  if (s->destroying) {
    xTlsCtxDestroy(s->tls_ctx);
    if (s->aux_free) s->aux_free(s->aux_data);
    free(s);
  } else if (!s->conns && (!s->drain_websockets || !s->ws_conns) && s->on_drained) {
    xHttpDrainedFunc done = s->on_drained;
    s->on_drained         = NULL;
    done(s->drain_arg);
  }
}

void xHttpServerDestroy(xHttpServer server) {
  struct xHttpServer_ *s = (struct xHttpServer_ *)server;
  if (!s || s->destroying) return;
  ++s->closing;
  s->destroying = 1;
  server_stop_listening(s);

  /* A pending upgrade still belongs to xWsUpgrade until on_open runs. */
  while (s->ws_conns) {
    if (s->ws_conns->opened)
      xWsAbort(s->ws_conns);
    else
      xWsConnDestroy(s->ws_conns);
  }

  /* Close all active connections */
  while (s->conns) {
    xHttpConnClose(s->conns);
  }

  xHttpServerFinishClose(s);
}

/* ── Configuration ─────────────────────────────────────────────────────── */

xErrno xHttpServerSetMaxHeaderSize(xHttpServer server, size_t max_size) {
  if (!server) return xErrno_InvalidArg;
  if (max_size == 0) return xErrno_InvalidArg;
  struct xHttpServer_ *s = (struct xHttpServer_ *)server;
  s->max_header_size     = max_size;
  return xErrno_Ok;
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Connection accept & management
 * ═══════════════════════════════════════════════════════════════════════════
 */

void xHttpConnAttach(struct xHttpServer_ *s, struct xHttpConn_ *conn) {
  conn->server     = s;
  conn->keep_alive = 1;
  xIOBufferInit(&conn->read_buf);
  xIOBufferInit(&conn->write_buf);
  if (conn->sock) {
    /* Streaming responses also write short HTTP/1 chunk terminators.
     * Let the tail through while earlier data awaits acknowledgement. */
    int enabled = 1;
    xNetSetSockOpt(xSocketFd(conn->sock), IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
  }
  if (conn->sock && s->idle_timeout_ms > 0) xSocketSetTimeout(conn->sock, s->idle_timeout_ms, 0);
  conn->next = s->conns;
  if (s->conns) s->conns->prev = conn;
  s->conns = conn;
}

static void on_tcp_accept(xTcpListener listener, xTcpConn tcp, const struct sockaddr *addr,
                          socklen_t len, void *arg) {
  (void)listener;
  (void)addr;
  (void)len;
  struct xHttpServer_ *s    = (struct xHttpServer_ *)arg;
  struct xHttpConn_   *conn = (struct xHttpConn_ *)calloc(1, sizeof(*conn));
  if (!conn) {
    xTcpConnClose(tcp);
    return;
  }

  /* The TCP listener has already registered the fd and completed any
   * handshake. Keep the same socket and transport through HTTP upgrades. */
  conn->sock      = xTcpConnTakeSocket(tcp);
  conn->transport = xTcpConnTakeTransport(tcp);
  xTcpConnClose(tcp);
  conn->handshake_done = 1;
  xSocketSetCallback(conn->sock, on_conn_event, conn);
  xHttpConnAttach(s, conn);
  if (conn->transport.handshake) {
    /* A TLS accept leaves the socket disarmed. The final handshake read
     * may already have buffered the first request in the transport. */
    if (xSocketSetMask(conn->sock, xEvent_Read) != xErrno_Ok)
      xHttpConnClose(conn);
    else
      on_conn_event(conn->sock, xEvent_Read, conn);
  }
}

struct xHttpStream_ *xHttpStreamCreate(struct xHttpConn_ *conn, int64_t stream_id) {
  struct xHttpStream_ *stream = (struct xHttpStream_ *)calloc(1, sizeof(struct xHttpStream_));
  if (!stream) return NULL;

  stream->conn      = conn;
  stream->stream_id = stream_id;

  stream->writer.status_code  = 200;
  stream->writer.headers      = NULL;
  stream->writer.headers_tail = NULL;
  stream->writer.sent         = 0;
  stream->writer.streaming    = 0;
  stream->writer.framed       = 0;
  stream->writer.stream       = stream;

  return stream;
}

static void free_fields(struct xHttpHeader_ *field) {
  while (field) {
    struct xHttpHeader_ *next = field->next;
    free(field);
    field = next;
  }
}

void xHttpStreamDestroy(struct xHttpStream_ *stream) {
  if (!stream) return;

#if X_TRACING
  xHttpTraceEnd(&stream->trace, 0);
#endif
  free(stream->method);
  xBufferDestroy(stream->url);
  xBufferDestroy(stream->headers_raw);
  xBufferDestroy(stream->deferred_body);

  free_fields(stream->writer.headers);
  free_fields(stream->writer.trailers);
  free(stream);
}

void xHttpStreamReset(struct xHttpStream_ *stream) {
  if (!stream) return;

#if X_TRACING
  xHttpTraceEnd(&stream->trace, 0);
#endif
  free(stream->method);
  stream->method = NULL;
  xBufferReset(stream->url);
  xBufferReset(stream->headers_raw);
  xBufferDestroy(stream->deferred_body);
  stream->deferred_body = NULL;
  stream->body_paused   = 0;

  stream->header_bytes         = 0;
  stream->has_authority        = false;
  stream->request_complete     = 0;
  stream->pending_error        = 0;
  stream->pending_error_reason = NULL;
  stream->route_info           = NULL;
  stream->request_aborted      = 0;
  stream->user                 = NULL;
  stream->param_count          = 0;
  stream->params[0].name       = NULL;

  free_fields(stream->writer.headers);
  free_fields(stream->writer.trailers);
  stream->writer.status_code   = 200;
  stream->writer.headers       = NULL;
  stream->writer.headers_tail  = NULL;
  stream->writer.trailers      = NULL;
  stream->writer.trailers_tail = NULL;
  stream->writer.sent          = 0;
  stream->writer.streaming     = 0;
  stream->writer.framed        = 0;
#if X_TRACING
  memset(&stream->trace, 0, sizeof(stream->trace));
#endif
}

static void conn_reset_request_state(struct xHttpConn_ *conn) {
  if (conn->stream) {
    xHttpStreamReset(conn->stream);
  }
  if (conn->proto.reset) {
    conn->proto.reset(conn);
  }
  /* A pipelined request can already be entirely in read_buf. Dispatch on
   * the next writable event so we never reuse a ctx inside its own send. */
  if (!xIOBufferEmpty(&conn->read_buf)) xSocketSetMask(conn->sock, xEvent_Write);
}

void xHttpConnResetParser(struct xHttpConn_ *conn) {
  conn_reset_request_state(conn);
}

static void conn_destroy(struct xHttpConn_ *conn) {
  struct xHttpServer_ *server = conn->server;
  xIOBufferDeinit(&conn->read_buf);
  xIOBufferDeinit(&conn->write_buf);

  if (conn->proto.destroy) {
    conn->proto.destroy(conn);
  }

  xHttpStreamDestroy(conn->stream);
  free(conn);
  /* Keep the server alive through the last parser or writer callback,
   * even when that callback destroyed its own listener. */
  xHttpServerFinishClose(server);
}

void xHttpConnFinishDispatch(struct xHttpConn_ *conn, int rc) {
  --conn->dispatch_depth;
  if (conn->closed) {
    if (!conn->dispatch_depth) conn_destroy(conn);
  } else if (rc < 0 || conn->write_failed) {
    xHttpConnClose(conn);
  }
}

static xErrno server_shutdown(xHttpServer server, xHttpDrainedFunc on_drained, void *arg,
                              int websockets) {
  struct xHttpServer_ *s = (struct xHttpServer_ *)server;
  if (!s) return xErrno_InvalidArg;
  if (s->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  if (s->draining || s->destroying) return xErrno_InvalidState;

  ++s->closing;
  s->draining         = 1;
  s->on_drained       = on_drained;
  s->drain_arg        = arg;
  s->drain_websockets = websockets;
  server_stop_listening(s);

  if (websockets) {
    s->ws_drain_next = s->ws_conns;
    while (s->ws_drain_next) {
      struct xWsConn_ *ws = s->ws_drain_next;
      s->ws_drain_next    = ws->next;
      xWsConnClose(ws, XWS_CLOSE_GOING_AWAY, NULL, 0);
    }
  }

  s->drain_next = s->conns;
  while (s->drain_next) {
    struct xHttpConn_ *conn = s->drain_next;
    s->drain_next           = conn->next;
    if (conn->proto.shutdown) {
      /* Flushing GOAWAY can run stream callbacks and close the connection. */
      ++conn->dispatch_depth;
      xHttpConnFinishDispatch(conn, conn->proto.shutdown(conn));
    } else {
      /* Keep an admitted HTTP/1 request through its final write. An idle
       * keep-alive socket or an incomplete header has no handler to drain. */
      conn->keep_alive = 0;
      if ((!conn->stream || !conn->stream->route_info) && xIOBufferEmpty(&conn->write_buf))
        xHttpConnClose(conn);
    }
  }
  xHttpServerFinishClose(s);
  return xErrno_Ok;
}

xErrno xHttpServerShutdown(xHttpServer server, xHttpDrainedFunc on_drained, void *arg) {
  return server_shutdown(server, on_drained, arg, 0);
}

xErrno xHttpServerShutdownAll(xHttpServer server, xHttpDrainedFunc on_drained, void *arg) {
  return server_shutdown(server, on_drained, arg, 1);
}

static void conn_finish_socket(xSocket sock) {
  /* A peer can still have SETTINGS acknowledgements or other frames in
   * flight after GOAWAY. Closing with unread bytes can reset TCP and lose
   * the final response. Bound the discard to the bytes already queued. */
  int fd = xSocketFd(sock);
  xNetShutdown(fd, SHUT_WR);
#if X_SIMULATION
  /* Only kernel sockets need the FIONREAD workaround for close with unread data. */
  if (xSimIsFd(fd)) return;
#endif
  int queued = 0;
  if (ioctl(fd, FIONREAD, &queued) != 0) return;
  while (queued > 0) {
    char    buf[4096];
    size_t  limit = (size_t)queued < sizeof(buf) ? (size_t)queued : sizeof(buf);
    ssize_t n     = xNetRecv(fd, buf, limit, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    queued -= (int)n;
  }
}

void xHttpConnClose(struct xHttpConn_ *conn) {
  if (!conn || conn->closed) return;
  struct xHttpServer_ *s = conn->server;
  conn->closed           = 1;
  ++s->closing;
  if (s->drain_next == conn) s->drain_next = conn->next;

  if (conn->prev)
    conn->prev->next = conn->next;
  else
    s->conns = conn->next;
  if (conn->next) conn->next->prev = conn->prev;
  conn->prev = NULL;
  conn->next = NULL;

  if (conn->transport.destroy) {
    conn->transport.destroy(conn->transport.ctx);
    conn->transport.ctx = NULL;
  }
  if (conn->sock) {
    if (s->draining && !s->destroying) conn_finish_socket(conn->sock);
    xSocketDestroy(conn->sock);
    conn->sock = NULL;
  }

  /* The route belongs to the router, which can be destroyed as soon as
   * the server closes. Notify it now, even when the parser is still live.
   * on_done may already have released the per-request user data. */
  if (conn->proto.close_streams)
    conn->proto.close_streams(conn);
  else
    xHttpStreamNotifyClose(conn->stream);

  /* conn_destroy releases the server's close reference once all nested
   * protocol and application callbacks have returned. */
  if (!conn->dispatch_depth) conn_destroy(conn);
}

void xHttpConnHijack(struct xHttpConn_ *conn) {
  if (!conn) return;
  /* The new protocol owns the transport and socket. */
  conn->sock              = NULL;
  conn->transport.destroy = NULL;
  conn->transport.ctx     = NULL;
  xHttpConnClose(conn);
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Connection I/O event handler
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* Return 1 while waiting for a fragmented HTTP/2 preface. A mismatch
 * selects HTTP/1 immediately, including a short first read. */
static int conn_select_protocol(struct xHttpConn_ *conn, const char *data, size_t len) {
  if (conn->transport.alpn) {
    const char *protocol = conn->transport.alpn(conn->transport.ctx);
    return protocol && strcmp(protocol, "h2") == 0 ? xHttpProtoH2Init(conn)
                                                   : xHttpProtoH1Init(conn);
  }
  static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
  size_t            prefix    = len < sizeof(preface) - 1 ? len : sizeof(preface) - 1;
  if (memcmp(data, preface, prefix) != 0) return xHttpProtoH1Init(conn);
  if (len < sizeof(preface) - 1) return 1;
  return xHttpProtoH2Init(conn);
}

static void on_conn_event(xSocket sock, xEventMask mask, void *arg) {
  struct xHttpConn_ *conn = (struct xHttpConn_ *)arg;

  if (conn->closed) return;

  if (mask & xEvent_Timeout) {
    xHttpConnClose(conn);
    return;
  }

  if (conn->writing && (mask & xEvent_Write)) {
    /* conn_write_ready may close the connection (e.g. when keep_alive=0
     * and the write buffer finishes draining). If it did, conn is freed
     * and we must not touch it — bail out before the Read/handshake paths
     * below turn this into a use-after-free. */
    if (conn_write_ready(conn)) return;
  }

  if (!conn->handshake_done && conn->transport.handshake) {
    int hs = conn->transport.handshake(conn->transport.ctx);
    switch (hs) {
    case xTransportResult_Done:
      conn->handshake_done = 1;
      /* A writable socket remains ready after the final handshake write.
       * Switch back to reads and consume any buffered application data. */
      if (mask & xEvent_Write) {
        xSocketSetMask(sock, xEvent_Read);
        mask |= xEvent_Read;
      }
      break;
    case xTransportResult_WantRead:
      xSocketSetMask(sock, xEvent_Read);
      return;
    case xTransportResult_WantWrite:
      xSocketSetMask(sock, xEvent_Write);
      return;
    case xTransportResult_Error:
    default:
      xLog(false, "xhttp: TLS handshake failed");
      xHttpConnClose(conn);
      return;
    }
  }

  if (conn->stream && conn->stream->body_paused) return;
  int buffered = conn->proto.reset && !xIOBufferEmpty(&conn->read_buf);
  if (buffered && !conn->stream->request_complete) {
    xSocketSetMask(sock, xEvent_Read);
    mask |= xEvent_Read;
  }
  if (mask & xEvent_Read) {
    for (;;) {
      if (!buffered) {
        ssize_t n = xIOBufferReadWith(&conn->read_buf, conn->transport.read, conn->transport.ctx);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) {
          xHttpConnClose(conn);
          return;
        }
      }
      buffered = 0;
      if (conn->stream && conn->stream->request_complete) {
        /* One HTTP/1 response is still pending. Bound read-ahead to one
         * buffer and let the kernel apply backpressure until it finishes. */
        if (xSocketSetMask(sock, conn->writing ? xEvent_Write : 0) != xErrno_Ok)
          xHttpConnClose(conn);
        return;
      }

      /* Each read fills at most one block. Only a partial preface needs
       * another read before parsing, and it fits in the same block. */
      xIOBufferRef input = conn->read_buf.refs[0];
      const char  *data  = input.block->data + input.offset;
      if (!conn->proto.on_data) {
        int rc = conn_select_protocol(conn, data, input.length);
        if (rc < 0) {
          xHttpConnClose(conn);
          return;
        }
        if (rc > 0) continue;
      }

      /* Detach input before callbacks can reuse read_buf for pipelining
       * or transfer it to an upgraded connection. */
      xIOBlockRetain(input.block);
      xIOBufferConsume(&conn->read_buf, input.length);
      ++conn->dispatch_depth;
      int rc = conn->proto.on_data(conn, data, input.length);
      xIOBlockRelease(input.block);

      if (!conn->closed && !conn->write_failed && rc > 0 && !conn->stream->body_paused) {
        conn_dispatch_request(conn);
      }
      --conn->dispatch_depth;
      if (conn->closed) {
        if (!conn->dispatch_depth) conn_destroy(conn);
        return;
      }
      if (conn->write_failed) {
        xHttpConnClose(conn);
        return;
      }

      if (rc < 0) {
        if (conn->proto.flush_frames) {
          xHttpConnClose(conn);
          return;
        }
        /* HTTP/1 parsing stopped. No further upload completion can arrive. */
        if (conn->stream) {
          conn->stream->request_aborted = 1;
          conn->stream->body_paused     = 0;
        }
        if (conn->stream && conn->stream->pending_error) {
          int         code                   = conn->stream->pending_error;
          const char *reason                 = conn->stream->pending_error_reason;
          conn->stream->pending_error        = 0;
          conn->stream->pending_error_reason = NULL;
          xHttpConnSendError(conn, code, reason);
        } else {
          xHttpConnSendError(conn, 400, "Bad Request");
        }
        conn_after_response(conn);
        return;
      }

      if (conn->stream && conn->stream->body_paused) {
        if (xSocketSetMask(sock, conn->writing ? xEvent_Write : 0) != xErrno_Ok)
          xHttpConnClose(conn);
        return;
      }
      if (rc > 0) {
        /* A route may have sent the response from any request callback.
         * Wait for both the parser and on_done to release the context. */
        if (conn->stream->writer.sent) conn_after_response(conn);
        return;
      }
    }
  }
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Route resolution
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* HPACK and QPACK deliver the same decoded fields. Preserve the original
 * request buffers while reading any later trailer section. */
int xHttpStreamAddField(struct xHttpStream_ *stream, const uint8_t *name, size_t namelen,
                        const uint8_t *value, size_t valuelen) {
  if (stream->pending_error || !xHttpStreamAcceptHeaderBytes(stream, namelen) ||
      !xHttpStreamAcceptHeaderBytes(stream, valuelen))
    return 0;
  if (namelen && name[0] == ':') {
    if (namelen == 7 && !memcmp(name, ":method", 7)) {
      free(stream->method);
      stream->method = strndup((const char *)value, valuelen);
      return stream->method ? 0 : -1;
    }
    if (namelen == 5 && !memcmp(name, ":path", 5)) {
      if (!stream->url) stream->url = xBufferCreate(256);
      if (!stream->url) return -1;
      xBufferReset(stream->url);
      return xBufferAppend(&stream->url, (const char *)value, valuelen) == xErrno_Ok ? 0 : -1;
    }
    if (namelen != 10 || memcmp(name, ":authority", 10)) return 0;
    /* Present the authority through the same Host field as HTTP/1.
     * Pseudo-fields precede regular fields on both multiplexed protocols. */
    name                  = (const uint8_t *)"host";
    namelen               = 4;
    stream->has_authority = true;
  } else if (stream->has_authority && namelen == 4 && !memcmp(name, "host", 4)) {
    return 0;
  }
  xBuffer *raw = &stream->headers_raw;
  if (!*raw) *raw = xBufferCreate(512);
  if (!*raw || xBufferAppend(raw, (const char *)name, namelen) != xErrno_Ok ||
      xBufferAppend(raw, ": ", 2) != xErrno_Ok ||
      (valuelen && xBufferAppend(raw, (const char *)value, valuelen) != xErrno_Ok) ||
      xBufferAppend(raw, "\r\n", 2) != xErrno_Ok)
    return -1;
  return 0;
}

const char *xHttpStreamAltSvc(struct xHttpStream_ *stream) {
#ifdef X_HAS_HTTP3
  struct xHttpConn_ *conn = stream->conn;
  if (!conn->tls_listener || !conn->server->h3_endpoint) return NULL;
  for (struct xHttpHeader_ *h = stream->writer.headers; h; h = h->next)
    if (!strcasecmp(h->key, "alt-svc")) return NULL;
  return conn->server->alt_svc;
#else
  (void)stream;
  return NULL;
#endif
}

/**
 * Resolve the route for a stream after headers are complete.
 * Builds the xHttpCtx from stream state, calls the server's resolver,
 * and stores the route_info on the stream. If no route matches, sets
 * pending_error to 404.
 */
void xHttpStreamResolve(struct xHttpStream_ *stream) {
  struct xHttpConn_   *conn = stream->conn;
  struct xHttpServer_ *s    = conn->server;

  /* NUL-terminate buffers for C string usage */
  if ((stream->url && xBufferAppend(&stream->url, "", 1) != xErrno_Ok) ||
      (stream->headers_raw && xBufferAppend(&stream->headers_raw, "", 1) != xErrno_Ok)) {
    stream->pending_error        = 500;
    stream->pending_error_reason = "Internal Server Error";
    return;
  }

  /* Build the per-request xHttpCtx */
  memset(&stream->ctx, 0, sizeof(stream->ctx));
  stream->ctx.http_version = conn->proto.version;
  stream->ctx.method       = conn->proto.method ? conn->proto.method(stream) : stream->method;
  if (!stream->ctx.method) {
    stream->pending_error        = 400;
    stream->pending_error_reason = "Bad Request";
    return;
  }
  stream->ctx.url     = stream->url ? (const char *)xBufferData(stream->url) : "/";
  stream->ctx.headers = stream->headers_raw ? (const char *)xBufferData(stream->headers_raw) : "";
  stream->ctx.headers_len = stream->headers_raw ? xBufferLen(stream->headers_raw) - 1 : 0;
  stream->ctx.internal_   = stream;

  /* Call the resolver */
#if X_TRACING
  if (!s->manual_response_trace) xHttpTraceBegin(&stream->trace, xTraceCurrent());
#endif
  if (s->resolve) {
    const xHttpRouteInfo *route = s->resolve(s->router, &stream->ctx);
    if (conn->closed) return;
    stream->route_info = route;
  } else {
    stream->route_info = NULL;
  }

  if (!stream->route_info) {
    /* Resolver may have already set a more specific error (e.g. 405). */
    if (!stream->pending_error) {
      stream->pending_error        = 404;
      stream->pending_error_reason = "Not Found";
    }
    return;
  }

  /* Call on_request if present */
  if (stream->route_info->on_request) {
    int rc = stream->route_info->on_request(&stream->ctx, stream->route_info->arg);
    if (rc != 0) {
      stream->request_aborted = 1;
    }
  }
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Request dispatch
 * ═══════════════════════════════════════════════════════════════════════════
 */

static void conn_dispatch_request(struct xHttpConn_ *conn) {
  struct xHttpStream_ *stream = conn->stream;

  /* If there was a pending error (404, 413, etc.), send it */
  if (stream->pending_error) {
    int         code             = stream->pending_error;
    const char *reason           = stream->pending_error_reason;
    stream->pending_error        = 0;
    stream->pending_error_reason = NULL;
    xHttpConnSendError(conn, code, reason);
    return;
  }

  /* If on_request aborted, send 500 if nothing was sent */
  if (stream->request_aborted) {
    if (!stream->writer.sent && !stream->writer.streaming) {
      xHttpConnSendError(conn, 500, "Internal Server Error");
    }
    return;
  }

  if (stream->route_info && stream->route_info->on_done) {
    void *arg = stream->user ? stream->user : stream->route_info->arg;
    stream->route_info->on_done(&stream->ctx, arg);
  }

  /* A handler may send its response later from another callback. */
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  xHttpCtx write functions
 * ═══════════════════════════════════════════════════════════════════════════
 */

xErrno xHttpCtxPauseBody(xHttpCtx *ctx) {
  if (!ctx || !ctx->internal_) return xErrno_InvalidArg;
  struct xHttpStream_ *stream = (struct xHttpStream_ *)ctx->internal_;
  if (!stream->in_body_callback || stream->conn->closed) return xErrno_InvalidState;
  stream->body_paused = 1;
  return xErrno_Ok;
}

xErrno xHttpCtxResumeBody(xHttpCtx *ctx) {
  if (!ctx || !ctx->internal_) return xErrno_InvalidArg;
  struct xHttpStream_ *stream = (struct xHttpStream_ *)ctx->internal_;
  struct xHttpConn_   *conn   = stream->conn;
  if (conn->closed || !stream->body_paused || conn->dispatch_depth) return xErrno_InvalidState;
  if (conn->server->loop != xEventLoopCurrent()) return xErrno_InvalidContext;

  /* Hold the context through a callback that pauses again, sends a
   * response or destroys the entire server. */
  ++conn->dispatch_depth;
  stream->body_paused   = 0;
  xBuffer pending       = stream->deferred_body;
  stream->deferred_body = NULL;
  int rc                = 0;
  if (pending) {
    rc = xHttpStreamReceiveBody(stream, (const char *)xBufferData(pending), xBufferLen(pending));
    xBufferDestroy(pending);
  }
  if (!rc && !stream->body_paused) {
    if (conn->proto.resume_body) {
      rc = conn->proto.resume_body(stream);
    } else if (stream->request_complete || stream->pending_error) {
      if (stream->pending_error) stream->request_aborted = 1;
      conn_dispatch_request(conn);
    }
  }
  --conn->dispatch_depth;
  if (conn->closed) {
    conn_destroy(conn);
    return xErrno_Ok;
  }
  if (rc < 0 || conn->write_failed) {
    xHttpConnClose(conn);
    return xErrno_SysError;
  }
  if (conn->proto.resume_body || stream->body_paused) return xErrno_Ok;

  xEventMask mask = conn->writing ? xEvent_Read | xEvent_Write : xEvent_Read;
  if (xSocketSetMask(conn->sock, mask) != xErrno_Ok) {
    xHttpConnClose(conn);
    return xErrno_SysError;
  }
  if (stream->request_complete || stream->request_aborted) {
    if (stream->writer.sent) conn_after_response(conn);
  } else {
    /* TLS may already hold decrypted data and edge-triggered sockets
     * need a read even if no further readiness notification arrives. */
    on_conn_event(conn->sock, xEvent_Read, conn);
  }
  return xErrno_Ok;
}

void xHttpCtxSetStatus(xHttpCtx *ctx, int code) {
  if (!ctx) return;
  ctx->status_code            = code;
  struct xHttpStream_ *stream = (struct xHttpStream_ *)ctx->internal_;
  if (stream) stream->writer.status_code = code;
}

static int valid_trailer(char *key, size_t key_len, const char *value, size_t len) {
  if (!xHttpValidFieldName(key, key_len) || !xHttpValidFieldValue(value, len)) return 0;
  if (len &&
      (value[0] == ' ' || value[0] == '\t' || value[len - 1] == ' ' || value[len - 1] == '\t'))
    return 0;
  for (size_t i = 0; i < key_len; ++i) {
    if (key[i] >= 'A' && key[i] <= 'Z') key[i] = (char)(key[i] + 'a' - 'A');
  }
  return !xHttpConnectionField(key) && !xHttpFramingOrRoutingField(key);
}

static xErrno append_field(struct xHttpHeader_ **head, struct xHttpHeader_ **tail, const char *key,
                           const char *value, int trailer) {
  size_t key_size   = strlen(key) + 1;
  size_t value_size = strlen(value) + 1;
  if (key_size > SIZE_MAX - sizeof(struct xHttpHeader_) ||
      value_size > SIZE_MAX - sizeof(struct xHttpHeader_) - key_size)
    return xErrno_NoMemory;

  struct xHttpHeader_ *h = malloc(sizeof(*h) + key_size + value_size);
  if (!h) return xErrno_NoMemory;
  h->key   = (char *)(h + 1);
  h->value = h->key + key_size;
  h->next  = NULL;
  memcpy(h->key, key, key_size);
  if (trailer && !valid_trailer(h->key, key_size - 1, value, value_size - 1)) {
    free(h);
    return xErrno_InvalidArg;
  }
  memcpy(h->value, value, value_size);

  if (*tail)
    (*tail)->next = h;
  else
    *head = h;
  *tail = h;
  return xErrno_Ok;
}

xErrno xHttpCtxSetHeader(xHttpCtx *ctx, const char *key, const char *value) {
  if (!ctx || !ctx->internal_ || !key || !value) return xErrno_InvalidArg;
  struct xHttpStream_ *stream = ctx->internal_;
  return append_field(&stream->writer.headers, &stream->writer.headers_tail, key, value, 0);
}

xErrno xHttpCtxSetTrailer(xHttpCtx *ctx, const char *key, const char *value) {
  if (!ctx || !ctx->internal_ || !key || !value) return xErrno_InvalidArg;
  struct xHttpStream_ *stream = ctx->internal_;
  struct xHttpConn_   *conn   = stream->conn;
  if (conn->proto.version != xHttpVersion_H2) return xErrno_NotSupported;
  if (conn->closed || conn->write_failed || stream->writer.sent) return xErrno_InvalidState;
  if (conn->server->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  return append_field(&stream->writer.trailers, &stream->writer.trailers_tail, key, value, 1);
}

static xErrno conn_write_response(struct xHttpConn_ *conn, int rc, int final) {
  if (rc < 0) conn->write_failed = 1;
  if (!conn->proto.flush_frames) xHttpConnTryFlush(conn);
  if (conn->write_failed) {
    /* A synchronous callback still owns its request data until it returns. */
    if (!conn->dispatch_depth) xHttpConnClose(conn);
    return xErrno_SysError;
  }
  if (!conn->proto.flush_frames) {
    if (final && !conn->dispatch_depth) conn_after_response(conn);
    return xErrno_Ok;
  }

  /* An HTTP/2 read dispatch flushes once after all callbacks. A handler
   * completing later must drive the session itself. Stream close callbacks
   * can destroy the server during the flush. */
  if (conn->dispatch_depth) return xErrno_Ok;
  ++conn->dispatch_depth;
  rc = conn->proto.flush_frames(conn);
  xHttpConnFinishDispatch(conn, rc);
  return rc < 0 ? xErrno_SysError : xErrno_Ok;
}

xErrno xHttpCtxSend(xHttpCtx *ctx, const char *body, size_t body_len) {
  if (!ctx) return xErrno_InvalidArg;
  struct xHttpStream_ *stream = (struct xHttpStream_ *)ctx->internal_;
  if (!stream) return xErrno_InvalidArg;
  struct xHttpResponseWriter_ *w = &stream->writer;

  if (stream->conn->closed || w->sent || w->streaming) return xErrno_InvalidState;
  if (w->on_writable) return xErrno_Busy;
  w->sent = 1;

  struct xHttpConn_ *conn = stream->conn;
#if X_TRACING
  xHttpTraceState trace       = xHttpTraceTake(&stream->trace);
  int             status_code = w->status_code;
#endif
  int rc = conn->proto.send_response(stream, w->status_code, w->headers, body, body_len);
  rc     = conn_write_response(conn, rc, 1);
#if X_TRACING
  int value = rc == xErrno_Ok ? status_code : 0;
  xHttpTraceEnd(&trace, (uint64_t)(unsigned)value);
#endif
  return rc;
}

xErrno xHttpCtxWrite(xHttpCtx *ctx, const char *data, size_t len) {
  if (!ctx) return xErrno_InvalidArg;
  struct xHttpStream_ *stream = (struct xHttpStream_ *)ctx->internal_;
  if (!stream) return xErrno_InvalidArg;
  struct xHttpResponseWriter_ *w = &stream->writer;

  if (stream->conn->closed || w->sent) return xErrno_InvalidState;
  if (w->on_writable) return xErrno_Busy;
  if (w->framed) return xErrno_InvalidState;

  struct xHttpConn_ *conn = stream->conn;
  int                rc   = conn->proto.write_data(stream, data, len);
  return conn_write_response(conn, rc, 0);
}

xErrno xHttpCtxTryWrite(xHttpCtx *ctx, const char *data, size_t len, xHttpDoneFunc ready,
                        void *arg) {
  if (!ctx || !ctx->internal_ || !ready || (!data && len)) return xErrno_InvalidArg;
  struct xHttpStream_         *stream = (struct xHttpStream_ *)ctx->internal_;
  struct xHttpResponseWriter_ *w      = &stream->writer;
  struct xHttpConn_           *conn   = stream->conn;
  if (conn->closed || !stream->route_info || (w->streaming && !w->framed) || w->sent)
    return xErrno_InvalidState;
  if (conn->server->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  if (w->on_writable) return xErrno_Busy;
  w->framed = 1;
  if (xHttpStreamWritable(stream)) {
    int rc = conn->proto.write_data(stream, data, len);
    return conn_write_response(conn, rc, 0);
  }
  w->on_writable  = ready;
  w->writable_arg = arg;
  ++conn->waiting_writers;
  return xErrno_Again;
}

xErrno xHttpCtxAbortStream(xHttpCtx *ctx) {
  if (!ctx || !ctx->internal_) return xErrno_InvalidArg;
  struct xHttpStream_ *stream = (struct xHttpStream_ *)ctx->internal_;
  struct xHttpConn_   *conn   = stream->conn;
  if (conn->closed || !stream->route_info ||
      (!stream->writer.streaming && !stream->writer.on_writable) || stream->writer.sent)
    return xErrno_InvalidState;
  if (conn->server->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  xHttpStreamCancelWait(stream);
  if (!conn->proto.abort_stream) {
#if X_TRACING
    xHttpTraceState trace = xHttpTraceTake(&stream->trace);
#endif
    xHttpConnClose(conn);
#if X_TRACING
    xHttpTraceEnd(&trace, 0);
#endif
    return xErrno_Ok;
  }
  stream->writer.sent = 1;
#if X_TRACING
  xHttpTraceState trace = xHttpTraceTake(&stream->trace);
#endif
  int rc = conn->proto.abort_stream(stream);
  rc     = conn_write_response(conn, rc, 1);
#if X_TRACING
  xHttpTraceEnd(&trace, 0);
#endif
  return rc;
}

xErrno xHttpCtxEndStream(xHttpCtx *ctx) {
  if (!ctx || !ctx->internal_) return xErrno_InvalidArg;
  struct xHttpStream_ *stream = (struct xHttpStream_ *)ctx->internal_;
  struct xHttpConn_   *conn   = stream->conn;

  if (conn->closed) return xErrno_InvalidState;
  if (stream->writer.on_writable) return xErrno_Busy;
  if (!stream->writer.streaming && !stream->writer.sent && stream->writer.trailers)
    return xHttpCtxSend(ctx, NULL, 0);
  if (stream->writer.streaming && !stream->writer.sent) {
#if X_TRACING
    xHttpTraceState trace       = xHttpTraceTake(&stream->trace);
    int             status_code = stream->writer.status_code;
#endif
    int rc = conn->proto.end_stream(stream);
    rc     = conn_write_response(conn, rc, 1);
#if X_TRACING
    int value = rc == xErrno_Ok ? status_code : 0;
    xHttpTraceEnd(&trace, (uint64_t)(unsigned)value);
#endif
    return rc;
  }
  conn_after_response(conn);
  return xErrno_Ok;
}

#if X_TRACING
xErrno xHttpCtxBeginTrace(xHttpCtx *ctx, xTraceContext context, xHttpResponseTraceFunc end,
                          void *arg) {
  if (!ctx || !ctx->internal_) return xErrno_InvalidArg;
  struct xHttpStream_ *stream = ctx->internal_;
  if (!stream->conn->server->manual_response_trace || stream->writer.sent ||
      stream->writer.streaming || stream->conn->closed || stream->trace.context.sink ||
      stream->trace.end)
    return xErrno_InvalidState;
  xHttpTraceBegin(&stream->trace, context);
  stream->trace.end = end;
  stream->trace.arg = arg;
  return xErrno_Ok;
}
#endif

xErrno xHttpCtxSetUser(xHttpCtx *ctx, void *user) {
  if (!ctx || !ctx->internal_) return xErrno_InvalidArg;
  struct xHttpStream_ *stream = (struct xHttpStream_ *)ctx->internal_;
  stream->user                = user;
  return xErrno_Ok;
}

size_t xHttpCtxActiveRequests(const xHttpCtx *ctx) {
  if (!ctx || !ctx->internal_) return 0;
  const struct xHttpStream_ *stream = ctx->internal_;
  return ctx->http_version == xHttpVersion_H1 ? 1 : stream->conn->active_requests;
}

void *xHttpCtxUser(xHttpCtx *ctx) {
  if (!ctx || !ctx->internal_) return NULL;
  struct xHttpStream_ *stream = (struct xHttpStream_ *)ctx->internal_;
  return stream->user;
}

const char *xHttpCtxParam(xHttpCtx *ctx, const char *name, size_t *len) {
  if (!ctx || !name || !ctx->internal_) return NULL;
  struct xHttpStream_ *stream = (struct xHttpStream_ *)ctx->internal_;

  for (int i = 0; i < stream->param_count; i++) {
    if (stream->params[i].name && strcmp(stream->params[i].name, name) == 0) {
      if (len) *len = stream->params[i].value_len;
      return stream->params[i].value;
    }
  }
  return NULL;
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Response flushing & lifecycle
 * ═══════════════════════════════════════════════════════════════════════════
 */

void xHttpConnTryFlush(struct xHttpConn_ *conn) {
  if (conn->write_failed) return;
  /* Drain to EAGAIN so edge-triggered backends can signal the next write.
   * Permanent failures must release even a partially buffered response. */
  while (!xIOBufferEmpty(&conn->write_buf)) {
    ssize_t n = xIOBufferWriteWith(&conn->write_buf, conn->transport.writev, conn->transport.ctx);
    if (n > 0) continue;
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
    conn->write_failed = 1;
    return;
  }

  int writing = !xIOBufferEmpty(&conn->write_buf);
  if (conn->writing == writing) return;
  conn->writing   = writing;
  xEventMask mask = writing ? xEvent_Read | xEvent_Write : xEvent_Read;
  if (!conn->proto.flush_frames && conn->stream && conn->stream->body_paused)
    mask = writing ? xEvent_Write : 0;
  if (xSocketSetMask(conn->sock, mask) != xErrno_Ok) conn->write_failed = 1;
}

void xHttpConnSendError(struct xHttpConn_ *conn, int status_code, const char *reason) {
  struct xHttpStream_ *stream = conn->stream;

  /* Callers can reach us on parse-error / OOM paths before a stream has
   * been created (e.g. proto init failed, or the very first request chunk
   * failed to allocate). Without a stream there is no writer state to
   * build a response with, so just mark the connection for close and let
   * the caller's lifecycle path tear it down. */
  if (!stream) {
    conn->keep_alive = 0;
    return;
  }

  if (conn->proto.version == xHttpVersion_H1) conn->keep_alive = 0;
  if (stream->writer.sent) return;

  /* The application may have replied before the upload was rejected.
   * Once headers are on the wire, terminate that response instead of
   * submitting a second header section with a new status. */
  xHttpStreamCancelWait(stream);
  if (stream->writer.streaming) {
    stream->writer.sent = 1;
#if X_TRACING
    xHttpTraceState trace = xHttpTraceTake(&stream->trace);
#endif
    int abort_rc = conn->proto.abort_stream ? conn->proto.abort_stream(stream) : 0;
    if (abort_rc < 0) {
      conn->write_failed = 1;
    }
#if X_TRACING
    xHttpTraceEnd(&trace, 0);
#endif
    return;
  }

  char body[256];
  int  body_len = snprintf(body, sizeof(body), "<html><body><h1>%d %s</h1></body></html>\r\n",
                           status_code, reason);

  stream->writer.status_code = status_code;

  /* Discard the handler's pending trailers along with its rejected response. */
  free_fields(stream->writer.trailers);
  stream->writer.trailers      = NULL;
  stream->writer.trailers_tail = NULL;
  append_field(&stream->writer.headers, &stream->writer.headers_tail, "Content-Type", "text/html",
               0);

  stream->writer.sent = 1;
#if X_TRACING
  xHttpTraceState trace = xHttpTraceTake(&stream->trace);
#endif
  int send_rc =
    conn->proto.send_response(stream, status_code, stream->writer.headers, body, (size_t)body_len);
  if (send_rc < 0) {
    conn->write_failed = 1;
  }
  if (!conn->proto.flush_frames) xHttpConnTryFlush(conn);
#if X_TRACING
  int value = send_rc >= 0 && !conn->write_failed ? status_code : 0;
  xHttpTraceEnd(&trace, (uint64_t)(unsigned)value);
#endif
}

static int conn_finish_response(struct xHttpConn_ *conn) {
  if (conn->write_failed) {
    xHttpConnClose(conn);
    return 1;
  }
  if (!xIOBufferEmpty(&conn->write_buf)) return 0;
  if (conn->stream && conn->stream->body_paused) return 0;
  /* A streaming writer can park while waiting for its next chunk. */
  if (conn->stream && conn->stream->writer.streaming && !conn->stream->writer.sent) return 0;
  if (!conn->keep_alive) {
    /* Shutdown disables reuse immediately, but an admitted HTTP/1 upload
     * may still be in progress when a deferred early response finishes. */
    if (conn->server->draining && conn->stream && !conn->stream->request_complete &&
        !conn->stream->request_aborted)
      return 0;
    xHttpConnClose(conn);
    return 1;
  }
  if (!conn->proto.flush_frames) {
    /* Keep an early reply's request state through the final upload chunk.
     * A keep-alive connection reuses the stream for a different request. */
    if (!conn->stream->request_complete) return 0;
    ++conn->dispatch_depth;
    xHttpStreamNotifyClose(conn->stream);
    --conn->dispatch_depth;
    if (conn->closed) {
      if (!conn->dispatch_depth) conn_destroy(conn);
      return 1;
    }
    conn_reset_request_state(conn);
  }
  if (conn->server->idle_timeout_ms > 0)
    xSocketSetTimeout(conn->sock, conn->server->idle_timeout_ms, 0);
  return 0;
}

int xHttpConnFlushWriteInternal(struct xHttpConn_ *conn) {
  if (!conn->waiting_writers) {
    xHttpConnTryFlush(conn);
  } else {
    ++conn->dispatch_depth;
    if (conn->proto.flush_frames) {
      if (conn->proto.flush_frames(conn) < 0) conn->write_failed = 1;
    } else {
      xHttpConnTryFlush(conn);
      if (!conn->write_failed) xHttpStreamNotifyWritable(conn->stream);
    }
    --conn->dispatch_depth;
    if (conn->closed) {
      if (!conn->dispatch_depth) conn_destroy(conn);
      return 1;
    }
  }
  return conn_finish_response(conn);
}

void xHttpConnFlushWrite(struct xHttpConn_ *conn) {
  xHttpConnFlushWriteInternal(conn);
}

static int conn_write_ready(struct xHttpConn_ *conn) {
  /* Returns 1 if the connection was closed (caller must stop touching conn),
   * 0 otherwise. */
  return xHttpConnFlushWriteInternal(conn);
}

static void conn_after_response(struct xHttpConn_ *conn) {
  /* Multiplexed protocols own each stream until the session reports its close. */
  if (conn->proto.flush_frames) return;
  conn_finish_response(conn);
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Public wrappers
 * ═══════════════════════════════════════════════════════════════════════════
 */

void xHttpConnDispatchRequest(struct xHttpConn_ *conn) {
  conn_dispatch_request(conn);
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  TLS support
 * ═══════════════════════════════════════════════════════════════════════════
 */

int xHttpServerSupportsHttp3(void) {
#ifdef X_HAS_HTTP3
  return 1;
#else
  return 0;
#endif
}

#ifdef X_HAS_HTTP3
/* Each transport selects its own ALPN list. Match the QUIC server's
 * client authentication policy on TCP, including explicit mTLS. */
static xTlsConf http3_tcp_config(const xTlsConf *config) {
  xTlsConf tcp    = *config;
  tcp.alpn        = NULL;
  tcp.skip_verify = config->skip_verify || !config->ca;
  return tcp;
}

xErrno xHttpServerJoinHttp3(xHttpServer server, xQuicDispatcher dispatcher, size_t worker,
                            const xTlsConf *config) {
  if (!server || !dispatcher || !config) return xErrno_InvalidArg;
  struct xHttpServer_ *s   = server;
  xTlsConf             tcp = http3_tcp_config(config);
  xErrno               rc  = xHttpServerSetTls(server, &tcp);
  if (rc) return rc;
  rc = xHttpProtoH3Listen(s, NULL, 0, dispatcher, worker, config);
  if (rc) {
    xTlsCtxDestroy(s->tls_ctx);
    s->tls_ctx = NULL;
  }
  return rc;
}
#endif

xErrno xHttpServerListenHttp3(xHttpServer server, const char *host, uint16_t port,
                              const xTlsConf *config) {
  if (!server || !config || !config->cert || !config->key) return xErrno_InvalidArg;
#ifdef X_HAS_HTTP3
  struct xHttpServer_ *s = server;
  xTlsConf             tcp = http3_tcp_config(config);
  /* The kernel chooses ephemeral TCP and UDP ports independently. When
   * TCP picks an occupied UDP port, try another pair before publishing it. */
  for (unsigned attempt = 1;; ++attempt) {
    xErrno rc = xHttpServerListenTls(server, host, port, &tcp);
    if (rc != xErrno_Ok) return rc;
    /* A separate plain HTTP listener, if present, owns xHttpServerPort(). */
    uint16_t bound = listener_port(s->tls_listener);
    errno          = 0;
    rc             = bound ? xHttpProtoH3Listen(s, host ? host : "0.0.0.0", bound, NULL, 0, config)
                           : xErrno_SysError;
    if (rc == xErrno_Ok) return xErrno_Ok;
    int saved = errno;
    stop_https(s);
    xTlsCtxDestroy(s->tls_ctx);
    s->tls_ctx = NULL;
    if (port || attempt == 8 || rc != xErrno_SysError || saved != EADDRINUSE) {
      errno = saved;
      return rc;
    }
  }
#else
  (void)host;
  (void)port;
  return xErrno_NotSupported;
#endif
}

xErrno xHttpServerSetTls(xHttpServer server, const xTlsConf *config) {
  if (!server || !config || !config->cert || !config->key) return xErrno_InvalidArg;
#if !defined(X_HAS_OPENSSL) && !defined(X_HAS_MBEDTLS)
  return xErrno_NotSupported;
#else
  struct xHttpServer_ *s = (struct xHttpServer_ *)server;
  if (s->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  if (s->tls_ctx || s->draining || s->destroying) return xErrno_InvalidState;

  static const char *http_alpn[] = {"h2", "http/1.1", NULL};
  xTlsConf           tls_conf    = *config;
  if (!tls_conf.alpn) tls_conf.alpn = http_alpn;
  s->tls_ctx = xTlsCtxCreate(&tls_conf);
  return s->tls_ctx ? xErrno_Ok : xErrno_SysError;
#endif
}

xErrno xHttpServerAcceptFd(xHttpServer server, int fd) {
  if (fd < 0) return xErrno_InvalidArg;
  struct xHttpServer_ *s = (struct xHttpServer_ *)server;
  if (!s || s->loop != xEventLoopCurrent() || s->draining || s->destroying) {
    xNetClose(fd);
    if (!s) return xErrno_InvalidArg;
    return s->loop != xEventLoopCurrent() ? xErrno_InvalidContext : xErrno_InvalidState;
  }
#if X_SIMULATION && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
  if (s->tls_ctx && xSimIsFd(fd)) {
    xNetClose(fd);
    return xErrno_NotSupported;
  }
#endif

  struct xHttpConn_ *conn = calloc(1, sizeof(*conn));
  if (!conn) {
    xNetClose(fd);
    return xErrno_NoMemory;
  }

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
  if (s->tls_ctx) {
    conn->tls_listener = 1;
    xTransportTlsServerInit(&conn->transport, s->tls_ctx, fd);
  } else
#endif
  {
    conn->handshake_done = 1;
    xTransportPlainInit(&conn->transport, fd);
  }
  if (conn->transport.read)
    conn->sock = xSocketCreateFromFd(fd, xEvent_Read | xEvent_LevelTriggered, on_conn_event, conn);
  if (!conn->sock) {
    if (conn->transport.destroy) conn->transport.destroy(conn->transport.ctx);
    free(conn);
    xNetClose(fd);
    return xErrno_SysError;
  }
  xHttpConnAttach(s, conn);
  return xErrno_Ok;
}

static void accept_https(xTcpListener listener, int fd, const struct sockaddr *addr, socklen_t len,
                         void *arg) {
  (void)listener;
  (void)addr;
  (void)len;
  xHttpServerAcceptFd(arg, fd);
}

xErrno xHttpServerListenTls(xHttpServer server, const char *host, uint16_t port,
                            const xTlsConf *config) {
  xErrno rc = xHttpServerSetTls(server, config);
  if (rc != xErrno_Ok) return rc;

  struct xHttpServer_ *s    = (struct xHttpServer_ *)server;
  xTcpListenerConf     conf = {0};
  conf.backlog              = SOMAXCONN;
  s->tls_listener           = xTcpListenerCreateFd(host, port, &conf, accept_https, s);
  if (s->tls_listener) return xErrno_Ok;

  rc = errno == EINVAL ? xErrno_InvalidArg : xErrno_SysError;
  xTlsCtxDestroy(s->tls_ctx);
  s->tls_ctx = NULL;
  return rc;
}
