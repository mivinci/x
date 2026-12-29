/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#if defined(XQUIC_HAS_MMSG) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "quic_private.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <x/base/memory.h>
#include <x/base/thread.h>

/* Keep a short lock hold per batch, even if packets go to different workers. */
enum {
  UDP_BATCH  = 4,
  UDP_BUFFER = 65536,
#ifdef XQUIC_HAS_MMSG
  INPUT_BYTES = UDP_BATCH * UDP_BUFFER
#else
  INPUT_BYTES = (UDP_BATCH - 1) * QUIC_PACKET_SIZE + UDP_BUFFER
#endif
};

/* Keep ordinary packets in the ring. Only oversized UDP payloads need a
 * separate allocation, still bounded by the number of reserved slots. */
typedef struct {
  QuicDatagram packet;
  uint8_t      data[QUIC_PACKET_SIZE];
} QuicSlot;

typedef struct {
  QuicWorker           *worker;
  ngtcp2_sockaddr_union peer;
  socklen_t             len;
  size_t                size;
  uint8_t               data[QUIC_PACKET_SIZE];
} QuicOutput;

struct QuicWorker {
  xQuicDispatcher  dispatcher;
  xQuicEndpoint    endpoint;
  QuicSlot        *slots;
  size_t           first;
  bool             accepting;
  bool             notified;
  bool             waiting_write;
  xQuicWorkerStats stats;
};

struct xQuicDispatcher_ {
  xEventLoop              loop;
  xSocket                 socket;
  xTimer                  lifetime;
  struct sockaddr_storage local;
  socklen_t               local_len;
  uint16_t                port;
  size_t                  count;
  size_t                  capacity;
  size_t                  next;
  bool                    started;
  bool                    draining;
  /* Output publication and socket reads can proceed independently.
   * When both locks are needed, take output before the routing lock. */
  xMutex                  output_lock;
  xMutex                  lock;
  xMap                    routes;
  QuicWorker             *workers;
  uint8_t                *input;
  QuicOutput             *outgoing;
  size_t                  head;
  size_t                  used;
  size_t                  limit;
};

static void on_socket(xSocket socket, xEventMask mask, void *arg);
static bool notify_worker(QuicWorker *w);
static void flush_output(xQuicDispatcher d, xSocket socket, bool closing);

/* Only thread-independent storage can outlive the owner loop. Endpoints
 * and outstanding managed posts retain the dispatcher separately. */
static void free_dispatcher(void *arg) {
  xQuicDispatcher d = arg;
  xMapDestroy(d->routes);
  xMutexDestroy(&d->lock);
  xMutexDestroy(&d->output_lock);
  free(d->workers);
  free(d->input);
  free(d->outgoing);
}

static void stop_dispatcher(void *arg) {
  xQuicDispatcher d = arg;
  xMutexLock(&d->output_lock);
  xMutexLock(&d->lock);
  d->draining    = true;
  d->lifetime    = NULL;
  xSocket socket = d->socket;
  d->socket      = NULL;
  xMutexUnlock(&d->output_lock);
  for (size_t i = 0; i < d->count; ++i) {
    QuicWorker *w = &d->workers[i];
    if (w->endpoint) notify_worker(w);
  }
  xMutexUnlock(&d->lock);
  /* A final CONNECTION_CLOSE can outlive the endpoint that encoded it. */
  if (socket) flush_output(d, socket, true);
  xSocketDestroy(socket);
}

void xQuicDispatcherDestroy(xQuicDispatcher d) {
  if (!d) return;
  if (d->socket) {
    bool rebind = d->loop != xEventLoopCurrent();
    if (rebind) xEventLoopEnter(d->loop);
    if (d->lifetime) xTimerStop(d->lifetime);
    stop_dispatcher(d);
    if (rebind) xEventLoopLeave();
  }
  xRelease(d);
}

xErrno xQuicDispatcherBind(const char *host, uint16_t port, size_t workers, size_t capacity,
                           xQuicDispatcher *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (!workers || workers > SIZE_MAX / sizeof(QuicWorker) || !capacity ||
      capacity > SIZE_MAX / sizeof(QuicSlot) / workers ||
      capacity > SIZE_MAX / sizeof(QuicOutput) / workers)
    return xErrno_InvalidArg;
  if (!xEventLoopGetScheduler(xEventLoopCurrent())) return xErrno_InvalidContext;
  static xVTable  vtable = {.dtor = free_dispatcher};
  xQuicDispatcher d      = xAlloc("xQuicDispatcher", sizeof(*d), 1, &vtable);
  if (!d) return xErrno_NoMemory;
  memset(d, 0, sizeof(*d));
  xMutexInit(&d->lock);
  xMutexInit(&d->output_lock);
  d->loop     = xEventLoopCurrent();
  d->count    = workers;
  d->capacity = capacity;
  d->routes   = quic_routes_create();
  d->workers  = calloc(workers, sizeof(*d->workers));
  d->input    = malloc(INPUT_BYTES);
  d->limit    = workers * capacity;
  d->outgoing = calloc(d->limit, sizeof(*d->outgoing));
  if (!d->routes || !d->workers || !d->input || !d->outgoing) {
    xRelease(d);
    return xErrno_NoMemory;
  }
  xErrno err =
    quic_bind_socket(host, port, 0, on_socket, d, &d->socket, &d->local, &d->local_len, &d->port);
  if (!err) {
    d->lifetime = xTimerStart(stop_dispatcher, d, stop_dispatcher, UINT64_MAX, 0);
    if (!d->lifetime) err = xErrno_NoMemory;
  }
  if (err) {
    int saved = errno;
    xQuicDispatcherDestroy(d);
    errno = saved;
    return err;
  }
  *out = d;
  return xErrno_Ok;
}

uint16_t xQuicDispatcherPort(xQuicDispatcher d) {
  return d ? d->port : 0;
}

xErrno xQuicDispatcherGetStats(xQuicDispatcher d, size_t index, xQuicWorkerStats *out) {
  if (!d || index >= d->count || !out) return xErrno_InvalidArg;
  xMutexLock(&d->output_lock);
  xMutexLock(&d->lock);
  *out = d->workers[index].stats;
  xMutexUnlock(&d->lock);
  xMutexUnlock(&d->output_lock);
  return xErrno_Ok;
}

xErrno quic_dispatch_join(xQuicDispatcher d, size_t index, xQuicEndpoint ep) {
  if (index >= d->count) return xErrno_InvalidArg;
  QuicWorker *w     = &d->workers[index];
  QuicSlot   *slots = calloc(d->capacity, sizeof(*slots));
  if (!slots) return xErrno_NoMemory;
  xMutexLock(&d->lock);
  if (d->started || d->draining || w->endpoint) {
    xMutexUnlock(&d->lock);
    free(slots);
    return xErrno_InvalidState;
  }
  xRetain(d);
  ep->worker    = w;
  ep->local     = d->local;
  ep->local_len = d->local_len;
  ep->port      = d->port;
  w->dispatcher = d;
  w->endpoint   = ep;
  w->slots      = slots;
  w->accepting  = true;
  xMutexUnlock(&d->lock);
  return xErrno_Ok;
}

xErrno xQuicDispatcherStart(xQuicDispatcher d) {
  if (!d) return xErrno_InvalidArg;
  if (d->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  xMutexLock(&d->lock);
  xErrno err = xErrno_InvalidState;
  if (!d->started && !d->draining) {
    size_t i = 0;
    while (i < d->count && d->workers[i].accepting)
      ++i;
    if (i == d->count) {
      err        = xSocketSetMask(d->socket, xEvent_Read);
      d->started = !err;
    }
  }
  xMutexUnlock(&d->lock);
  return err;
}

void xQuicDispatcherDrain(xQuicDispatcher d) {
  if (!d) return;
  xMutexLock(&d->lock);
  d->draining = true;
  xMutexUnlock(&d->lock);
}

static xErrno register_route(QuicWorker *w, QuicRoute *route) {
  xMap routes = w->dispatcher->routes;
  if (xMapGet(routes, &route->cid)) return xErrno_AlreadyExists;
  xErrno err = xMapSet(routes, &route->cid, w);
  if (!err) ++w->stats.routes;
  return err;
}

xErrno quic_dispatch_register(QuicWorker *w, QuicRoute *route) {
  xMutexLock(&w->dispatcher->lock);
  xErrno err = register_route(w, route);
  xMutexUnlock(&w->dispatcher->lock);
  return err;
}

void quic_dispatch_remove(QuicWorker *w, const ngtcp2_cid *cid) {
  xMutexLock(&w->dispatcher->lock);
  xMapDel(w->dispatcher->routes, cid);
  --w->stats.routes;
  xMutexUnlock(&w->dispatcher->lock);
}

void quic_dispatch_finish(QuicWorker *w, bool pending, bool active) {
  xMutexLock(&w->dispatcher->lock);
  if (pending) --w->stats.pending;
  if (active) --w->stats.active;
  xMutexUnlock(&w->dispatcher->lock);
}

/* The first Initial reserves a route and both admission slots before it
 * becomes visible to the worker. Retransmissions follow that same route. */
static QuicWorker *assign_initial(xQuicDispatcher d, QuicDatagram *packet) {
  ngtcp2_pkt_hd initial;
  if (d->draining || !quic_initial(packet, &initial)) return NULL;
  for (size_t i = 0; i < d->count; ++i) {
    QuicWorker *w = &d->workers[d->next];
    d->next       = (d->next + 1) % d->count;
    if (!w->accepting || w->stats.queued == d->capacity ||
        w->stats.active >= w->endpoint->options.max_connections ||
        w->stats.pending >= w->endpoint->options.max_pending_connections)
      continue;
    QuicRoute *route = malloc(sizeof(*route));
    if (!route) return NULL;
    route->cid = packet->dcid;
    if (register_route(w, route)) {
      free(route);
      return NULL;
    }
    packet->reservation = route;
    ++w->stats.pending;
    ++w->stats.active;
    ++w->stats.assignments;
    return w;
  }
  return NULL;
}

static void discard_reservation(QuicWorker *w, QuicRoute *route) {
  xMapDel(w->dispatcher->routes, &route->cid);
  --w->stats.routes;
  --w->stats.pending;
  --w->stats.active;
  free(route);
}

static void on_packets(void *arg) {
  QuicWorker *w = arg;
  /* Only this loop detaches its endpoint. A callback may do so while
   * driving it, leaving the post as the last dispatcher reference. */
  if (w->endpoint) quic_dispatch_ready(w->endpoint);
  xRelease(w->dispatcher);
}

static void cancel_packets(void *arg) {
  QuicWorker *w = arg;
  /* The endpoint's timer teardown already discarded the ring. */
  xRelease(w->dispatcher);
}

/* Called under the same lock as endpoint detachment. Posting cannot race
 * loop destruction. The consumer takes the lock before reading its batch. */
static bool post_worker(QuicWorker *w) {
  xRetain(w->dispatcher);
  if (xEventLoopPostManaged(w->endpoint->loop, on_packets, w, cancel_packets)) {
    xRelease(w->dispatcher);
    return false;
  }
  w->notified = true;
  ++w->stats.posts;
  return true;
}

static bool notify_worker(QuicWorker *w) {
  return w->notified || post_worker(w);
}

void quic_dispatch_retry(QuicWorker *w) {
  xMutexLock(&w->dispatcher->lock);
  notify_worker(w);
  xMutexUnlock(&w->dispatcher->lock);
}

/* Same-loop endpoints can run after this receive batch without posting a
 * wake to the loop already handling the socket. The notified flag covers
 * nested reads and keeps each worker in the batch at most once. */
static void enqueue(xQuicDispatcher d, QuicDatagram *packet, QuicWorker **local, size_t *count) {
  QuicWorker *w = xMapGet(d->routes, &packet->dcid);
  if (!w) w = assign_initial(d, packet);
  if (!w) return;
  if (!w->endpoint || w->stats.queued == d->capacity) goto drop;
  QuicSlot *slot = &w->slots[(w->first + w->stats.queued) % d->capacity];
  uint8_t  *data = packet->size <= sizeof(slot->data) ? slot->data : malloc(packet->size);
  if (!data) goto drop;
  if (!w->notified && w->endpoint->loop == d->loop) {
    w->notified       = true;
    local[(*count)++] = w;
  } else if (!notify_worker(w)) {
    if (data != slot->data) free(data);
    goto drop;
  }
  slot->packet      = *packet;
  slot->packet.data = data;
  memcpy(data, packet->data, packet->size);
  ++w->stats.queued;
  if (w->stats.peak_queued < w->stats.queued) w->stats.peak_queued = w->stats.queued;
  return;

drop:
  ++w->stats.dropped;
  if (packet->reservation) discard_reservation(w, packet->reservation);
}

/* Collect packets before taking the routing lock. Never truncate a peer's
 * UDP payload to the smaller size we use for our own outgoing packets. */
static size_t read_batch(xSocket socket, uint8_t *buffer, QuicDatagram *packets, size_t limit) {
#ifdef XQUIC_HAS_MMSG
  struct mmsghdr msgs[UDP_BATCH] = {0};
  struct iovec   iov[UDP_BATCH];
  for (size_t i = 0; i < limit; ++i) {
    iov[i].iov_base             = buffer + i * UDP_BUFFER;
    iov[i].iov_len              = UDP_BUFFER;
    msgs[i].msg_hdr.msg_name    = &packets[i].peer;
    msgs[i].msg_hdr.msg_namelen = sizeof(packets[i].peer);
    msgs[i].msg_hdr.msg_iov     = &iov[i];
    msgs[i].msg_hdr.msg_iovlen  = 1;
  }
  int n = recvmmsg(xSocketFd(socket), msgs, (unsigned)limit, MSG_DONTWAIT, NULL);
  if (n >= 0) {
    for (int i = 0; i < n; ++i) {
      packets[i].peer_len = msgs[i].msg_hdr.msg_namelen;
      quic_decode_datagram(&packets[i], iov[i].iov_base, msgs[i].msg_len);
    }
    return (size_t)n;
  }
  if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
#endif
  size_t count = 0, used = 0;
  while (count < limit && used <= INPUT_BYTES - UDP_BUFFER) {
    QuicDatagram *packet = &packets[count];
    if (!quic_read_datagram(socket, packet, buffer + used)) break;
    used += packet->size;
    ++count;
  }
  return count;
}

static void on_socket(xSocket socket, xEventMask mask, void *arg) {
  xQuicDispatcher d = arg;
  if (mask & xEvent_Write) {
    flush_output(d, socket, false);
    if (!d->socket) return;
  }
  if (!(mask & xEvent_Read)) return;
  QuicWorker  *local[QUIC_READ_BUDGET];
  size_t       count = 0;
  QuicDatagram packets[UDP_BATCH];
  size_t       left = QUIC_READ_BUDGET;
  while (left) {
    size_t limit = left < UDP_BATCH ? left : UDP_BATCH;
    size_t n     = read_batch(socket, d->input, packets, limit);
    if (!n) break;
    xMutexLock(&d->lock);
    for (size_t i = 0; i < n; ++i) {
      if (packets[i].size) enqueue(d, &packets[i], local, &count);
    }
    xMutexUnlock(&d->lock);
    left -= n;
    if (n < limit) break;
  }
  if (count) {
    /* An observer may close all endpoints and the dispatcher. Only this
     * loop can detach the local endpoints. Recheck each before driving. */
    xRetain(d);
    for (size_t i = 0; i < count; ++i) {
      if (local[i]->endpoint) quic_dispatch_ready(local[i]->endpoint);
    }
    xRelease(d);
  }
}

static void release_slots(QuicWorker *w, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    QuicSlot *slot = &w->slots[w->first];
    if (slot->packet.reservation) discard_reservation(w, slot->packet.reservation);
    if (slot->packet.data != slot->data) free(slot->packet.data);
    w->first = (w->first + 1) % w->dispatcher->capacity;
  }
  w->stats.queued -= count;
  /* Reuse the hot prefix when the ring drains. Advancing through an
   * otherwise empty ring would dirty the entire configured capacity. */
  if (!w->stats.queued) w->first = 0;
}

void quic_dispatch_receive(xQuicEndpoint ep) {
  QuicWorker     *w = ep->worker;
  xQuicDispatcher d = w->dispatcher;
  xMutexLock(&d->lock);
  if (!d->socket) {
    xMutexUnlock(&d->lock);
    xQuicEndpointClose(ep);
    return;
  }
  size_t count = w->stats.queued;
  if (count > QUIC_READ_BUDGET) count = QUIC_READ_BUDGET;
  xMutexUnlock(&d->lock);
  /* Slots stay charged until the entire batch is consumed. No protocol
   * code, crypto or user notification runs under the dispatcher lock. */
  for (size_t i = 0; i < count; ++i) {
    QuicSlot *slot = &w->slots[(w->first + i) % d->capacity];
    quic_receive(ep, &slot->packet);
  }
  xMutexLock(&d->lock);
  w->stats.delivered += count;
  release_slots(w, count);
  ep->packets_ready = w->stats.queued != 0;
  w->notified       = ep->packets_ready;
  /* Destroy may have raced the unlocked batch while our original post
   * still covered the worker. Observe that close before going idle. */
  bool stopped = !d->socket;
  xMutexUnlock(&d->lock);
  if (stopped) xQuicEndpointClose(ep);
}

void quic_dispatch_stop(xQuicEndpoint ep, bool detach) {
  QuicWorker     *w = ep->worker;
  xQuicDispatcher d = w->dispatcher;
  xMutexLock(&d->lock);
  if (w->endpoint != ep) {
    xMutexUnlock(&d->lock);
    return;
  }
  w->accepting = false;
  if (detach) {
    w->endpoint      = NULL;
    w->stats.dropped += w->stats.queued;
    release_slots(w, w->stats.queued);
    free(w->slots);
    w->slots = NULL;
  }
  xMutexUnlock(&d->lock);
}

void quic_dispatch_release(QuicWorker *w) {
  xRelease(w->dispatcher);
}

#ifdef XQUIC_HAS_MMSG
static int send_batch(xQuicDispatcher d, xSocket socket, size_t first, size_t count) {
  struct mmsghdr msgs[UDP_BATCH] = {0};
  struct iovec   iov[UDP_BATCH];
  if (count > UDP_BATCH) count = UDP_BATCH;
  for (size_t i = 0; i < count; ++i) {
    QuicOutput *slot            = &d->outgoing[(first + i) % d->limit];
    iov[i].iov_base             = slot->data;
    iov[i].iov_len              = slot->size;
    msgs[i].msg_hdr.msg_name    = &slot->peer;
    msgs[i].msg_hdr.msg_namelen = slot->len;
    msgs[i].msg_hdr.msg_iov     = &iov[i];
    msgs[i].msg_hdr.msg_iovlen  = 1;
  }
  int n = sendmmsg(xSocketFd(socket), msgs, (unsigned)count, MSG_DONTWAIT);
  for (int i = 0; i < n; ++i) {
    if (msgs[i].msg_len != iov[i].iov_len) d->outgoing[(first + i) % d->limit].size = 0;
  }
  return n;
}
#endif

/* Serialize kernel writes on the socket loop. Each remote worker has
 * independent credits in the shared FIFO. A datagram owns its destination
 * and bytes even if the connection retires before the next flush. */
static void flush_output(xQuicDispatcher d, xSocket socket, bool closing) {
  xMutexLock(&d->output_lock);
  size_t count = d->used;
  xMutexUnlock(&d->output_lock);
  if (!closing && count > QUIC_WRITE_BUDGET) count = QUIC_WRITE_BUDGET;

  size_t sent = 0;
  while (sent < count) {
#ifdef XQUIC_HAS_MMSG
    if (count - sent > 1) {
      int n = send_batch(d, socket, d->head + sent, count - sent);
      if (n > 0) {
        sent += (size_t)n;
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
      /* Retry a single datagram to isolate errors and support older kernels. */
    }
#endif
    QuicOutput *slot = &d->outgoing[(d->head + sent) % d->limit];
    ssize_t     n    = xSocketSendTo(socket, slot->data, slot->size, &slot->peer.sa, slot->len);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
    /* A network error on an asynchronous send is a lost datagram. QUIC
     * retains stream data until acknowledged and controls retransmission. */
    if (n != (ssize_t)slot->size) slot->size = 0;
    ++sent;
  }

  xMutexLock(&d->output_lock);
  size_t released = closing ? count : sent;
  for (size_t i = 0; i < released; ++i) {
    QuicOutput *slot = &d->outgoing[(d->head + i) % d->limit];
    QuicWorker *w    = slot->worker;
    if (i >= sent || !slot->size) ++w->stats.send_errors;
    --w->stats.outgoing;
    if (w->waiting_write) {
      /* The current receive notification can still be in flight after
       * its write turn has blocked. Give the returned credit its own
       * wake, coalesced by waiting_write until the next full queue. */
      xMutexLock(&d->lock);
      if (!w->endpoint || post_worker(w)) w->waiting_write = false;
      xMutexUnlock(&d->lock);
    }
  }
  d->used -= released;
  d->head   = d->used ? (d->head + released) % d->limit : 0;
  bool more = d->used != 0;
  xMutexUnlock(&d->output_lock);
  if (closing) return;

  xEventMask mask = xEvent_Read | (more ? xEvent_Write : 0);
  if ((xSocketMask(socket) & (xEvent_Read | xEvent_Write)) != mask &&
      xSocketSetMask(socket, mask) != xErrno_Ok) {
    xTimerStop(d->lifetime);
    stop_dispatcher(d);
  }
}

static void on_output(void *arg) {
  xQuicDispatcher d = arg;
  if (d->socket) flush_output(d, d->socket, false);
  xRelease(d);
}

ssize_t quic_dispatch_send(xQuicConn c) {
  QuicWorker        *w    = c->ep->worker;
  xQuicDispatcher    d    = w->dispatcher;
  const ngtcp2_addr *peer = &c->path.path.remote;
  /* A local connection can use the socket immediately, preserving FIFO
   * after a previous send hit kernel backpressure. */
  if (c->ep->loop == d->loop && d->socket && !w->stats.outgoing) {
    ssize_t n = xSocketSendTo(d->socket, c->packet, c->packet_len, peer->addr, peer->addrlen);
    if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) return n;
  }

  xMutexLock(&d->output_lock);
  int error = 0;
  if (!d->socket) {
    /* The closing listener has already signalled this worker. Its final
     * write turn may run before the receive side observes the close. */
    error = ECANCELED;
  } else if (w->stats.outgoing == d->capacity) {
    w->waiting_write = true;
    error            = EAGAIN;
  } else if (!d->used) {
    xRetain(d);
    xErrno status = xEventLoopPostManaged(d->loop, on_output, d, xRelease);
    if (status) {
      /* The loop rejects posts before its timers detach the socket. */
      xRelease(d);
      error = status == xErrno_InvalidState ? ECANCELED : ENOMEM;
    }
  }
  if (error) {
    xMutexUnlock(&d->output_lock);
    errno = error;
    return -1;
  }
  QuicOutput *slot = &d->outgoing[(d->head + d->used) % d->limit];
  slot->worker     = w;
  slot->len        = peer->addrlen;
  memcpy(&slot->peer, peer->addr, slot->len);
  slot->size = c->packet_len;
  memcpy(slot->data, c->packet, c->packet_len);
  ++d->used;
  ++w->stats.outgoing;
  if (w->stats.peak_outgoing < w->stats.outgoing) w->stats.peak_outgoing = w->stats.outgoing;
  xMutexUnlock(&d->output_lock);
  return (ssize_t)c->packet_len;
}
