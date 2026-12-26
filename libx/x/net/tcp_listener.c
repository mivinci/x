/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tcp_listener.c - Async TCP listener with optional TLS
 *
 * Handles fd delivery or xTcpConn creation with optional TLS handshake.
 */

#include "tcp_private.h"
#include "tls_private.h"
#include "transport_private.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <x/base/list.h>
#include <x/base/log.h>

/* Default listen backlog */
#define XTCP_DEFAULT_BACKLOG 128

/* ═══════════════════════════════════════════════════════════════════
 *  Listener state
 * ═══════════════════════════════════════════════════════════════════
 */

XDEF_STRUCT(xTcpListener_) {
  unsigned           refs; /**< Owner plus any active accept loops on this thread. */
  xList              pending;
  xEventLoop         loop;
  xSocket            listen_sock;
  int                listen_fd;
  xTlsCtx            tls_ctx; /**< NULL for plain TCP */
  xTcpListenerFunc   callback;
  xTcpListenerFdFunc fd_callback;
  void              *user_arg;
#if X_TRACING
  xTraceContext trace;
#endif
};

/* ═══════════════════════════════════════════════════════════════════
 *  TLS handshake state (per pending connection)
 * ═══════════════════════════════════════════════════════════════════
 */

XDEF_STRUCT(xTcpPendingConn_) {
  xTcpListener_          *listener;
  xSocket                 sock;
  xList                   link;
  xTransport              transport;
  struct sockaddr_storage addr;
  socklen_t               addrlen;
#if X_TRACING
  xTcpTrace_ trace;
#endif
};

/* ═══════════════════════════════════════════════════════════════════
 *  Forward declarations
 * ═══════════════════════════════════════════════════════════════════
 */

static void listener_on_event(xSocket sock, xEventMask mask, void *arg);
static void pending_conn_on_event(xSocket sock, xEventMask mask, void *arg);
static void pending_conn_destroy(xTcpPendingConn_ *pc);
static void noop_sock_cb(xSocket sock, xEventMask mask, void *arg);

/* ═══════════════════════════════════════════════════════════════════
 *  Pending TLS connection cleanup
 * ═══════════════════════════════════════════════════════════════════
 */

static void noop_sock_cb(xSocket sock, xEventMask mask, void *arg) {
  (void)sock;
  (void)mask;
  (void)arg;
}

static void pending_conn_destroy(xTcpPendingConn_ *pc) {
  xListDel(&pc->link);
  if (pc->transport.destroy) pc->transport.destroy(pc->transport.ctx);
  xSocketDestroy(pc->sock);
#if X_TRACING
  xTcpTraceRelease_(&pc->trace);
#endif
  free(pc);
}

static void listener_release(xTcpListener_ *l) {
  if (--l->refs == 0) {
#if X_TRACING
    xTcpTraceReleaseContext_(&l->trace);
#endif
    free(l);
  }
}

/* ═══════════════════════════════════════════════════════════════════
 *  TLS handshake event handler (per pending connection)
 * ═══════════════════════════════════════════════════════════════════
 */

static void pending_conn_handshake(xTcpPendingConn_ *pc) {
  int result = pc->transport.handshake(pc->transport.ctx);
  switch (result) {
  case xTransportResult_Done: {
    xTcpListener_ *listener = pc->listener;
    xSocketSetCallback(pc->sock, noop_sock_cb, NULL);
    if (xSocketSetMask(pc->sock, 0) != xErrno_Ok) {
      pending_conn_destroy(pc);
      return;
    }
    xTcpConn conn = xTcpConnCreate_(pc->sock, pc->transport);
    if (!conn) {
      pending_conn_destroy(pc);
      return;
    }

#if X_TRACING
    xTcpConnAdoptTrace_(conn, &pc->trace);
#endif
    /* The callback owns conn and may destroy the listener and all other
     * pending handshakes. Only pc's address storage is still needed here. */
    xListDel(&pc->link);
    listener->callback((xTcpListener)listener, conn, (struct sockaddr *)&pc->addr, pc->addrlen,
                       listener->user_arg);
    free(pc);
    break;
  }
  case xTransportResult_WantRead:
    if (xSocketSetMask(pc->sock, xEvent_Read) != xErrno_Ok) pending_conn_destroy(pc);
    break;
  case xTransportResult_WantWrite:
    if (xSocketSetMask(pc->sock, xEvent_Write) != xErrno_Ok) pending_conn_destroy(pc);
    break;
  default:
    xLog(false, "xnet: TLS handshake failed for accepted connection");
    pending_conn_destroy(pc);
    break;
  }
}

static void pending_conn_on_event(xSocket sock, xEventMask mask, void *arg) {
  (void)sock;
  if (mask & (xEvent_Read | xEvent_Write)) pending_conn_handshake((xTcpPendingConn_ *)arg);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Accept loop
 * ═══════════════════════════════════════════════════════════════════
 */

static void listener_on_event(xSocket sock, xEventMask mask, void *arg) {
  (void)sock;
  xTcpListener_ *l = (xTcpListener_ *)arg;

  if (!(mask & xEvent_Read)) return;

  /* A callback can destroy the listener, including from a nested loop.
   * Keep the state alive until every dispatch has seen the closed socket. */
  ++l->refs;
  while (l->listen_sock && (l->callback || l->fd_callback)) {
    struct sockaddr_storage client_addr;
    socklen_t               addr_len = sizeof(client_addr);
    int client_fd = accept(l->listen_fd, (struct sockaddr *)&client_addr, &addr_len);
    if (client_fd < 0) {
      if (errno == EINTR || errno == ECONNABORTED) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      if (errno == EMFILE || errno == ENFILE) {
        xLog(false, "xnet: accept() failed: %s (fd exhaustion)", strerror(errno));
        break;
      }
      break;
    }
#if X_TRACING && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
    /* Trace snapshots retain the listener's context. Install that context
     * while an fd callback runs so direct transport owners (such as xHttpServer)
     * capture the connection's exact context and subject without a global
     * secondary slot. */
    xTcpTrace_    accepted_trace   = {0};
    xTraceContext previous_context = xTraceCurrent();
    xTraceContext parent           = l->trace.sink ? l->trace : previous_context;
    xTcpTraceInitFromContext_(&accepted_trace, parent);
    xTcpTraceRecord_(&accepted_trace, xTraceKind_TcpAccept, 0);
#elif X_TRACING
    xTcpTrace_    accepted_trace = {0};
    xTraceContext parent         = l->trace.sink ? l->trace : xTraceCurrent();
    xTcpTraceInitFromContext_(&accepted_trace, parent);
    xTcpTraceRecord_(&accepted_trace, xTraceKind_TcpAccept, 0);
#endif

    if (l->fd_callback) {
      /* The destination loop sets O_NONBLOCK when it adopts the fd. */
      int flags = fcntl(client_fd, F_GETFD, 0);
      if (flags < 0 || fcntl(client_fd, F_SETFD, flags | FD_CLOEXEC) < 0) {
        close(client_fd);
#if X_TRACING
        xTcpTraceRelease_(&accepted_trace);
#endif
        continue;
      }
#if X_TRACING && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
      xTraceSwap(parent);
#endif
      l->fd_callback((xTcpListener)l, client_fd, (struct sockaddr *)&client_addr, addr_len,
                     l->user_arg);
#if X_TRACING && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
      xTraceSwap(previous_context);
#endif
#if X_TRACING
      xTcpTraceRelease_(&accepted_trace);
#endif
      continue;
    }

    if (l->tls_ctx) {
      /* TLS mode: create pending connection for async handshake */
      xTcpPendingConn_ *pc = (xTcpPendingConn_ *)calloc(1, sizeof(xTcpPendingConn_));
      if (!pc) {
        close(client_fd);
#if X_TRACING
        xTcpTraceRelease_(&accepted_trace);
#endif
        continue;
      }

      pc->listener = l;
      pc->addr     = client_addr;
      pc->addrlen  = addr_len;

      /* Initialize TLS server transport */
      xTransportTlsServerInit(&pc->transport, l->tls_ctx, client_fd);
      if (!pc->transport.read) {
        /* Init failed */
        close(client_fd);
#if X_TRACING
        xTcpTraceRelease_(&accepted_trace);
#endif
        free(pc);
        continue;
      }
#if X_TRACING && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
      xTransportTlsTraceAttach(&pc->transport, accepted_trace.context, accepted_trace.subject);
      xTcpTraceAdopt_(&pc->trace, &accepted_trace);
#elif X_TRACING
      xTcpTraceAdopt_(&pc->trace, &accepted_trace);
#endif

      /* Create xSocket for the accepted fd */
      pc->sock =
        xSocketCreateFromFd(client_fd, xEvent_Read | xEvent_Write, pending_conn_on_event, pc);
      if (!pc->sock) {
        if (pc->transport.destroy) pc->transport.destroy(pc->transport.ctx);
        close(client_fd);
#if X_TRACING
        xTcpTraceRelease_(&accepted_trace);
        xTcpTraceRelease_(&pc->trace);
#endif
        free(pc);
        continue;
      }

      xListAdd(&l->pending, &pc->link);
      pending_conn_handshake(pc);
    } else {
      /* Plain TCP mode: create xTcpConn immediately.
       * Level-triggered: xTcpConn is driven by user callbacks that read
       * partial chunks per event (streaming); edge-triggered (EV_CLEAR)
       * would only fire once per readability transition and stall after a
       * partial read. The listener's own accept source stays edge-triggered
       * (accept loop drains via EAGAIN). */
      xTransport transport;
      memset(&transport, 0, sizeof(transport));
      xTransportPlainInit(&transport, client_fd);
      if (!transport.read) {
        close(client_fd);
#if X_TRACING
        xTcpTraceRelease_(&accepted_trace);
#endif
        continue;
      }

      xSocket client_sock =
        xSocketCreateFromFd(client_fd, xEvent_Read | xEvent_LevelTriggered, noop_sock_cb, NULL);
      if (!client_sock) {
        if (transport.destroy) transport.destroy(transport.ctx);
        close(client_fd);
#if X_TRACING
        xTcpTraceRelease_(&accepted_trace);
#endif
        continue;
      }

      xTcpConn conn = xTcpConnCreate_(client_sock, transport);
      if (!conn) {
        if (transport.destroy) transport.destroy(transport.ctx);
        xSocketDestroy(client_sock);
#if X_TRACING
        xTcpTraceRelease_(&accepted_trace);
#endif
        continue;
      }

#if X_TRACING
      xTcpConnAdoptTrace_(conn, &accepted_trace);
#endif
      l->callback((xTcpListener)l, conn, (struct sockaddr *)&client_addr, addr_len, l->user_arg);
#if X_TRACING
      xTcpTraceRelease_(&accepted_trace);
#endif
    }
  }
  listener_release(l);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Listener creation and callback selection
 * ═══════════════════════════════════════════════════════════════════
 */

static xTcpListener listener_create(const char *host, uint16_t port, const xTcpListenerConf *conf,
                                    xTcpListenerFunc callback, xTcpListenerFdFunc fd_callback,
                                    void *arg) {
  xEventLoop loop = xEventLoopCurrent();
  if (!loop || (!callback && !fd_callback) || (fd_callback && conf && conf->tls_ctx)) {
    errno = EINVAL;
    return NULL;
  }

  /* Ignore SIGPIPE */
  signal(SIGPIPE, SIG_IGN);

  /* Create listening socket */
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    int saved = errno;
    xLog(false, "xnet: socket() failed: %s", strerror(saved));
    errno = saved;
    return NULL;
  }

  /* SO_REUSEADDR */
  int optval = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval));

  /* SO_REUSEPORT (optional) */
  if (conf && conf->reuseport) {
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &optval, sizeof(optval));
#endif
  }

  /* Bind */
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port   = htons(port);

  if (host) {
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
      xLog(false, "xnet: invalid bind address: %s", host);
      close(fd);
      errno = EINVAL;
      return NULL;
    }
  } else {
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
  }

  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    int saved = errno;
    xLog(false, "xnet: bind() failed: %s", strerror(saved));
    close(fd);
    errno = saved;
    return NULL;
  }

  int backlog = (conf && conf->backlog > 0) ? conf->backlog : XTCP_DEFAULT_BACKLOG;
  if (listen(fd, backlog) < 0) {
    int saved = errno;
    xLog(false, "xnet: listen() failed: %s", strerror(saved));
    close(fd);
    errno = saved;
    return NULL;
  }

  /* Allocate listener */
  xTcpListener_ *l = (xTcpListener_ *)calloc(1, sizeof(xTcpListener_));
  if (!l) {
    close(fd);
    errno = ENOMEM;
    return NULL;
  }

  xListInit(&l->pending);
  l->refs        = 1;
  l->loop        = loop;
  l->listen_fd   = fd;
  l->callback    = callback;
  l->fd_callback = fd_callback;
  l->user_arg    = arg;

  /* Register with event loop */
  errno          = 0;
  l->listen_sock = xSocketCreateFromFd(fd, xEvent_Read, listener_on_event, l);
  if (!l->listen_sock) {
    int saved = errno;
    close(fd);
    free(l);
    errno = saved;
    return NULL;
  }

  if (conf) l->tls_ctx = xTlsCtxRetain(conf->tls_ctx);
#if X_TRACING
  xTcpTraceInitContext_(&l->trace);
#endif
  return (xTcpListener)l;
}

static xErrno listener_set_callback(xTcpListener listener, xTcpListenerFunc callback,
                                    xTcpListenerFdFunc fd_callback, void *arg) {
  xTcpListener_ *l = (xTcpListener_ *)listener;
  if (!l || (!callback && l->tls_ctx)) return xErrno_InvalidArg;
  if (l->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  if (!l->listen_sock) return xErrno_InvalidState;
  bool accepting = callback || fd_callback;
  if ((l->callback || l->fd_callback) != accepting) {
    xErrno rc = xSocketSetMask(l->listen_sock, accepting ? xEvent_Read : 0);
    if (rc != xErrno_Ok) return rc;
  }
  l->callback    = callback;
  l->fd_callback = fd_callback;
  l->user_arg    = arg;
  return xErrno_Ok;
}

xTcpListener xTcpListenerCreate(const char *host, uint16_t port, const xTcpListenerConf *conf,
                                xTcpListenerFunc callback, void *arg) {
  return listener_create(host, port, conf, callback, NULL, arg);
}

xTcpListener xTcpListenerCreateFd(const char *host, uint16_t port, const xTcpListenerConf *conf,
                                  xTcpListenerFdFunc callback, void *arg) {
  return listener_create(host, port, conf, NULL, callback, arg);
}

xErrno xTcpListenerSetCallback(xTcpListener listener, xTcpListenerFunc callback, void *arg) {
  return listener_set_callback(listener, callback, NULL, arg);
}

xErrno xTcpListenerSetFdCallback(xTcpListener listener, xTcpListenerFdFunc callback, void *arg) {
  return listener_set_callback(listener, NULL, callback, arg);
}

xSocket xTcpListenerSocket(xTcpListener listener) {
  if (!listener) return NULL;
  return ((xTcpListener_ *)listener)->listen_sock;
}

void xTcpListenerDestroy(xTcpListener listener) {
  if (!listener) return;
  xTcpListener_ *l = (xTcpListener_ *)listener;

  xSocketDestroy(l->listen_sock);
  l->listen_sock = NULL;
  while (!xListEmpty(&l->pending)) {
    pending_conn_destroy(xContainerOf(l->pending.next, xTcpPendingConn_, link));
  }
  xTlsCtxDestroy(l->tls_ctx);
  listener_release(l);
}
