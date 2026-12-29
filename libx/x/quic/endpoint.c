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

#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

enum {
  CONNECTION_BUDGET = 8
};

static void on_timer(void *arg);
static void on_cancel(void *arg);
static void on_socket(xSocket socket, xEventMask mask, void *arg);

static int compare_expiry(const void *a, const void *b) {
  const struct xQuicConn_ *left = a, *right = b;
  return (left->expiry > right->expiry) - (left->expiry < right->expiry);
}

static void set_heap_index(void *item, size_t index) {
  xQuicConn c   = item;
  c->heap_index = index;
}

static void set_expiry(xQuicConn c, uint64_t expiry) {
  if (c->expiry == expiry) return;
  c->expiry = expiry;
  xHeapUpdate(c->ep->deadlines, c->heap_index);
}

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

xMap quic_routes_create(void) {
  return xMapCreate(xMapType_Hash, 16, cid_hash, same_cid);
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
      o->datagram_queue > (SIZE_MAX - sizeof(QuicDatagramQueue)) / sizeof(QuicDatagramFrame) ||
      o->handshake_timeout_ms > NGTCP2_MAX_VARINT / NGTCP2_MILLISECONDS ||
      o->idle_timeout_ms > NGTCP2_MAX_VARINT / NGTCP2_MILLISECONDS)
    return xErrno_InvalidArg;
  return xErrno_Ok;
}

xErrno quic_bind_socket(const char *host, uint16_t port, xEventMask mask, xSocketFunc fn, void *arg,
                        xSocket *socket, struct sockaddr_storage *local, socklen_t *len,
                        uint16_t *bound) {
  *len = parse_address(local, host, port);
  if (!*len) return xErrno_InvalidArg;
#if X_SIMULATION
  if (xSimCurrent()) return xErrno_NotSupported;
#endif
  /* A bounded receive batch needs a new wake if there are datagrams left. */
  *socket = xSocketCreate(local->ss_family, SOCK_DGRAM, 0, mask | xEvent_LevelTriggered, fn, arg);
  if (!*socket) return xErrno_SysError;
  int              fd   = xSocketFd(*socket);
  struct sockaddr *addr = (struct sockaddr *)local;
  if (bind(fd, addr, *len) != 0 || getsockname(fd, addr, len) != 0) return xErrno_SysError;
  *bound = addr->sa_family == AF_INET ? ntohs(((struct sockaddr_in *)addr)->sin_port)
                                      : ntohs(((struct sockaddr_in6 *)addr)->sin6_port);
  return xErrno_Ok;
}

static void disarm(xQuicEndpoint ep) {
  /* A managed stop calls on_cancel synchronously. Only loop teardown
   * should observe a live registration there. */
  xTimer timer = ep->timer;
  ep->timer    = NULL;
  if (timer) xTimerStop(timer);
}

static void stop_io(xQuicEndpoint ep) {
  disarm(ep);
  if (ep->worker) quic_dispatch_stop(ep, true);
  if (ep->socket) {
    xSocketDestroy(ep->socket);
    ep->socket = NULL;
  }
}

static void free_endpoint(xQuicEndpoint ep) {
  stop_io(ep);
  if (ep->worker) quic_dispatch_release(ep->worker);
  xHeapDestroy(ep->deadlines);
  xMapDestroy(ep->routes);
  SSL_CTX_free(ep->tls);
  free(ep->alpn);
  free(ep);
}

/* The timer is also the loop-destruction registration when no sessions
 * are active. Install the new deadline before retiring the old one. */
static bool arm(xQuicEndpoint ep, uint64_t deadline) {
  if (ep->timer && ep->deadline == deadline) return true;
  xTimer timer = xTimerStartManagedAt(on_timer, ep, on_cancel, deadline ? deadline : quic_now(ep));
  if (!timer) return false;
  disarm(ep);
  ep->timer    = timer;
  ep->deadline = deadline;
  return true;
}

static xErrno create_endpoint(const char *host, uint16_t port, xQuicRole role, const xTlsConf *tls,
                              const xQuicOptions *options, xQuicDispatcher dispatcher, size_t index,
                              xQuicEndpoint *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (role != xQuicRole_Client && role != xQuicRole_Server) return xErrno_InvalidArg;
  xEventLoopScheduler *scheduler = xEventLoopGetScheduler(xEventLoopCurrent());
  if (!scheduler) return xErrno_InvalidContext;
  xQuicEndpoint ep = calloc(1, sizeof(*ep));
  if (!ep) return xErrno_NoMemory;
  ep->loop   = xEventLoopCurrent();
  ep->clock  = xEventLoopTestClock(ep->loop);
  ep->owned  = true;
  ep->server = role == xQuicRole_Server;
  ep->flush  = ep->server && scheduler->ready ? QUIC_FLUSH_IDLE : QUIC_FLUSH_DIRECT;
  xListInit(&ep->connections);
  xListInit(&ep->closing);
  xListInit(&ep->runnable);
  xListInit(&ep->blocked);
  xListInit(&ep->incoming);
  xListInit(&ep->ready);
  ep->next_retire = UINT64_MAX;
  ep->deadlines   = xHeapCreate(compare_expiry, set_heap_index, 0);
  ep->routes      = quic_routes_create();
  xErrno err = ep->routes && ep->deadlines ? configure(&ep->options, options) : xErrno_NoMemory;
  if (!err) err = quic_tls_init(ep, tls);
  if (!err) {
    err = dispatcher ? quic_dispatch_join(dispatcher, index, ep)
                     : quic_bind_socket(host, port, xEvent_Read, on_socket, ep, &ep->socket,
                                        &ep->local, &ep->local_len, &ep->port);
  }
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

xErrno xQuicEndpointBind(const char *host, uint16_t port, xQuicRole role, const xTlsConf *tls,
                         const xQuicOptions *options, xQuicEndpoint *out) {
  return create_endpoint(host, port, role, tls, options, NULL, 0, out);
}

xErrno xQuicEndpointJoin(xQuicDispatcher dispatcher, size_t index, const xTlsConf *tls,
                         const xQuicOptions *options, xQuicEndpoint *out) {
  if (!dispatcher) {
    if (out) *out = NULL;
    return xErrno_InvalidArg;
  }
  return create_endpoint(NULL, 0, xQuicRole_Server, tls, options, dispatcher, index, out);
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
                      NULL, out);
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
  if (ep->worker) quic_dispatch_finish(ep->worker, true, false);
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
  if (xListEmpty(&ep->closing)) return;
  uint64_t now = quic_now(ep);
  if (ep->owned && !ep->error && ep->next_retire > now &&
      ep->count - ep->active <= ep->options.max_connections)
    return;
  ep->next_retire = UINT64_MAX;
  xList   *it, *next;
  xListForEachSafe(it, next, &ep->closing) {
    xQuicConn c = xContainerOf(it, struct xQuicConn_, link);
    /* Even the last handle can leave a CONNECTION_CLOSE queued on EAGAIN.
     * Keep its socket through the writable retry, bounded by the close timer. */
    if (ep->error || (!ep->owned && !c->blocked) || c->retire_at <= now ||
        ep->count - ep->active > ep->options.max_connections)
      quic_retire(c);
    else if (c->retire_at < ep->next_retire)
      ep->next_retire = c->retire_at;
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
  xList *it, *next;
  xListForEachSafe(it, next, &ep->connections) {
    xQuicConn c = xContainerOf(it, struct xQuicConn_, link);
    quic_shutdown(c, error);
  }
  stop_io(ep);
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
  if (ep->worker) quic_dispatch_stop(ep, false);
  xList *it, *next;
  xListForEachSafe(it, next, &ep->connections) {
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
  if (arm(ep, 0)) return;
  if (ep->worker)
    quic_dispatch_retry(ep->worker);
  else
    xSocketSetMask(ep->socket, xEvent_Read | xEvent_Write);
}

/* A malformed datagram consumes one unit of the read budget. A false
 * return ends the batch, an empty packet simply advances to the next. */
bool quic_read_datagram(xSocket socket, QuicDatagram *packet, uint8_t *buffer) {
  packet->peer_len = sizeof(packet->peer);
  ssize_t n        = xSocketRecvFrom(socket, buffer, 65536, &packet->peer.sa, &packet->peer_len);
  if (n < 0) {
    packet->size = 0;
    return errno == EINTR;
  }
  quic_decode_datagram(packet, buffer, (size_t)n);
  return true;
}

void quic_decode_datagram(QuicDatagram *packet, uint8_t *buffer, size_t size) {
  packet->size = 0;
  if (!size || packet->peer_len > sizeof(packet->peer)) return;
  ngtcp2_version_cid header;
  if (!ngtcp2_pkt_decode_version_cid(&header, buffer, size, QUIC_CID_LEN) && header.dcidlen &&
      header.dcidlen <= NGTCP2_MAX_CIDLEN) {
    ngtcp2_cid_init(&packet->dcid, header.dcid, header.dcidlen);
    packet->data        = buffer;
    packet->size        = size;
    packet->reservation = NULL;
  }
}

static void receive_batch(xQuicEndpoint ep) {
  uint8_t      buffer[65536];
  QuicDatagram packet;
  for (unsigned i = 0; i < QUIC_READ_BUDGET; ++i) {
    if (!quic_read_datagram(ep->socket, &packet, buffer)) break;
    if (packet.size) quic_receive(ep, &packet);
  }
}

static void drive_connection(xQuicConn c, unsigned *budget) {
  if (c->quic) {
    uint64_t now = quic_now(c->ep);
    if (ngtcp2_conn_get_expiry2(c->quic) <= now) {
      int rv = ngtcp2_conn_handle_expiry(c->quic, now);
      if (rv) {
        quic_fail(c, rv);
        return;
      }
    }
  }
  quic_send(c, budget);
  quic_close_unused(c);
  if (!c->quic) return;
  if (c->needs_send && !c->blocked)
    xListAddTail(&c->ep->runnable, &c->work);
  else
    set_expiry(c, ngtcp2_conn_get_expiry2(c->quic));
}

static void drive_connections(xQuicEndpoint ep, bool writable) {
  if (ep->flush != QUIC_FLUSH_DIRECT) ep->flush = QUIC_FLUSH_IDLE;
  if (writable) {
    while (!xListEmpty(&ep->blocked)) {
      xList *item = ep->blocked.next;
      xListDel(item);
      xListAddTail(&ep->runnable, item);
    }
  }
  /* Snapshot due timers before sending. A received packet can have moved
   * its deadline, so recheck ngtcp2 when the connection gets its turn. */
  uint64_t  now = quic_now(ep);
  xQuicConn c;
  while ((c = xHeapPeek(ep->deadlines)) && c->expiry != UINT64_MAX && c->expiry <= now) {
    set_expiry(c, UINT64_MAX);
    c->needs_send = true;
    if (c->blocked || xListEmpty(&c->work)) {
      xListDel(&c->work);
      xListAddTail(&ep->runnable, &c->work);
    }
  }
  /* One turn per ready connection. An unfinished sender goes behind
   * every other sender, even if this round consumes the whole budget. */
  unsigned budget = QUIC_WRITE_BUDGET;
  xList   *last   = ep->runnable.prev;
  while (budget && !xListEmpty(&ep->runnable)) {
    c = xContainerOf(ep->runnable.next, struct xQuicConn_, work);
    xListDel(&c->work);
    xListInit(&c->work);
    unsigned turn = budget < CONNECTION_BUDGET ? budget : CONNECTION_BUDGET;
    budget -= turn;
    drive_connection(c, &turn);
    budget += turn;
    if (&c->work == last) break;
  }
}

static void set_deadline(xQuicEndpoint ep) {
  uint64_t  deadline = ep->next_retire;
  xQuicConn first    = xHeapPeek(ep->deadlines);
  if (first && first->expiry < deadline) deadline = first->expiry;
  if (ep->packets_ready || !xListEmpty(&ep->runnable)) deadline = 0;
  bool blocked = !xListEmpty(&ep->blocked);
  if (ep->worker) {
    /* Releasing a full send queue normally wakes us. Retain a fallback
     * deadline in case posting that wake ran out of memory. */
    if (blocked) {
      uint64_t retry = quic_now(ep) + 10 * NGTCP2_MILLISECONDS;
      if (deadline > retry) deadline = retry;
    }
  } else {
    xEventMask mask = xEvent_Read | (blocked ? xEvent_Write : 0);
    if ((xSocketMask(ep->socket) & (xEvent_Read | xEvent_Write)) != mask &&
        xSocketSetMask(ep->socket, mask) != xErrno_Ok) {
      shutdown_endpoint(ep, xErrno_SysError);
      return;
    }
  }
  if (!arm(ep, deadline)) shutdown_endpoint(ep, xErrno_NoMemory);
}

static void drive(xQuicEndpoint ep, xEventMask mask) {
  if (ep->driving) return;
  ep->driving = true;
  bool received = ep->packets_ready || (mask & xEvent_Read);
  bool writable = ep->worker || (mask & xEvent_Write) != 0;
  /* Once readers have had their turn, flush replies before processing
   * another connection's input. With a single connection, first take
   * any new ACKs and credit. Spend the write budget only once per turn. */
  bool sent_first =
    received && ep->flush == QUIC_FLUSH_YIELDED && ep->active > 1 && !xListEmpty(&ep->runnable);
  if (sent_first) drive_connections(ep, writable);
  if (ep->packets_ready) {
    ep->packets_ready = false;
    quic_dispatch_receive(ep);
  } else if (!ep->worker && (mask & xEvent_Read)) {
    receive_batch(ep);
  }
  /* A new batch may defer its ACKs once, even under continuous input. */
  if (received && ep->flush == QUIC_FLUSH_IDLE && !xListEmpty(&ep->ready) &&
      !xListEmpty(&ep->runnable) && xListEmpty(&ep->blocked)) {
    ep->flush = QUIC_FLUSH_NOTIFIED;
  } else if (!sent_first && !ep->error) {
    drive_connections(ep, writable);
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

/* A nested run inside a user callback can deliver the notification while
 * drive is still on the stack. set_deadline schedules the deferred batch. */
void quic_dispatch_ready(xQuicEndpoint ep) {
  ep->packets_ready = true;
  drive(ep, 0);
}

static void on_socket(xSocket socket, xEventMask mask, void *arg) {
  (void)socket;
  drive(arg, mask);
}

static void on_timer(void *arg) {
  xQuicEndpoint ep = arg;
  ep->timer        = NULL;
  if (ep->driving) return;
  if (ep->flush == QUIC_FLUSH_NOTIFIED && !xListEmpty(&ep->runnable)) {
    /* The loop has dispatched I/O and posts, including WebTransport
     * notifications. Give runnable readers one turn to combine the ACK
     * with their reply. The next timer pass runs even for a silent app. */
    xEventLoopScheduler *scheduler = xEventLoopGetScheduler(ep->loop);
    ep->driving                    = true;
    bool ready  = scheduler && scheduler->ready && scheduler->ready(scheduler->context);
    ep->driving = false;
    if (ready && !ep->error && arm(ep, 0)) {
      ep->flush = QUIC_FLUSH_YIELDED;
      return;
    }
  }
  drive(ep, 0);
}

static void on_cancel(void *arg) {
  xQuicEndpoint ep = arg;
  if (!ep->timer) return;
  ep->timer        = NULL;
  shutdown_endpoint(ep, xErrno_Cancelled);
}
