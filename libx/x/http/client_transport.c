/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "client_private.h"

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#endif
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <x/base/time.h>

static void start_tcp(xClientConn *conn);

static void stop_timer(xTimer *timer) {
  if (*timer) xTimerStop(*timer);
  *timer = NULL;
}

static void close_tcp(xClientConn *conn) {
  if (conn->connector) xTcpConnectCancel(conn->connector);
  conn->connector = NULL;
  if (conn->tcp) xTcpConnClose(conn->tcp);
  conn->tcp = NULL;
  if (conn->tunnel) xHttpTunnelDestroy(conn->tunnel);
  conn->tunnel = NULL;
  free(conn->rx);
  conn->rx       = NULL;
  conn->tx_count = 0;
  conn->tx_want  = 0;
}

static void cancel_dns(xClientConn *conn) {
  if (conn->dns) xDnsCancel(conn->dns);
  conn->dns = NULL;
}

#ifdef X_HAS_HTTP3
static void drop_quic(xQuicConn *candidate) {
  if (!*candidate) return;
  xQuicConnSetNotify(*candidate, NULL, NULL);
  xQuicConnClose(*candidate, 0, "");
  xQuicConnDestroy(*candidate);
  *candidate = NULL;
}

static void clear_addresses(xClientConn *conn) {
  stop_timer(&conn->address_timer);
  xDnsResultFree(conn->addresses);
  conn->addresses    = NULL;
  conn->next_address = NULL;
}

static void close_quic(xClientConn *conn) {
  stop_timer(&conn->fallback);
  clear_addresses(conn);
  drop_quic(&conn->quic[0]);
  drop_quic(&conn->quic[1]);
}

static void quic_failed(xClientConn *conn, xHttpClientError code, const char *reason) {
  close_quic(conn);
  conn->quic_failed = 1;
  if (code == xHttpClientError_Certificate || conn->tcp_failed ||
      !(conn->protocols & (X_CLIENT_H1 | X_CLIENT_H2))) {
    xClientConnectionFailed(conn, code, reason);
    return;
  }
  if (conn->slots > 1) xClientRelease(conn);
  if (!conn->tcp_started) start_tcp(conn);
}

static void quic_event(void *arg, unsigned events) {
  (void)events;
  xClientWake(arg);
}

static xQuicConn open_quic(xClientConn *conn, const char *ip, int ipv6) {
  xClient       *c     = conn->client;
  xClientRoute  *route = conn->route;
  xQuicEndpoint *ep    = &c->endpoints[ipv6];
  if (!*ep || xQuicEndpointPinPeer(*ep, ip, route->port) != xErrno_Ok) {
    const char *alpn[]           = {"h3", NULL};
    xTlsConf    tls              = c->tls;
    tls.alpn                     = alpn;
    xQuicOptions opts            = {0};
    opts.max_connections         = c->conf.max_connections;
    opts.max_pending_connections = opts.max_connections;
    opts.stream_receive_window   = X_HTTP_CLIENT_WINDOW + 1;
    opts.receive_window       = (c->conf.max_concurrent_streams + 8) * opts.stream_receive_window;
    opts.handshake_timeout_ms = (uint64_t)c->conf.connect_timeout_ms;
    opts.idle_timeout_ms      = (uint64_t)c->conf.idle_timeout_ms;
    xQuicEndpoint next;
    if (xQuicEndpointBind(ipv6 ? "::" : "0.0.0.0", 0, xQuicRole_Client, &tls, &opts, &next))
      return NULL;
    if (xQuicEndpointPinPeer(next, ip, route->port)) {
      xQuicEndpointDestroy(next);
      return NULL;
    }
    /* Keep one warm endpoint per family. A different peer gets its own
     * socket. Existing sessions keep the displaced endpoint alive. */
    xQuicEndpointDestroy(*ep);
    *ep = next;
  }
  xQuicConn candidate;
  if (xQuicEndpointConnect(*ep, ip, route->port, route->host, &candidate)) return NULL;
  xQuicConnSetNotify(candidate, quic_event, conn);
  conn->dirty = 1;
  return candidate;
}

static void address_expired(void *arg);

static xQuicConn next_quic(xClientConn *conn) {
  stop_timer(&conn->address_timer);
  xQuicConn candidate = NULL;
  while (!candidate && conn->next_address) {
    xDnsAddr *a        = conn->next_address;
    conn->next_address = a->next;
    char ip[INET6_ADDRSTRLEN];
    if (a->family != AF_INET && a->family != AF_INET6) continue;
    if (!getnameinfo((struct sockaddr *)&a->addr, a->addrlen, ip, sizeof(ip), NULL, 0,
                     NI_NUMERICHOST))
      candidate = open_quic(conn, ip, a->family == AF_INET6);
  }
  if (conn->next_address) {
    uint64_t now        = xMonoMs();
    uint64_t left       = conn->expires > now ? conn->expires - now : 0;
    uint64_t delay      = left < 600 ? left / 6 : 100;
    conn->address_timer = xTimerStart(address_expired, conn, NULL, delay, 0);
  } else {
    clear_addresses(conn);
  }
  return candidate;
}

/* At most two handshakes may compete, including the TCP fallback. No request
 * is attached until the winning connection has completed authentication. */
static void drive_quic_handshake(xClientConn *conn) {
  for (size_t i = 0; i < 2 && conn->quic[i];) {
    xQuicConn candidate = conn->quic[i];
    xErrno    status    = xQuicConnStatus(candidate);
    if (status == xErrno_Again) {
      ++i;
      continue;
    }
    const char *alpn = xQuicConnAlpn(candidate);
    if (status == xErrno_Ok && alpn && !strcmp(alpn, "h3")) {
      conn->codec = xClientH3Create(conn, candidate);
      if (!conn->codec) {
        quic_failed(conn, xHttpClientError_H3, "Cannot create HTTP/3 session");
        return;
      }
      conn->version = xHttpVersion_H3;
      stop_timer(&conn->timeout);
      stop_timer(&conn->fallback);
      clear_addresses(conn);
      drop_quic(&conn->quic[1 - i]);
      close_tcp(conn);
      if (conn->slots > 1) xClientRelease(conn);
      return;
    }
    if (xQuicConnError(candidate).kind == xQuicError_Tls) {
      quic_failed(conn, xHttpClientError_Certificate, "QUIC TLS verification failed");
      return;
    }
    drop_quic(&conn->quic[i]);
    if (conn->next_address) conn->quic[i] = next_quic(conn);
    if (conn->quic[i]) continue;
    if (i == 0 && !conn->quic[1]) {
      quic_failed(conn, xHttpClientError_Quic, "QUIC handshake failed");
      return;
    }
    if (i == 0) {
      conn->quic[0] = conn->quic[1];
      conn->quic[1] = NULL;
    }
    xClientRelease(conn);
  }
}

static void address_expired(void *arg) {
  xClientConn *conn   = arg;
  conn->address_timer = NULL;
  if (conn->dead || conn->codec) return;
  /* A handshake notification can be in the same batch as this timer. */
  drive_quic_handshake(conn);
  if (conn->next_address && !conn->address_timer) {
    int racing = conn->quic[1] != NULL;
    if (racing || (conn->tcp_started && !conn->tcp_failed) || !xClientAcquire(conn)) {
      drop_quic(&conn->quic[0]);
      conn->quic[0] = conn->quic[1];
      conn->quic[1] = NULL;
    }
    int slot         = conn->quic[0] != NULL;
    conn->quic[slot] = next_quic(conn);
    if (!conn->quic[slot]) {
      if (slot)
        xClientRelease(conn);
      else
        quic_failed(conn, xHttpClientError_Quic, "Cannot start QUIC handshake");
    }
  }
  xClientRun(conn->client);
}

static void fallback(void *arg) {
  xClientConn *conn = arg;
  conn->fallback    = NULL;
  if (conn->dead || conn->codec || conn->tcp_started) return;
  drive_quic_handshake(conn);
  if (!conn->dead && !conn->codec && !conn->tcp_started) {
    if (conn->quic[1]) {
      /* Give the older address's slot to TCP. */
      drop_quic(&conn->quic[0]);
      conn->quic[0] = conn->quic[1];
      conn->quic[1] = NULL;
    } else if (!xClientAcquire(conn)) {
      cancel_dns(conn);
      close_quic(conn);
      conn->quic_failed = 1;
    }
    start_tcp(conn);
  }
  xClientRun(conn->client);
}
#endif

void xClientDisconnect(xClientConn *conn) {
  stop_timer(&conn->timeout);
  cancel_dns(conn);
  if (conn->codec) conn->codec->ops->destroy(conn->codec);
  close_tcp(conn);
#ifdef X_HAS_HTTP3
  close_quic(conn);
#endif
}

static void tcp_failed(xClientConn *conn, xHttpClientError error, const char *reason) {
#ifdef X_HAS_HTTP3
  if ((conn->protocols & X_CLIENT_H3) && !conn->quic_failed && error != xHttpClientError_Tls &&
      error != xHttpClientError_Certificate) {
    conn->tcp_failed = 1;
    close_tcp(conn);
    if (conn->slots > 1) xClientRelease(conn);
    return;
  }
#endif
  xClientConnectionFailed(conn, error, reason);
}

static void tcp_event(xSocket socket, xEventMask events, void *arg) {
  (void)socket;
  xClientConn *conn = arg;
  conn->events |= events;
  conn->dirty = 1;
  xClientRun(conn->client);
}

static void tcp_ready(xTcpConn tcp, xErrno error, void *arg) {
  xClientConn *conn = arg;
  conn->connector   = NULL;
  if (error != xErrno_Ok) {
    switch (error) {
    case xErrno_DnsNotFound:
    case xErrno_DnsTempFail:
    case xErrno_DnsError:
      tcp_failed(conn, conn->route->proxy.host ? xHttpClientError_Proxy : xHttpClientError_Dns,
                 "Name resolution failed");
      break;
    case xErrno_Timeout:
      tcp_failed(conn, xHttpClientError_Timeout, "TCP connection timed out");
      break;
    default:
      tcp_failed(conn, xHttpClientError_Connect, "TCP connection failed");
      break;
    }
  } else {
    conn->tcp = tcp;
    xSocketSetCallback(xTcpConnSocket(tcp), tcp_event, conn);
    conn->dirty = 1;
  }
  xClientRun(conn->client);
}

static void tcp_cancelled(void *arg) {
  xClientConn *conn = arg;
  conn->connector   = NULL;
}

static void start_tcp(xClientConn *conn) {
  conn->tcp_started        = 1;
  xClientRoute      *route = conn->route;
  const xHttpProxy_ *proxy = &route->proxy;
  const char        *host  = proxy->host ? proxy->host : route->host;
  uint16_t           port  = proxy->host ? proxy->port : route->port;
  uint64_t           now   = xMonoMs();
  uint64_t           left  = now < conn->expires ? conn->expires - now : 1;
  xTcpConnectConf    conf  = {0};
  conf.nodelay             = 1;
  conf.timeout_ms          = left > INT_MAX ? INT_MAX : (int)left;
  if (xTcpConnectStart(host, port, &conf, tcp_ready, tcp_cancelled, conn, &conn->connector) !=
      xErrno_Ok)
    tcp_failed(conn, xHttpClientError_Connect, "Cannot start TCP connection");
}

static void start_tunnel(xClientConn *conn, const char *host) {
  conn->tunnel = xHttpTunnelCreate(&conn->route->proxy, host, conn->route->port);
  if (conn->tunnel)
    start_tcp(conn);
  else
    xClientConnectionFailed(conn, xHttpClientError_Proxy, "Cannot prepare proxy tunnel");
}

static void prefer_address(xDnsAddr **head, int family) {
  for (xDnsAddr **p = head; *p; p = &(*p)->next) {
    xDnsAddr *a = *p;
    if (a->family != family) continue;
    *p      = a->next;
    a->next = *head;
    *head   = a;
    return;
  }
}

static void resolved(xDnsResult *result, void *arg) {
  xClientConn *conn = arg;
  conn->dns         = NULL;
  if (result) prefer_address(&result->addrs, AF_INET);
  if (conn->route->proxy.local_dns) {
    char      ip[INET6_ADDRSTRLEN];
    xDnsAddr *a = result ? result->addrs : NULL;
    if (a && getnameinfo((struct sockaddr *)&a->addr, a->addrlen, ip, sizeof(ip), NULL, 0,
                         NI_NUMERICHOST) == 0)
      start_tunnel(conn, ip);
    else
      xClientConnectionFailed(conn, xHttpClientError_Dns, "SOCKS target lookup failed");
  }
#ifdef X_HAS_HTTP3
  else if (result && result->addrs) {
    /* Give the other address family an early turn even for a long DNS list. */
    if (result->addrs->family == AF_INET) prefer_address(&result->addrs->next, AF_INET6);
    conn->addresses    = result;
    conn->next_address = result->addrs;
    result             = NULL;
    conn->quic[0]      = next_quic(conn);
    if (!conn->quic[0]) quic_failed(conn, xHttpClientError_Quic, "Cannot start QUIC handshake");
  } else {
    quic_failed(conn, xHttpClientError_Dns, "QUIC target lookup failed");
  }
#endif
  xDnsResultFree(result);
  xClientRun(conn->client);
}

static void connect_expired(void *arg) {
  xClientConn *conn = arg;
  conn->timeout     = NULL;
  xClientConnectionFailed(conn, xHttpClientError_Timeout, "Connection timed out");
  xClientRun(conn->client);
}

void xClientConnect(xClientConn *conn, long timeout) {
  conn->expires = xMonoMs() + (uint64_t)timeout;
  conn->timeout = xTimerStart(connect_expired, conn, NULL, (uint64_t)timeout, 0);
  if (!conn->timeout) {
    xClientConnectionFailed(conn, xHttpClientError_NoMemory, "Cannot schedule connection timeout");
    return;
  }
  xClientRoute *route = conn->route;
  if (!(conn->protocols & X_CLIENT_H3) && !route->proxy.local_dns) {
    if (route->proxy.host && !route->proxy.forward)
      start_tunnel(conn, route->host);
    else
      start_tcp(conn);
    return;
  }
#ifdef X_HAS_HTTP3
  if ((conn->protocols & X_CLIENT_H3) && (conn->protocols & (X_CLIENT_H1 | X_CLIENT_H2))) {
    uint64_t delay = timeout < 600 ? (uint64_t)timeout / 3 : 200;
    conn->fallback = xTimerStart(fallback, conn, NULL, delay, 0);
    if (!conn->fallback) {
      quic_failed(conn, xHttpClientError_NoMemory, "Cannot schedule transport fallback");
      return;
    }
  }
#endif
  uint8_t bytes[16];
  int     ipv6 = inet_pton(AF_INET6, route->host, bytes) == 1;
  if (ipv6 || inet_pton(AF_INET, route->host, bytes) == 1) {
    if (route->proxy.local_dns) start_tunnel(conn, route->host);
#ifdef X_HAS_HTTP3
    else {
      conn->quic[0] = open_quic(conn, route->host, ipv6);
      if (!conn->quic[0]) quic_failed(conn, xHttpClientError_Quic, "Cannot start QUIC handshake");
    }
#endif
    return;
  }
  struct addrinfo hints = {0};
  hints.ai_socktype     = route->proxy.local_dns ? SOCK_STREAM : SOCK_DGRAM;
  conn->dns             = xDnsResolve(route->host, NULL, &hints, resolved, conn);
  if (!conn->dns) xClientConnectionFailed(conn, xHttpClientError_Dns, "Cannot start DNS lookup");
}

static int handshake_wait(xClientConn *conn, int result) {
  if (result == xTransportResult_Done) return 0;
  if (result == xTransportResult_WantWrite || result == xTransportResult_WantRead) {
    xEventMask mask = result == xTransportResult_WantRead ? xEvent_Read : xEvent_Write;
    if (xSocketSetMask(xTcpConnSocket(conn->tcp), mask) == xErrno_Ok) return 1;
  }
  if (conn->tunnel)
    tcp_failed(conn, xHttpClientError_Proxy, "Proxy negotiation failed");
  else
    tcp_failed(conn, xHttpClientError_Tls, "TLS handshake or certificate verification failed");
  return 1;
}

static xTlsCtx tls_context(xClientConn *conn) {
  unsigned mask  = conn->protocols & (X_CLIENT_H1 | X_CLIENT_H2);
  int      index = mask == X_CLIENT_H1 ? 0 : mask == X_CLIENT_H2 ? 1 : 2;
  xTlsCtx *slot  = &conn->client->contexts[index];
  if (!*slot) {
    const char *alpn[3] = {0};
    size_t      n       = 0;
    if (mask & X_CLIENT_H2) alpn[n++] = "h2";
    if (mask & X_CLIENT_H1) alpn[n] = "http/1.1";
    xTlsConf conf = conn->client->tls;
    conf.alpn     = alpn;
    *slot         = xTlsClientCtxCreate(&conf);
  }
  return *slot;
}

static void drive_tcp_handshake(xClientConn *conn) {
  if (conn->tunnel) {
    if (handshake_wait(conn, xHttpTunnelStep(conn->tunnel, conn->tcp))) return;
    xHttpTunnelDestroy(conn->tunnel);
    conn->tunnel = NULL;
  }
  int h2 = !(conn->protocols & X_CLIENT_H1);
  if (conn->route->secure) {
    if (!conn->tls_started) {
      xTlsCtx ctx = tls_context(conn);
      if (!ctx || xTcpConnStartTls(conn->tcp, ctx, conn->route->host) != xErrno_Ok) {
        tcp_failed(conn, xHttpClientError_Tls, "Cannot configure client TLS");
        return;
      }
      conn->tls_started = 1;
    }
    xTransport *t = xTcpConnTransport(conn->tcp);
    if (handshake_wait(conn, t->handshake(t->ctx))) return;
    const char *alpn = t->alpn(t->ctx);
    h2               = alpn && !strcmp(alpn, "h2");
    if (!(conn->protocols & (h2 ? X_CLIENT_H2 : X_CLIENT_H1)) ||
        (!h2 && alpn && *alpn && strcmp(alpn, "http/1.1"))) {
      tcp_failed(conn, xHttpClientError_Unsupported, "No compatible ALPN protocol");
      return;
    }
  }
  conn->rx = calloc(1, sizeof(*conn->rx));
  if (!conn->rx) {
    xClientConnectionFailed(conn, xHttpClientError_NoMemory, "Cannot allocate TCP buffers");
    return;
  }
  conn->codec = h2 ? xClientH2Create(conn) : xClientH1Create(conn);
  if (!conn->codec) {
    xClientConnectionFailed(conn, xHttpClientError_NoMemory, "Cannot allocate HTTP session");
    return;
  }
  conn->version = h2 ? xHttpVersion_H2 : xHttpVersion_H1;
  stop_timer(&conn->timeout);
#ifdef X_HAS_HTTP3
  cancel_dns(conn);
  close_quic(conn);
  if (conn->slots > 1) xClientRelease(conn);
#endif
}

static int would_block(xClientConn *conn, unsigned *direction, unsigned normal) {
  if (errno != EAGAIN && errno != EWOULDBLOCK) return 0;
  int want   = xTransportWant(xTcpConnTransport(conn->tcp));
  *direction = want == xTransportResult_WantWrite  ? xEvent_Write
               : want == xTransportResult_WantRead ? xEvent_Read
                                                   : normal;
  return 1;
}

static int suspended(xClientConn *conn) {
  if (conn->version != xHttpVersion_H1 || xListEmpty(&conn->streams)) return 0;
  xClientRequest *r = xContainerOf(conn->streams.next, xClientRequest, link);
  return r->stream.paused || r->stream.finished;
}

static void receive_tcp(xClientConn *conn, unsigned events) {
  xClientBuffer *buf   = conn->rx;
  xClientCodec  *codec = conn->codec;
  if (buf->want && !(events & buf->want)) return;
  buf->want = 0;
  for (unsigned i = 0; i < 16; i++) {
    if (suspended(conn) || conn->client->closing) return;
    if (buf->pos == buf->end) {
      ssize_t n = xTcpConnRecv(conn->tcp, buf->data, sizeof(buf->data));
      if (n < 0) {
        if (!would_block(conn, &buf->want, xEvent_Read))
          xClientConnectionFailed(conn, xHttpClientError_Receive, "Transport read failed");
        return;
      }
      if (n == 0) {
        codec->ops->input(codec, buf->data, 0);
        xClientConnectionFailed(conn, xHttpClientError_Empty, "Peer closed the connection");
        return;
      }
      buf->pos = 0;
      buf->end = (size_t)n;
    }
    size_t    left = buf->end - buf->pos;
    ptrdiff_t used = codec->ops->input(codec, buf->data + buf->pos, left);
    if (used < 0 || (size_t)used > left) {
      xClientConnectionFailed(conn, xHttpClientError_Protocol, "Invalid HTTP response");
      return;
    }
    if (!used) return;
    buf->pos += (size_t)used;
    if (codec->upgraded) {
      if (conn->tx_count || xListEmpty(&conn->streams)) {
        xClientConnectionFailed(conn, xHttpClientError_Protocol, "Premature HTTP/2 upgrade");
        return;
      }
      xClientRequest *r  = xContainerOf(conn->streams.next, xClientRequest, link);
      xClientCodec   *h2 = xClientH2Upgrade(conn, &r->stream);
      if (!h2) {
        xClientConnectionFailed(conn, xHttpClientError_H2, "Cannot initialize upgraded session");
        return;
      }
      codec->ops->destroy(codec);
      conn->codec = codec = h2;
      r->ctx.http_version = conn->version = xHttpVersion_H2;
      /* A single read can contain both the 101 and the peer's SETTINGS. */
    }
  }
  xClientWake(conn);
}

static void send_tcp(xClientConn *conn, unsigned events) {
  xClientCodec *codec = conn->codec;
  if (conn->version == xHttpVersion_H1 && !xListEmpty(&conn->streams)) {
    xClientRequest *r = xContainerOf(conn->streams.next, xClientRequest, link);
    if (r->stream.stopped || r->stream.finished) {
      /* An unsent prefix precludes reuse. Keep receiving the response. */
      if (conn->tx_count) xClientDrain(conn);
      conn->tx_count = 0;
      conn->tx_want  = 0;
      return;
    }
  }
  if (conn->tx_want && !(events & conn->tx_want)) return;
  conn->tx_want = 0;
  for (unsigned i = 0; i < 16 && !conn->client->closing; i++) {
    if (!conn->tx_count) {
      int count = codec->ops->output(codec, conn->tx);
      if (count < 0) {
        xClientConnectionFailed(conn, xHttpClientError_Send, "HTTP encoder failed");
        return;
      }
      if (!count || conn->client->closing) return;
      conn->tx_count = count;
    }
    ssize_t written = xTcpConnSendIov(conn->tcp, conn->tx, conn->tx_count);
    if (written <= 0) {
      if (!written || !would_block(conn, &conn->tx_want, xEvent_Write))
        xClientConnectionFailed(conn, xHttpClientError_Send, "Transport write failed");
      return;
    }
    /* A TLS retry must see the same address and length after WANT_READ/WRITE.
     * Advance only after a positive write, including across the header edge. */
    size_t  sent  = (size_t)written;
    xIovec *first = &conn->tx[0];
    while (sent >= first->iov_len) {
      sent -= first->iov_len;
      if (!--conn->tx_count) break;
      *first = conn->tx[1];
    }
    if (sent) {
      first->iov_base = (uint8_t *)first->iov_base + sent;
      first->iov_len -= sent;
    }
  }
  xClientWake(conn);
}

void xClientDrive(xClientConn *conn) {
#ifdef X_HAS_HTTP3
  if (!conn->codec && conn->quic[0]) drive_quic_handshake(conn);
#endif
  if (!conn->dead && !conn->codec && conn->tcp) drive_tcp_handshake(conn);
  if (!conn->codec || conn->dead) return;
  if (conn->codec->ops->pump) {
    if (conn->codec->ops->pump(conn->codec) < 0)
      xClientConnectionFailed(conn, xHttpClientError_H3, "HTTP/3 session failed");
    return;
  }
  unsigned events = conn->events;
  conn->events    = 0;
  receive_tcp(conn, events);
  if (!conn->dead) send_tcp(conn, events);
  if (conn->dead || conn->client->closing) return;
  xSocket  sock   = xTcpConnSocket(conn->tcp);
  unsigned mask   = conn->tx_want | conn->rx->want;
  int      update = mask != (unsigned)xSocketMask(sock);
#ifdef XHTTP_EMULATED_EDGES
  /* New bytes can arrive between EAGAIN and the backend's drain check.
   * Explicitly rearm a read that is still pending after its notification. */
  update = update || (events & mask & xEvent_Read);
#endif
  if (update && xSocketSetMask(sock, (xEventMask)mask) != xErrno_Ok)
    xClientConnectionFailed(conn, xHttpClientError_Receive, "Cannot update socket readiness");
}
