/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "quic_private.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum {
  READ_BUDGET       = 64,
  WRITE_BUDGET      = 64,
  CONNECTION_BUDGET = 8
};

static void on_timer(void *arg);
static void on_cancel(void *arg);
static void on_socket(xSocket socket, xEventMask mask, void *arg);

static uint64_t cid_hash(const void *key) {
  const ngtcp2_cid *cid  = key;
  uint64_t          hash = UINT64_C(14695981039346656037);
  for (size_t i = 0; i < cid->datalen; ++i)
    hash = (hash ^ cid->data[i]) * UINT64_C(1099511628211);
  return hash;
}

static bool same_cid(const void *a, const void *b) {
  return ngtcp2_cid_eq(a, b) != 0;
}

static socklen_t parse_address(struct sockaddr_storage *storage, const char *host, uint16_t port) {
  if (!host) return 0;
  memset(storage, 0, sizeof(*storage));
  struct sockaddr_in *v4 = (struct sockaddr_in *)storage;
  if (inet_pton(AF_INET, host, &v4->sin_addr) == 1) {
    v4->sin_family = AF_INET;
    v4->sin_port   = htons(port);
    return sizeof(*v4);
  }
  struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)storage;
  if (inet_pton(AF_INET6, host, &v6->sin6_addr) != 1) return 0;
  v6->sin6_family = AF_INET6;
  v6->sin6_port   = htons(port);
  return sizeof(*v6);
}

static xErrno configure(xQuicOptions *o, const xQuicOptions *options) {
  if (options) *o = *options;
  if (!o->max_connections) o->max_connections = 256;
  if (!o->max_pending_connections) o->max_pending_connections = 64;
  if (!o->max_streams_bidi) o->max_streams_bidi = 64;
  if (!o->max_streams_uni) o->max_streams_uni = 64;
  if (!o->stream_receive_window) o->stream_receive_window = 64 * 1024;
  if (!o->receive_window) o->receive_window = 1024 * 1024;
  if (!o->stream_send_buffer) o->stream_send_buffer = 64 * 1024;
  if (!o->send_buffer) o->send_buffer = 1024 * 1024;
  if (!o->handshake_timeout_ms) o->handshake_timeout_ms = 10000;
  if (!o->idle_timeout_ms) o->idle_timeout_ms = 30000;
  if (o->max_streams_bidi > (UINT64_C(1) << 60) || o->max_streams_uni > (UINT64_C(1) << 60) ||
      o->stream_receive_window > NGTCP2_MAX_VARINT || o->receive_window > NGTCP2_MAX_VARINT ||
      o->stream_send_buffer > NGTCP2_MAX_VARINT || o->send_buffer > NGTCP2_MAX_VARINT ||
      o->handshake_timeout_ms > NGTCP2_MAX_VARINT / NGTCP2_MILLISECONDS ||
      o->idle_timeout_ms > NGTCP2_MAX_VARINT / NGTCP2_MILLISECONDS)
    return xErrno_InvalidArg;
  return xErrno_Ok;
}

static xErrno bind_socket(xQuicEndpoint ep, const char *host, uint16_t port) {
  ep->local_len = parse_address(&ep->local, host, port);
  if (!ep->local_len) return xErrno_InvalidArg;
  /* A bounded receive batch needs a new wake if there are datagrams left. */
  ep->socket = xSocketCreate(ep->local.ss_family, SOCK_DGRAM, 0,
                             xEvent_Read | xEvent_LevelTriggered, on_socket, ep);
  if (!ep->socket) return xErrno_SysError;
  int              fd   = xSocketFd(ep->socket);
  struct sockaddr *addr = (struct sockaddr *)&ep->local;
  if (bind(fd, addr, ep->local_len) != 0 || getsockname(fd, addr, &ep->local_len) != 0)
    return xErrno_SysError;
  ep->port = addr->sa_family == AF_INET ? ntohs(((struct sockaddr_in *)addr)->sin_port)
                                        : ntohs(((struct sockaddr_in6 *)addr)->sin6_port);
  return xErrno_Ok;
}

static void stop_io(xQuicEndpoint ep) {
  if (ep->timer) {
    xTimerStop(ep->timer);
    ep->timer = NULL;
  }
  if (ep->socket) {
    xSocketDestroy(ep->socket);
    ep->socket = NULL;
  }
}

static void free_endpoint(xQuicEndpoint ep) {
  stop_io(ep);
  xMapDestroy(ep->routes);
  SSL_CTX_free(ep->tls);
  free(ep->alpn);
  free(ep);
}

/* The timer is also the loop-destruction registration when no sessions
 * are active. Install the new deadline before retiring the old one. */
static bool arm(xQuicEndpoint ep, uint64_t deadline) {
  if (ep->timer && ep->deadline == deadline) return true;
  uint64_t now   = xMonoNs();
  uint64_t delay = deadline > now ? deadline - now : 0;
  uint64_t ms    = delay / NGTCP2_MILLISECONDS + (delay % NGTCP2_MILLISECONDS != 0);
  xTimer   timer = xTimerStart(on_timer, ep, on_cancel, ms, 0);
  if (!timer) return false;
  if (ep->timer) xTimerStop(ep->timer);
  ep->timer    = timer;
  ep->deadline = deadline;
  return true;
}

xErrno xQuicEndpointBind(const char *host, uint16_t port, xQuicRole role, const xTlsConf *tls,
                         const xQuicOptions *options, xQuicEndpoint *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (role != xQuicRole_Client && role != xQuicRole_Server) return xErrno_InvalidArg;
  if (!xEventLoopGetScheduler(xEventLoopCurrent())) return xErrno_InvalidContext;
  xQuicEndpoint ep = calloc(1, sizeof(*ep));
  if (!ep) return xErrno_NoMemory;
  ep->loop   = xEventLoopCurrent();
  ep->owned  = true;
  ep->server = role == xQuicRole_Server;
  xListInit(&ep->connections);
  xListInit(&ep->incoming);
  xListInit(&ep->ready);
  ep->routes = xMapCreate(xMapType_Hash, 16, cid_hash, same_cid);
  xErrno err = ep->routes ? configure(&ep->options, options) : xErrno_NoMemory;
  if (!err) err = quic_tls_init(ep, tls);
  if (!err) err = bind_socket(ep, host, port);
  if (!err && !arm(ep, UINT64_MAX)) err = xErrno_NoMemory;
  if (err) {
    int saved = errno;
    free_endpoint(ep);
    errno = saved;
    return err;
  }
  *out = ep;
  return xErrno_Ok;
}

uint16_t xQuicEndpointPort(xQuicEndpoint ep) {
  return ep ? ep->port : 0;
}

xErrno quic_endpoint_status(xQuicEndpoint ep) {
  if (!ep) return xErrno_InvalidArg;
  if (ep->error) return ep->error;
  return ep->loop == xEventLoopCurrent() ? xErrno_Ok : xErrno_InvalidContext;
}

static bool same_peer(xQuicEndpoint ep, const struct sockaddr_storage *peer, socklen_t len) {
  return len == ep->peer_len && !memcmp(peer, &ep->peer, len);
}

xErrno xQuicEndpointPinPeer(xQuicEndpoint ep, const char *host, uint16_t port) {
  xErrno err = quic_endpoint_status(ep);
  if (err) return err;
  if (ep->server) return xErrno_InvalidState;
  struct sockaddr_storage peer;
  socklen_t               len = parse_address(&peer, host, port);
  if (!port || !len || peer.ss_family != ep->local.ss_family) return xErrno_InvalidArg;
  if (ep->peer_len) return same_peer(ep, &peer, len) ? xErrno_Ok : xErrno_Busy;
  if (ep->count) return xErrno_Busy;
  if (connect(xSocketFd(ep->socket), (struct sockaddr *)&peer, len)) return xErrno_SysError;
  ep->peer     = peer;
  ep->peer_len = len;
  return xErrno_Ok;
}

xErrno xQuicEndpointConnect(xQuicEndpoint ep, const char *host, uint16_t port,
                            const char *server_name, xQuicConn *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (!port || (server_name && !*server_name)) return xErrno_InvalidArg;
  xErrno err = quic_endpoint_status(ep);
  if (err) return err;
  if (ep->server) return xErrno_InvalidState;
  struct sockaddr_storage peer;
  socklen_t               len = parse_address(&peer, host, port);
  if (!len || peer.ss_family != ep->local.ss_family) return xErrno_InvalidArg;
  if (ep->peer_len && !same_peer(ep, &peer, len)) return xErrno_Busy;
  return quic_connect(ep, (struct sockaddr *)&peer, len, server_name ? server_name : host, NULL,
                      out);
}

xErrno xQuicEndpointAccept(xQuicEndpoint ep, xQuicConn *out) {
  if (!out) return xErrno_InvalidArg;
  *out       = NULL;
  xErrno err = quic_endpoint_status(ep);
  if (err) return err;
  if (!ep->server) return xErrno_InvalidState;
  if (xListEmpty(&ep->incoming)) return xErrno_Again;
  xQuicConn c = xContainerOf(ep->incoming.next, struct xQuicConn_, incoming);
  xListDel(&c->incoming);
  c->pending = false;
  --ep->pending;
  c->owned = true;
  *out     = c;
  return xErrno_Ok;
}

void quic_observe(QuicSignal *signal, xQuicNotifyFunc fn, void *arg) {
  if (signal->events) xListDel(&signal->link);
  signal->events = 0;
  signal->fn     = fn;
  signal->arg    = arg;
}

void xQuicEndpointSetNotify(xQuicEndpoint ep, xQuicNotifyFunc fn, void *arg) {
  if (ep) quic_observe(&ep->signal, fn, arg);
}

void quic_notify(xQuicEndpoint ep, QuicSignal *signal, unsigned events) {
  if (!signal->fn) return;
  if (!signal->events) xListAddTail(&ep->ready, &signal->link);
  signal->events |= events;
}

static void dispatch(xQuicEndpoint ep) {
  while (!xListEmpty(&ep->ready)) {
    QuicSignal *signal = xContainerOf(ep->ready.next, QuicSignal, link);
    xListDel(&signal->link);
    unsigned events = signal->events;
    signal->events  = 0;
    signal->fn(signal->arg, events);
  }
}

/* Retain at most one additional pool of closing routes. A rapid sequence
 * of short connections cannot crowd out new handshakes or grow the table
 * indefinitely. Snapshots held by the application no longer consume slots. */
static void retire_connections(xQuicEndpoint ep) {
  uint64_t now = xMonoNs();
  xList   *it, *next;
  xListForEachSafe(it, next, &ep->connections) {
    xQuicConn c = xContainerOf(it, struct xQuicConn_, link);
    if (!c->error.status) continue;
    /* Even the last handle can leave a CONNECTION_CLOSE queued on EAGAIN.
     * Keep its socket through the writable retry, bounded by the close timer. */
    if ((!ep->owned && !c->blocked) || c->retire_at <= now ||
        ep->count - ep->active > ep->options.max_connections)
      quic_retire(c);
  }
}

/* A user can release a stream, its parent and the endpoint from one
 * callback. Reap only after the outermost dispatch is done with the lists. */
void quic_collect(xQuicEndpoint ep) {
  if (ep->driving || !xListEmpty(&ep->ready)) return;
  retire_connections(ep);
  if (!ep->owned && !ep->count) free_endpoint(ep);
}

static void shutdown_endpoint(xQuicEndpoint ep, xErrno error) {
  if (ep->error) return;
  ep->error = error;
  stop_io(ep);
  xList *it;
  xListForEach(it, &ep->connections) {
    xQuicConn c = xContainerOf(it, struct xQuicConn_, link);
    quic_shutdown(c, error);
  }
  quic_notify(ep, &ep->signal, xQuicEvent_Closed);
  if (!ep->driving) {
    ep->driving = true;
    dispatch(ep);
    ep->driving = false;
    quic_collect(ep);
  }
}

void xQuicEndpointClose(xQuicEndpoint ep) {
  if (!ep) return;
  bool rebind = quic_enter(ep);
  shutdown_endpoint(ep, xErrno_InvalidState);
  if (rebind) xEventLoopLeave();
}

void xQuicEndpointDestroy(xQuicEndpoint ep) {
  if (!ep) return;
  bool rebind = quic_enter(ep);
  quic_observe(&ep->signal, NULL, NULL);
  ep->owned = false;
  xList *it;
  xListForEach(it, &ep->connections) {
    xQuicConn c = xContainerOf(it, struct xQuicConn_, link);
    if (c->pending) quic_shutdown(c, xErrno_InvalidState);
  }
  quic_collect(ep);
  if (rebind) xEventLoopLeave();
}

void quic_schedule(xQuicEndpoint ep) {
  if (ep->driving || ep->error || !xEventLoopGetScheduler(ep->loop)) return;
  /* If timer allocation fails, drive the next turn through the writable
   * socket. Never dispatch user callbacks inside a stream mutation. */
  if (!arm(ep, 0)) xSocketSetMask(ep->socket, xEvent_Read | xEvent_Write);
}

static void receive_batch(xQuicEndpoint ep) {
  uint8_t packet[65536];
  for (unsigned i = 0; i < READ_BUDGET; ++i) {
    struct sockaddr_storage peer;
    socklen_t               len = sizeof(peer);
    ssize_t n = xSocketRecvFrom(ep->socket, packet, sizeof(packet), (struct sockaddr *)&peer, &len);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n) quic_receive(ep, (struct sockaddr *)&peer, len, packet, (size_t)n);
  }
}

static void drive_connections(xQuicEndpoint ep, bool writable) {
  unsigned budget = WRITE_BUDGET;
  size_t   count  = ep->count;
  while (count-- && budget) {
    xQuicConn c = xContainerOf(ep->connections.next, struct xQuicConn_, link);
    xListDel(&c->link);
    xListAddTail(&ep->connections, &c->link);
    uint64_t now = xMonoNs();
    if (c->quic && ngtcp2_conn_get_expiry2(c->quic) <= now) {
      int rv = ngtcp2_conn_handle_expiry(c->quic, now);
      if (rv)
        quic_fail(c, rv);
      else
        c->needs_send = true;
    }
    if (c->blocked && !writable) continue;
    if (!c->blocked && !c->needs_send) continue;
    unsigned turn = budget < CONNECTION_BUDGET ? budget : CONNECTION_BUDGET;
    budget -= turn;
    quic_send(c, &turn);
    budget += turn;
  }
}

static void set_deadline(xQuicEndpoint ep) {
  uint64_t deadline = UINT64_MAX;
  bool     blocked  = false;
  xList   *it;
  xListForEach(it, &ep->connections) {
    xQuicConn c = xContainerOf(it, struct xQuicConn_, link);
    if (c->blocked) blocked = true;
    if (c->quic) {
      uint64_t expiry = ngtcp2_conn_get_expiry2(c->quic);
      if (c->needs_send && !c->blocked) expiry = 0;
      if (expiry < deadline) deadline = expiry;
    } else if (c->retire_at < deadline) {
      deadline = c->retire_at;
    }
  }
  xEventMask mask = xEvent_Read | (blocked ? xEvent_Write : 0);
  if ((xSocketMask(ep->socket) & (xEvent_Read | xEvent_Write)) != mask &&
      xSocketSetMask(ep->socket, mask) != xErrno_Ok) {
    shutdown_endpoint(ep, xErrno_SysError);
    return;
  }
  if (!arm(ep, deadline)) shutdown_endpoint(ep, xErrno_NoMemory);
}

static void drive(xQuicEndpoint ep, xEventMask mask) {
  if (ep->driving) return;
  ep->driving = true;
  if (mask & xEvent_Read) receive_batch(ep);
  drive_connections(ep, (mask & xEvent_Write) != 0);
  xList *it;
  xListForEach(it, &ep->connections) {
    quic_close_unused(xContainerOf(it, struct xQuicConn_, link));
  }
  dispatch(ep);
  retire_connections(ep);
  if (!ep->error) set_deadline(ep);
  if (ep->error) {
    /* Setting the deadline can shut down the socket after the first
     * retirement pass. No timer is left to collect those sessions. */
    dispatch(ep);
    retire_connections(ep);
  }
  ep->driving = false;
  if (!ep->owned && !ep->count) free_endpoint(ep);
}

static void on_socket(xSocket socket, xEventMask mask, void *arg) {
  (void)socket;
  drive(arg, mask);
}

static void on_timer(void *arg) {
  xQuicEndpoint ep = arg;
  ep->timer        = NULL;
  drive(ep, 0);
}

static void on_cancel(void *arg) {
  xQuicEndpoint ep = arg;
  ep->timer        = NULL;
  shutdown_endpoint(ep, xErrno_Cancelled);
}
