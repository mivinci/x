/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tcp_connect.c - Async TCP connector state machine
 *
 * Implements xTcpConnect(): DNS resolve → socket create →
 * non-blocking connect → [TLS handshake] → callback.
 */

#include "tcp_private.h"
#include "tls_private.h"
#include "transport_private.h"

#include <errno.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include <x/base/log.h>
#include <x/base/net_io.h>
#include <x/net/dns.h>

/* Default connect timeout: 10 seconds */
#define XTCP_DEFAULT_TIMEOUT_MS 10000

/* ═══════════════════════════════════════════════════════════════════
 *  Connection phases
 * ═══════════════════════════════════════════════════════════════════
 */

XDEF_ENUM(xTcpConnectPhase_){
  xTcpConnectPhase_Dns,
  xTcpConnectPhase_TcpConnect,
  xTcpConnectPhase_TlsHandshake,
};

/* ═══════════════════════════════════════════════════════════════════
 *  Connector state
 * ═══════════════════════════════════════════════════════════════════
 */

XDEF_STRUCT(xTcpConnector_) {
  xEventLoop            loop;
  xTcpConnectFunc       callback;
  xTcpConnectCancelFunc on_cancel;
  void                 *user_arg;

  /* Config */
  xTcpConnectConf conf;
  char           *host;

  /* DNS */
  xDnsQuery   dns_query;
  xDnsResult *dns_result;
  xDnsAddr   *next_addr;

  /* Socket */
  xSocket sock;
  int     fd;
  int     connect_error;

  /* Transport */
  xTransport transport;

  /* Timeout */
  xTimer timer;

  /* Current phase */
  xTcpConnectPhase_ phase;

#if X_TRACING
  xTcpTrace_ trace;
  int        connect_recorded;
#endif
};

/* ═══════════════════════════════════════════════════════════════════
 *  Forward declarations
 * ═══════════════════════════════════════════════════════════════════
 */

static void connector_destroy(xTcpConnector_ *c);
static void connector_fail(xTcpConnector_ *c, xErrno err);
static void connector_succeed(xTcpConnector_ *c);
static void connector_dns_cb(xDnsResult *result, void *arg);
static void connector_sock_cb(xSocket sock, xEventMask mask, void *arg);
static void connector_timeout_cb(void *arg);
static void connector_do_tcp_connect(xTcpConnector_ *c);

/* No-op callback to detach connector from socket before ownership transfer */
static void noop_sock_cb(xSocket sock, xEventMask mask, void *arg) {
  (void)sock;
  (void)mask;
  (void)arg;
}

/* ═══════════════════════════════════════════════════════════════════
 *  Cleanup
 * ═══════════════════════════════════════════════════════════════════
 */

static void connector_destroy(xTcpConnector_ *c) {
  if (!c) return;

  if (c->timer) {
    xTimerStop(c->timer);
    c->timer = NULL;
  }
  if (c->dns_query) {
    xDnsCancel(c->dns_query);
    c->dns_query = NULL;
  }
  if (c->dns_result) {
    xDnsResultFree(c->dns_result);
    c->dns_result = NULL;
  }
  if (c->transport.destroy) {
    c->transport.destroy(c->transport.ctx);
    memset(&c->transport, 0, sizeof(c->transport));
  }
  if (c->sock) {
    xSocketDestroy(c->sock);
    c->sock = NULL;
  }
  xTlsCtxDestroy(c->conf.tls_ctx);
  free(c->host);
#if X_TRACING
  xTcpTraceRelease_(&c->trace);
#endif
  free(c);
}

static void connector_fail(xTcpConnector_ *c, xErrno err) {
  xTcpConnectFunc cb    = c->callback;
  void           *arg   = c->user_arg;
  int             saved = c->connect_error;
#if X_TRACING
  xTcpTrace_ trace    = xTcpTraceTake_(&c->trace);
  int        recorded = c->connect_recorded;
  c->connect_recorded = 1;
#endif
  connector_destroy(c);
#if X_TRACING
  if (!recorded && trace.context.sink) {
    uint64_t value = (uint64_t)err;
    if (err == xErrno_SysError && saved != 0) value = (uint64_t)saved;
    xTcpTraceRecord_(&trace, xTraceKind_TcpConnect, value);
  }
  xTcpTraceRelease_(&trace);
#endif
  /* Socket teardown can change errno. Only a failed connect or SO_ERROR
   * query supplies a specific code to the completion callback. */
  if (err == xErrno_SysError) errno = saved;
  cb(NULL, err, arg);
}

static void connector_succeed(xTcpConnector_ *c) {
  /* Apply socket options */
  if (c->conf.nodelay) {
    int val = 1;
    xNetSetSockOpt(c->fd, IPPROTO_TCP, TCP_NODELAY, &val, sizeof(val));
  }
  if (c->conf.keepalive) {
    int val = 1;
    xNetSetSockOpt(c->fd, SOL_SOCKET, SO_KEEPALIVE, &val, sizeof(val));
  }

  /* Cancel timeout */
  if (c->timer) {
    xTimerStop(c->timer);
    c->timer = NULL;
  }

  /* Detach connector callback before transferring ownership.
   * The socket still references connector_sock_cb(arg=c), but c will
   * be freed below.  Replace with a no-op to prevent use-after-free
   * if the event loop dispatches a stale event in the same iteration. */
  xSocketSetCallback(c->sock, noop_sock_cb, NULL);
  xSocketSetMask(c->sock, 0);

  /* Transfer socket and transport to xTcpConn */
  xSocket    sock      = c->sock;
  xTransport transport = c->transport;
  c->sock              = NULL;
  memset(&c->transport, 0, sizeof(c->transport));

  xTcpConn conn = xTcpConnCreate_(sock, transport);
  if (!conn) {
    /* Restore and clean up */
    if (transport.destroy) transport.destroy(transport.ctx);
    xSocketDestroy(sock);
    xTcpConnectFunc cb  = c->callback;
    void           *arg = c->user_arg;
    connector_destroy(c);
    cb(NULL, xErrno_NoMemory, arg);
    return;
  }

#if X_TRACING
  xTcpConnAdoptTrace_(conn, &c->trace);
#endif
  xTcpConnectFunc cb  = c->callback;
  void           *arg = c->user_arg;
  connector_destroy(c);
  cb(conn, xErrno_Ok, arg);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Timeout
 * ═══════════════════════════════════════════════════════════════════
 */

static void connector_timeout_cb(void *arg) {
  xTcpConnector_ *c = (xTcpConnector_ *)arg;
  c->timer          = NULL;
  connector_fail(c, xErrno_Timeout);
}

/* An ordinary timer's cleanup only runs on loop destruction. Explicit
 * stop on a successful or failed connection leaves cleanup to that path. */
void xTcpConnectCancel(xTcpConnectOp op) {
  xTcpConnector_ *c = op;
  if (!c || c->loop != xEventLoopCurrent()) return;
  xTcpConnectCancelFunc cancel   = c->on_cancel;
  void                 *user_arg = c->user_arg;
#if X_TRACING
  xTcpTrace_ trace    = xTcpTraceTake_(&c->trace);
  int        recorded = c->connect_recorded;
  c->connect_recorded = 1;
#endif
  connector_destroy(c);
#if X_TRACING
  if (!recorded && trace.context.sink)
    xTcpTraceRecord_(&trace, xTraceKind_TcpConnect, (uint64_t)xErrno_Cancelled);
  xTcpTraceRelease_(&trace);
#endif
  if (cancel) cancel(user_arg);
}

static void connector_shutdown_cb(void *arg) {
  xTcpConnector_ *c = arg;
  c->timer          = NULL;
  /* The loop discards DNS completions and reclaims their work separately. */
  c->dns_query = NULL;
  xTcpConnectCancel(c);
}

/* ═══════════════════════════════════════════════════════════════════
 *  DNS callback
 * ═══════════════════════════════════════════════════════════════════
 */

static void connector_dns_cb(xDnsResult *result, void *arg) {
  xTcpConnector_ *c = (xTcpConnector_ *)arg;
  c->dns_query      = NULL;

  if (!result) {
    connector_fail(c, xErrno_NoMemory);
    return;
  }
  if (result->error != xErrno_Ok || !result->addrs) {
    xErrno err = result->error != xErrno_Ok ? result->error : xErrno_DnsError;
    xDnsResultFree(result);
    connector_fail(c, err);
    return;
  }

  c->dns_result = result;
  c->next_addr  = result->addrs;
  c->phase      = xTcpConnectPhase_TcpConnect;
  connector_do_tcp_connect(c);
}

/* ═══════════════════════════════════════════════════════════════════
 *  TCP connect
 * ═══════════════════════════════════════════════════════════════════
 */

static void connector_drive_handshake(xTcpConnector_ *c) {
  int        result = c->transport.handshake(c->transport.ctx);
  xEventMask mask;
  switch (result) {
  case xTransportResult_Done:
    connector_succeed(c);
    return;
  case xTransportResult_WantRead:
    mask = xEvent_Read;
    break;
  case xTransportResult_WantWrite:
    mask = xEvent_Write;
    break;
  default:
    connector_fail(c, xErrno_SysError);
    return;
  }
  if (xSocketSetMask(c->sock, mask) != xErrno_Ok) connector_fail(c, xErrno_SysError);
}

static void connector_connected(xTcpConnector_ *c) {
  c->connect_error = 0;
#if X_TRACING
  if (!c->connect_recorded && c->trace.context.sink) {
    c->connect_recorded = 1;
    xTcpTraceRecord_(&c->trace, xTraceKind_TcpConnect, 0);
  }
#endif
  if (c->conf.tls_ctx) {
    c->phase = xTcpConnectPhase_TlsHandshake;
    if (xTransportTlsClientInit(&c->transport, c->conf.tls_ctx, c->host, c->fd) < 0) {
      connector_fail(c, xErrno_SysError);
      return;
    }
#if X_TRACING && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
    xTransportTlsTraceAttach(&c->transport, c->trace.context, c->trace.subject);
#endif
    connector_drive_handshake(c);
    return;
  }

  xTransportPlainInit(&c->transport, c->fd);
  if (!c->transport.read) {
    connector_fail(c, xErrno_NoMemory);
    return;
  }
  connector_succeed(c);
}

static void connector_do_tcp_connect(xTcpConnector_ *c) {
  /* All candidates share the original host name and the single connect
   * deadline. Only TCP connection errors advance to the next address. */
  while (c->next_addr) {
    xDnsAddr *addr = c->next_addr;
    c->next_addr   = addr->next;
    c->sock = xSocketCreate(addr->family, SOCK_STREAM, 0, xEvent_Write, connector_sock_cb, c);
    if (!c->sock) continue;
    c->fd = xSocketFd(c->sock);
    if (xNetConnect(c->fd, (struct sockaddr *)&addr->addr, addr->addrlen) == 0) {
      connector_connected(c);
      return;
    }
    if (errno == EINPROGRESS) return;
    c->connect_error = errno;
    xSocketDestroy(c->sock);
    c->sock = NULL;
  }
  connector_fail(c, xErrno_SysError);
}

static void connector_sock_cb(xSocket sock, xEventMask mask, void *arg) {
  xTcpConnector_ *c = (xTcpConnector_ *)arg;
  if (c->phase == xTcpConnectPhase_TlsHandshake) {
    connector_drive_handshake(c);
    return;
  }
  if (!(mask & xEvent_Write)) return;

  int       err = 0;
  socklen_t len = sizeof(err);
  if (xNetGetSockOpt(c->fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0) err = errno;
  if (err != 0) {
    c->connect_error = err;
    xSocketDestroy(sock);
    c->sock = NULL;
    connector_do_tcp_connect(c);
    return;
  }
  connector_connected(c);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Public API: xTcpConnect
 * ═══════════════════════════════════════════════════════════════════
 */

xErrno xTcpConnect(const char *host, uint16_t port, const xTcpConnectConf *conf,
                   xTcpConnectFunc callback, void *arg) {
  return xTcpConnectManaged(host, port, conf, callback, NULL, arg);
}

xErrno xTcpConnectManaged(const char *host, uint16_t port, const xTcpConnectConf *conf,
                          xTcpConnectFunc callback, xTcpConnectCancelFunc on_cancel, void *arg) {
  return xTcpConnectStart(host, port, conf, callback, on_cancel, arg, NULL);
}

xErrno xTcpConnectStart(const char *host, uint16_t port, const xTcpConnectConf *conf,
                        xTcpConnectFunc callback, xTcpConnectCancelFunc on_cancel, void *arg,
                        xTcpConnectOp *out) {
  if (out) *out = NULL;
  xEventLoop loop = xEventLoopCurrent();
  if (!loop || !host || !callback) return xErrno_InvalidArg;
#if !defined(X_HAS_OPENSSL) && !defined(X_HAS_MBEDTLS)
  if (conf && (conf->tls_ctx || conf->tls)) return xErrno_NotSupported;
#elif X_SIMULATION
  /* Both TLS backends require a native descriptor. */
  if (conf && (conf->tls_ctx || conf->tls) && xSimCurrent()) return xErrno_NotSupported;
#endif

  xTcpConnector_ *c = (xTcpConnector_ *)calloc(1, sizeof(xTcpConnector_));
  if (!c) return xErrno_NoMemory;

  c->loop      = loop;
  c->callback  = callback;
  c->on_cancel = on_cancel;
  c->user_arg  = arg;
  c->phase     = xTcpConnectPhase_Dns;

  /* Copy host string */
  c->host = strdup(host);
  if (!c->host) {
    free(c);
    return xErrno_NoMemory;
  }

  /* The submitter can release both the configuration and its context
   * immediately. A successful transport takes its own reference. */
  if (conf) {
    c->conf     = *conf;
    c->conf.tls = NULL;
    if (conf->tls_ctx) {
      c->conf.tls_ctx = xTlsCtxRetain(conf->tls_ctx);
    } else if (conf->tls) {
      c->conf.tls_ctx = xTlsClientCtxCreate(conf->tls);
      if (!c->conf.tls_ctx) {
        connector_destroy(c);
        return xErrno_SysError;
      }
    }
  }

  /* Set timeout */
  int timeout_ms = c->conf.timeout_ms > 0 ? c->conf.timeout_ms : XTCP_DEFAULT_TIMEOUT_MS;
  c->timer = xTimerStart(connector_timeout_cb, c, connector_shutdown_cb, (uint64_t)timeout_ms, 0);
  if (!c->timer) {
    connector_destroy(c);
    return xErrno_NoMemory;
  }

  /* Start DNS resolution */
  char port_str[8];
  snprintf(port_str, sizeof(port_str), "%u", port);

  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family   = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  c->dns_query = xDnsResolve(host, port_str, &hints, connector_dns_cb, c);
  if (!c->dns_query) {
    connector_destroy(c);
    return xErrno_SysError;
  }

#if X_TRACING
  xTcpTraceInitCurrent_(&c->trace);
#endif
  if (out) *out = c;
  return xErrno_Ok;
}
