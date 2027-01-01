/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "ice_private.h"

#include <stdlib.h>
#include <string.h>

#define ICE_PORT_HINTS_MAX (XRTC_ICE_PREDICTED_PORTS_MAX + XRTC_ICE_BIRTHDAY_INLINE_MAX)

// Only retain the proposed port and its supporting observation. The peer's
// advertised priority cannot move a proposal ahead of a normal check.
typedef struct {
  xRtcAddress base;
  uint16_t    port;
} PortHint;

typedef struct IcePortHints {
  uint32_t count;
  PortHint items[];
} IcePortHints;

xErrno xRtcIceSetPortStrategy(xRtcIceTransport handle, const xRtcIcePortStrategy *strategy) {
  Ice *ice = handle;
  if (!ice || !strategy || strategy->predicted > XRTC_ICE_PREDICTED_PORTS_MAX ||
      (ice->config.policy == xRtcIcePolicy_RelayOnly && strategy->predicted))
    return xErrno_InvalidArg;
  if (ice->pending.kind) return xErrno_Busy;
  if (ice->closed || ice->generation_id) return xErrno_InvalidState;
  ice->prediction_limit = strategy->predicted;
  return xErrno_Ok;
}

typedef struct {
  xRtcAddress last;
  int         step;
  bool        distinct_servers;
  bool        varies;
} PortMapping;

// Only the inline part of the birthday budget is published as port numbers.
typedef struct {
  Ice           *ice;
  IceGeneration *gen;
  unsigned       count;
  xRtcAddress    sent[ICE_PORT_HINTS_MAX];
} PortPublisher;

// The request that opened a mapping can receive the last response. Inspect
// first successful submissions in wire order, independently for each socket.
static PortMapping mappingFor(const IceGeneration *gen, const IceEndpoint *ep) {
  const xRtcAddress *samples[ICE_MAX_SERVERS] = {0};
  const xRtcAddress *first_server             = NULL;
  PortMapping        mapping                  = {0};
  for (const IceBinding *b = gen->bindings; b; b = b->next) {
    if (b->endpoint != ep || !b->send_order || !b->candidate.address.family) continue;
    if (b->candidate.type == xRtcIceCandidateType_Host) return (PortMapping){0};
    samples[b->send_order - 1] = &b->candidate.address;
    if (!first_server) first_server = &b->server;
    if (memcmp(first_server->ip, b->server.ip, 4)) mapping.distinct_servers = true;
  }
  bool regular = true;
  for (unsigned i = 0; i < ep->binding_count; ++i) {
    const xRtcAddress *sample = samples[i];
    if (!sample) {
      regular = false;
      continue;
    }
    if (mapping.last.port) {
      if (memcmp(mapping.last.ip, sample->ip, 4)) return (PortMapping){0};
      int step = (int)sample->port - mapping.last.port;
      if (step) mapping.varies = true;
      if (!step || step < -ICE_PORT_STEP_MAX || step > ICE_PORT_STEP_MAX ||
          (mapping.step && step != mapping.step))
        regular = false;
      mapping.step = step;
    }
    mapping.last = *sample;
  }
  if (!regular) mapping.step = 0;
  return mapping;
}

static void publish(PortPublisher *out, const xRtcAddress *base, uint16_t port,
                    xRtcIceBirthday *birthday) {
  // Reserve the final event for the end marker even if the host is slow to poll.
  if (out->ice->event_count >= ICE_MAX_EVENTS - 1) return;
  xRtcAddress address = *base;
  address.port        = port;
  for (const IceEndpoint *ep = out->gen->endpoints; ep; ep = ep->next)
    if (iceSameAddress(&ep->host.address, &address)) return;
  for (const IceBinding *b = out->gen->bindings; b; b = b->next)
    if (iceSameAddress(&b->candidate.address, &address)) return;
  for (unsigned i = 0; i < out->count; ++i)
    if (iceSameAddress(&out->sent[i], &address)) return;
  unsigned index   = out->count++;
  out->sent[index] = address;
  if (birthday) {
    birthday->ports[birthday->count++] = port;
    return;
  }
  xRtcIceCandidate hint;
  iceMakeCandidate(&hint, &address, xRtcIceCandidateType_PredictedPort, index);
  hint.related = *base;
  iceEmitSignal(out->ice, out->gen, &hint);
}

void icePublishPortHints(Ice *ice, IceGeneration *gen) {
  PortMapping        mappings[ICE_MAX_GATHER_ENDPOINTS];
  size_t             count    = 0;
  const PortMapping *observed = NULL;
  IceBirthday       *plan     = gen->birthday;
  for (IceEndpoint *ep = gen->endpoints; ep; ep = ep->next) {
    if (ep->closed || ep->turn || ep->host.address.family != 4 || !ep->has_mapping) continue;
    PortMapping mapping = mappingFor(gen, ep);
    if (!mapping.last.port) continue;
    mappings[count] = mapping;
    // A single server IP cannot distinguish address-dependent mapping from
    // a stable mapping. Advertise only one eligible interface per generation.
    if (plan && mapping.distinct_servers &&
        (!plan->base || ep->host.priority > plan->base->host.priority)) {
      plan->base = ep;
      observed   = &mappings[count];
    }
    ++count;
  }
  if (!count) return;

  PortPublisher out = {.ice = ice, .gen = gen};
  // Distribute the prediction budget across sockets in round-robin order.
  for (unsigned round = 1; round <= ice->prediction_limit; ++round) {
    for (size_t i = 0; i < count && out.count < ice->prediction_limit; ++i) {
      const PortMapping *mapping = &mappings[i];
      if (!mapping->step) continue;
      int port = mapping->last.port + (int)round * mapping->step;
      if (port < XRTC_ICE_HINT_PORT_MIN || port > UINT16_MAX) continue;
      publish(&out, &mapping->last, (uint16_t)port, NULL);
    }
  }
  if (!observed || ice->error || ice->event_count >= ICE_MAX_EVENTS - 1) return;
  uint32_t limit = iceBirthdayRoom(ice, gen);
  if (!limit) return;
  uint32_t     prefix = limit < XRTC_ICE_BIRTHDAY_INLINE_MAX ? limit : XRTC_ICE_BIRTHDAY_INLINE_MAX;
  xRtcIceEvent event  = {.kind = xRtcIceEventKind_Signal, .generation = gen->stats.generation};
  event.signal.kind   = xRtcIceSignalKind_Birthday;
  strcpy(event.signal.ufrag, gen->local.ufrag);
  xRtcIceBirthday *offer = &event.signal.birthday;
  offer->address         = observed->last;
  offer->varies          = observed->varies;
  plan->predictions      = out.count;
  if (offer->varies) {
    for (uint32_t i = 0; i < 2 * prefix && offer->count < prefix; ++i) {
      uint16_t port;
      ice->error = iceSampleBirthdayPort(gen, &port);
      if (ice->error) return;
      publish(&out, &offer->address, port, offer);
    }
  } else {
    offer->count = (uint8_t)prefix;
  }
  if (!offer->count) return;
  if (offer->count == prefix && limit > prefix) offer->extended_limit = (uint16_t)limit;
  plan->limit  = xRtcIceBirthdayLimit(offer);
  plan->varies = offer->varies;
  iceEmit(ice, &event);
}

xErrno iceQueuePortHint(Ice *ice, IceGeneration *gen, const xRtcIceCandidate *hint) {
  uint32_t limit = ice->prediction_limit;
  if (!limit || gen->stats.state != xRtcIceState_Checking) return xErrno_Ok;
  if (hint->address.family != 4 || memcmp(hint->related.ip, hint->address.ip, 4) ||
      !iceValidPrediction(&hint->related, hint->address.port))
    return xErrno_InvalidArg;
  if (!gen->hints) {
    gen->hints = calloc(1, sizeof(IcePortHints) + limit * sizeof(PortHint));
    if (!gen->hints) return xErrno_NoMemory;
  }
  IcePortHints *hints = gen->hints;
  if (hints->count >= limit) return xErrno_Ok;
  for (uint32_t i = 0; i < hints->count; ++i)
    if (hints->items[i].port == hint->address.port &&
        !memcmp(hints->items[i].base.ip, hint->address.ip, 4))
      return xErrno_Ok;
  hints->items[hints->count++] = (PortHint){.base = hint->related, .port = hint->address.port};
  return xErrno_Ok;
}

// Require a real server-reflexive candidate signaled under the same ufrag.
// One hint consumes at most one spare pair, even on a multihomed host.
void icePairPortHints(Ice *ice, IceGeneration *gen) {
  IcePortHints *hints = gen->hints;
  for (uint32_t i = 0; hints && i < hints->count && gen->stats.pairs < gen->max_pairs; ++i) {
    const PortHint *hint     = &hints->items[i];
    IceEndpoint    *endpoint = NULL;
    for (const IcePair *p = gen->pairs; p; p = p->next) {
      if (p->endpoint->closed || p->endpoint->turn ||
          p->remote.type != xRtcIceCandidateType_ServerReflexive ||
          !iceSameAddress(&p->remote.address, &hint->base))
        continue;
      if (!endpoint || p->endpoint->host.priority > endpoint->host.priority) endpoint = p->endpoint;
    }
    if (!endpoint) continue;
    xRtcAddress address = hint->base;
    address.port        = hint->port;
    xErrno err          = icePairPort(gen, endpoint, &address, i);
    if (err) {
      ice->error = err;
      break;
    }
  }
  free(hints);
  gen->hints = NULL;
  if (gen->birthday && !ice->error) icePlanBirthday(ice, gen);
}
