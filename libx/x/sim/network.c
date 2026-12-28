/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "network_private.h"

#include <x/base/trace_private.h>

static xErrno get_route(xSimNode a, xSimNode b, SimRoute **out) {
  if (!a || !b || a->sim != b->sim) return xErrno_InvalidArg;
  if (a->sim->owner != loop_thread_id()) return xErrno_InvalidContext;
  *out = sim_route(a, b);
  return *out ? xErrno_Ok : xErrno_NoMemory;
}

SimRoute *sim_route(xSimNode a, xSimNode b) {
  SimNetwork *net = sim_network(a->sim);
  if (!net) return NULL;
  if (a->id > b->id) {
    xSimNode swap = b;
    b             = a;
    a             = swap;
  }
  for (SimRoute *p = net->routes; p; p = p->next)
    if (p->a == a && p->b == b) return p;
  SimRoute *route = calloc(1, sizeof(*route));
  if (!route) return NULL;
  route->a    = a;
  route->b    = b;
  route->next = net->routes;
  net->routes = route;
  return route;
}

xSimNetworkStats xSimNetworkGetStats(xSim sim) {
  return sim && sim->net ? sim->net->stats : (xSimNetworkStats){0};
}

xErrno xSimGetLink(xSimNode a, xSimNode b, xSimLink *out) {
  if (!out) return xErrno_InvalidArg;
  SimRoute *route;
  xErrno    error = get_route(a, b, &route);
  if (error) return error;
  *out = route->options;
  return xErrno_Ok;
}

static void release_bytes(SimSocket *socket, size_t count) {
  socket->buffered -= count;
  socket->node->sim->net->stats.buffered -= count;
}

static void drop_packet(SimPacketData *packet) {
  SimNetwork *net = packet->target->node->sim->net;
  xListDel(&packet->link);
  --net->stats.pending;
  ++net->stats.dropped;
  if (packet->kind == SimDatagram && !packet->size) --packet->target->empty_datagrams;
  release_bytes(packet->target, packet->size);
  free(packet);
}

static bool probability(double rate) {
  return rate >= 0 && rate <= 1;
}

static uint64_t cutoff(double rate) {
  return (uint64_t)(rate * (double)(UINT64_C(1) << 53));
}

xErrno xSimSetLink(xSimNode a, xSimNode b, const xSimLink *options) {
  if (!options || !probability(options->loss) || !probability(options->duplicate) ||
      !probability(options->reorder) || options->latency_ms > UINT64_MAX / TIMER_NS_PER_MS)
    return xErrno_InvalidArg;
  SimRoute *route;
  xErrno    error = get_route(a, b, &route);
  if (error) return error;
  uint64_t hash = sim_mix(route->a->id, route->b->id);
  hash          = sim_mix(sim_mix(hash, options->latency_ms), options->bandwidth);
  hash          = sim_mix(sim_mix(hash, options->buffer_size), cutoff(options->loss));
  hash          = sim_mix(sim_mix(hash, cutoff(options->duplicate)), cutoff(options->reorder));
  sim_observe(a->sim, SimConfigureLink, sim_mix(hash, options->partitioned * 2 + options->held));
  if (xSimStatus(a->sim)) return xSimStatus(a->sim);
  route->options = *options;
  if (options->partitioned) {
    xList *it, *next;
    xListForEachSafe(it, next, &a->sim->net->inflight) {
      SimPacketData *packet = xContainerOf(it, SimPacketData, link);
      if (packet->route == route && packet->kind == SimDatagram) drop_packet(packet);
    }
  }
  return xErrno_Ok;
}

xErrno xSimDisconnect(xSimNode a, xSimNode b) {
  SimRoute *route;
  xErrno    error = get_route(a, b, &route);
  if (error) return error;
  sim_observe(a->sim, SimReset, sim_mix(route->a->id, route->b->id));
  if (xSimStatus(a->sim)) return xSimStatus(a->sim);
  xList *it;
  xListForEach(it, &a->sim->net->sockets) {
    SimSocket *socket = xContainerOf(it, SimSocket, link);
    if (socket->type == SOCK_STREAM && socket->route == route) sim_tcp_reset(socket);
  }
  return xSimStatus(a->sim);
}

/* Each queued transfer owns its bytes through delivery. Reserve its place in
 * the receive window now, so a paused reader backpressures even a slow link. */
enum LinkChoice {
  Loss = 1,
  Duplicate,
  Reorder
};

static bool draw(xSim sim, enum LinkChoice choice, double probability) {
  if (probability == 0 || probability == 1) return probability == 1;
  xSimDomain domain = choice == Reorder ? xSimDomain_Network : xSimDomain_Fault;
  return xSimChoose(sim, domain, choice, UINT64_C(1) << 53) < cutoff(probability);
}

static int queue_packet(SimSocket *from, SimSocket *to, SimRoute *route, enum PacketKind kind,
                        const void *data, size_t size) {
  xSim           sim    = from->node->sim;
  SimNetwork    *net    = sim->net;
  SimPacketData *packet = malloc(sizeof(*packet) + size);
  if (!packet) return sim_error(ENOMEM);
  packet->kind   = kind;
  packet->target = to;
  packet->route  = route;
  packet->source = sim_source(from, to->node);
  packet->serial = ++net->next_packet;
  packet->size   = size;
  packet->offset = 0;
  if (size) memcpy(packet->data, data, size);

  unsigned        direction = from->node != route->a;
  const xSimLink *link      = &route->options;
  uint64_t        at        = xSimNowNs(sim);
  if (link->bandwidth && size) {
    /* One simulated write is capped at 64 KiB. Round transmission up. */
    uint64_t duration = 1 + (size * UINT64_C(1000000000) - 1) / link->bandwidth;
    if (route->available[direction] > at) at = route->available[direction];
    at                          = timer_add_ns(at, duration);
    route->available[direction] = at;
  }
  uint64_t delay = link->latency_ms * TIMER_NS_PER_MS;
  at             = timer_add_ns(at, delay);
  if (kind == SimDatagram) {
    if (route->delayed[direction]) {
      route->delayed[direction] = false;
    } else if (draw(sim, Reorder, link->reorder)) {
      route->delayed[direction] = true;
      at                        = timer_add_ns(at, delay ? delay : TIMER_NS_PER_MS);
    }
  } else {
    /* Model a lost segment as a delayed retransmission. Subsequent data
     * and FIN cannot overtake it. Total loss stalls until the link heals. */
    if (link->loss < 1 && draw(sim, Loss, link->loss))
      at = timer_add_ns(at, delay ? timer_add_ns(delay, delay) : TIMER_NS_PER_MS);
    if (from->last_delivery > at) at = from->last_delivery;
    from->last_delivery = at;
  }
  packet->at      = at;
  xList *position = net->inflight.prev;
  while (position != &net->inflight && xContainerOf(position, SimPacketData, link)->at > at)
    position = position->prev;
  xListAdd(position, &packet->link);
  to->buffered += size;
  if (kind == SimDatagram && !size) ++to->empty_datagrams;
  net->stats.buffered += size;
  ++net->stats.pending;
  return 0;
}

int sim_transmit(SimSocket *from, SimSocket *to, SimRoute *route, enum PacketKind kind,
                 const void *bytes, size_t size) {
  if (kind != SimDatagram) return queue_packet(from, to, route, kind, bytes, size);
  xSim            sim      = from->node->sim;
  const xSimLink *link     = &route->options;
  size_t          capacity = sim_capacity(route);
  size_t          charged  = size ? size : 1;
  if (link->partitioned || charged > capacity ||
      to->buffered + to->empty_datagrams > capacity - charged || draw(sim, Loss, link->loss)) {
    ++sim->net->stats.dropped;
    return 0;
  }
  int result = queue_packet(from, to, route, kind, bytes, size);
  if (!result && to->buffered + to->empty_datagrams <= capacity - charged &&
      draw(sim, Duplicate, link->duplicate))
    queue_packet(from, to, route, kind, bytes, size);
  return result;
}

static SimPacketData *next_packet(xSim sim) {
  if (!sim->net) return NULL;
  xList *it;
  xListForEach(it, &sim->net->inflight) {
    SimPacketData  *packet  = xContainerOf(it, SimPacketData, link);
    const xSimLink *options = &packet->route->options;
    if (!options->held && !options->partitioned &&
        (packet->kind == SimDatagram || options->loss < 1))
      return packet;
  }
  return NULL;
}

bool sim_next_packet(xSim sim, uint64_t *at, uint64_t *subject) {
  SimPacketData *packet = next_packet(sim);
  if (!packet) return false;
  *subject =
    sim_mix(sim_mix(sim_mix(packet->serial, packet->target->id), packet->kind), packet->size);
  *at = packet->at;
  return true;
}

void sim_deliver_packet(xSim sim) {
  SimPacketData *packet = next_packet(sim);
  xListDel(&packet->link);
  --sim->net->stats.pending;
  ++sim->net->stats.delivered;
  SimSocket *target = packet->target;
#if X_TRACING
  xTraceSink sink = xTraceCurrent().sink;
  if (sink && sink->details) {
    /* The network delivers before the destination loop is notified. */
    xTraceRecord event = {.timestamp_ns = xSimNowNs(sim),
                          .thread_id    = (uint64_t)target->node->id << 32,
                          .subject      = sim->steps,
                          .value        = xSimJournalCount(sim->journal) - 1,
                          .kind         = xTraceKind_SimPacket};
    sink->record(sink, &event);
  }
#endif
  if (packet->kind == SimConnect) {
    sim_tcp_establish(target);
  } else if (packet->kind == SimFin) {
    target->eof = true;
  } else if (!target->read_closed) {
    xListAddTail(&target->input, &packet->link);
    return;
  } else {
    if (packet->kind == SimDatagram && !packet->size) --target->empty_datagrams;
    release_bytes(target, packet->size);
  }
  free(packet);
}

void sim_discard(SimSocket *socket) {
  SimNetwork *net = socket->node->sim->net;
  xList      *it, *next;
  xListForEachSafe(it, next, &net->inflight) {
    SimPacketData *packet = xContainerOf(it, SimPacketData, link);
    if (packet->target == socket) drop_packet(packet);
  }
  xListForEachSafe(it, next, &socket->input) {
    SimPacketData *packet = xContainerOf(it, SimPacketData, link);
    xListDel(it);
    free(packet);
  }
  release_bytes(socket, socket->buffered);
  socket->empty_datagrams = 0;
}

ssize_t sim_receive(SimSocket *socket, void *data, size_t len, int flags, struct sockaddr *src,
                    socklen_t *srclen) {
  if (socket->error) return sim_error(socket->error);
  if (socket->read_closed || (!len && socket->type == SOCK_STREAM)) return 0;
  if (xListEmpty(&socket->input)) return socket->eof ? 0 : sim_error(EAGAIN);
  SimPacketData *packet = xContainerOf(socket->input.next, SimPacketData, link);
  if (src && sim_copy_address(&packet->source, src, srclen)) return -1;
  size_t available = packet->size - packet->offset;
  size_t count     = len < available ? len : available;
  if (count) memcpy(data, packet->data + packet->offset, count);
  if (!(flags & MSG_PEEK)) {
    if (socket->type == SOCK_DGRAM || count == available) {
      xListDel(&packet->link);
      if (!packet->size) --socket->empty_datagrams;
      release_bytes(socket, available);
      free(packet);
    } else {
      release_bytes(socket, count);
      packet->offset += count;
    }
  }
  return (ssize_t)count;
}

void sim_network_crash(xSimNode node) {
  SimNetwork *net = node->sim->net;
  if (!net) return;
  for (SimRoute *route = net->routes; route; route = route->next) {
    if (route->a != node && route->b != node) continue;
    route->available[0] = route->available[1] = 0;
    route->delayed[0] = route->delayed[1] = false;
  }
  /* Discard undelivered traffic before retiring endpoints. A restarted
   * listener must never receive a previous incarnation's pending SYN. */
  xList *it, *next;
  xListForEachSafe(it, next, &net->inflight) {
    SimPacketData *p = xContainerOf(it, SimPacketData, link);
    if (p->route->a != node && p->route->b != node) continue;
    if (p->kind == SimConnect) {
      p->target->connecting = false;
      p->target->error      = ECONNREFUSED;
    }
    drop_packet(p);
  }
  xListForEach(it, &net->sockets) {
    SimSocket *s = xContainerOf(it, SimSocket, link);
    /* Even a closed sender may have left its last bytes and FIN in flight. */
    if (s->node != node && s->type == SOCK_STREAM && s->connected && !s->eof &&
        (s->route->a == node || s->route->b == node))
      sim_tcp_reset(s);
  }
  /* New sockets precede the listener that owns them. Skip the queued
   * children here. Retiring their listener frees them together. */
  xListForEachSafe(it, next, &net->sockets) {
    SimSocket *s = xContainerOf(it, SimSocket, link);
    if (s->node == node && xListEmpty(&s->pending)) sim_dispose(s, true);
  }
}
