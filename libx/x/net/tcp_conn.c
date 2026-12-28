/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tcp_conn.c - xTcpConn connection resource management
 */

#include "tcp_private.h"
#include "tls_private.h"
#include "transport_private.h"

#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>

#if X_SIMULATION
#include <x/sim/socket.h>
#endif

/* ───────────────────── Internal constructor ───────────────────── */

xTcpConn xTcpConnCreate_(xSocket sock, xTransport transport) {
  xTcpConn_ *c = (xTcpConn_ *)calloc(1, sizeof(xTcpConn_));
  if (!c) return NULL;
  c->sock      = sock;
  c->transport = transport;
  return (xTcpConn)c;
}

/* ───────────────────── Public API ───────────────────── */

xTransport *xTcpConnTransport(xTcpConn conn) {
  if (!conn) return NULL;
  xTcpConn_ *c = (xTcpConn_ *)conn;
  return &c->transport;
}

xErrno xTcpConnStartTls(xTcpConn conn, xTlsCtx ctx, const char *hostname) {
  xTcpConn_ *c = conn;
  if (!c || !ctx || !hostname || !*hostname || xTlsCtxIsServer(ctx)) return xErrno_InvalidArg;
  if (!c->sock || !c->transport.read || c->transport.handshake) return xErrno_InvalidState;
#if X_SIMULATION
  if (xSimIsFd(xSocketFd(c->sock))) return xErrno_NotSupported;
#endif
  xTransport tls = {0};
  if (xTransportTlsClientInit(&tls, ctx, hostname, xSocketFd(c->sock)) < 0) return xErrno_SysError;
#if X_TRACING && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
  xTransportTlsTraceAttach(&tls, c->trace.context, c->trace.subject);
#endif
  if (c->transport.destroy) c->transport.destroy(c->transport.ctx);
  c->transport = tls;
  return xErrno_Ok;
}

xSocket xTcpConnSocket(xTcpConn conn) {
  if (!conn) return NULL;
  xTcpConn_ *c = (xTcpConn_ *)conn;
  return c->sock;
}

ssize_t xTcpConnRecv(xTcpConn conn, void *buf, size_t len) {
  if (!conn) return -1;
  xTcpConn_ *c = (xTcpConn_ *)conn;
  if (!c->transport.read) return -1;
  ssize_t n = c->transport.read(c->transport.ctx, buf, len);
#if X_TRACING
  if (n > 0) xTcpTraceRecord_(&c->trace, xTraceKind_TcpRead, (uint64_t)n);
#endif
  return n;
}

ssize_t xTcpConnSend(xTcpConn conn, const char *buf, size_t len) {
  if (!conn) return -1;
  xTcpConn_ *c = (xTcpConn_ *)conn;
  if (!c->transport.writev) return -1;
  struct iovec iov = {.iov_base = (void *)buf, .iov_len = len};
  ssize_t      n   = c->transport.writev(c->transport.ctx, &iov, 1);
#if X_TRACING
  if (n > 0) xTcpTraceRecord_(&c->trace, xTraceKind_TcpWrite, (uint64_t)n);
#endif
  return n;
}

ssize_t xTcpConnSendIov(xTcpConn conn, const struct iovec *iov, int iovcnt) {
  if (!conn) return -1;
  xTcpConn_ *c = (xTcpConn_ *)conn;
  if (!c->transport.writev) return -1;
  ssize_t n = c->transport.writev(c->transport.ctx, iov, iovcnt);
#if X_TRACING
  if (n > 0) xTcpTraceRecord_(&c->trace, xTraceKind_TcpWrite, (uint64_t)n);
#endif
  return n;
}

void xTcpConnClose(xTcpConn conn) {
  if (!conn) return;
  xTcpConn_ *c = (xTcpConn_ *)conn;
#if X_TRACING
  int owned = (c->transport.destroy || c->transport.read) || c->sock;
#endif
  /* 1. Destroy transport (e.g. SSL object) */
  if (c->transport.destroy) {
    c->transport.destroy(c->transport.ctx);
    memset(&c->transport, 0, sizeof(c->transport));
  }

  /* 2. Destroy socket (closes fd) */
  if (c->sock) {
    xSocketDestroy(c->sock);
    c->sock = NULL;
  }

#if X_TRACING
  if (owned) xTcpTraceRecord_(&c->trace, xTraceKind_TcpClose, 0);
  xTcpTraceRelease_(&c->trace);
#endif

  /* 3. Free the conn shell */
  free(c);
}

xSocket xTcpConnTakeSocket(xTcpConn conn) {
  if (!conn) return NULL;
  xTcpConn_ *c    = (xTcpConn_ *)conn;
  xSocket    sock = c->sock;
  c->sock         = NULL;
  return sock;
}

xTransport xTcpConnTakeTransport(xTcpConn conn) {
  xTransport zero;
  memset(&zero, 0, sizeof(zero));
  if (!conn) return zero;
  xTcpConn_ *c = (xTcpConn_ *)conn;
  xTransport t = c->transport;
  memset(&c->transport, 0, sizeof(c->transport));
  return t;
}

/* ───────────────────── I/O adapters ───────────────────── */

#if X_TRACING
static ssize_t tcp_conn_adapter_read(void *ctx, void *buf, size_t len) {
  return xTcpConnRecv((xTcpConn)ctx, buf, len);
}

static ssize_t tcp_conn_adapter_writev(void *ctx, const struct iovec *iov, int iovcnt) {
  return xTcpConnSendIov((xTcpConn)ctx, iov, iovcnt);
}
#endif

xReader xTcpConnReader(xTcpConn conn) {
  xReader r = {NULL, NULL};
  if (!conn) return r;
  xTcpConn_ *c = (xTcpConn_ *)conn;
#if X_TRACING
  if (!c->transport.read) return r;
  r.read = tcp_conn_adapter_read;
  r.ctx  = conn;
#else
  r.read = c->transport.read;
  r.ctx  = c->transport.ctx;
#endif
  return r;
}

xWriter xTcpConnWriter(xTcpConn conn) {
  xWriter w = {NULL, NULL};
  if (!conn) return w;
  xTcpConn_ *c = (xTcpConn_ *)conn;
#if X_TRACING
  if (!c->transport.writev) return w;
  w.writev = tcp_conn_adapter_writev;
  w.ctx    = conn;
#else
  w.writev = c->transport.writev;
  w.ctx    = c->transport.ctx;
#endif
  return w;
}
