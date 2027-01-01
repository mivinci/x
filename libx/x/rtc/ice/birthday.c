/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "ice_private.h"

#include <string.h>

// Keep at most four checks ahead of the wire (200 ms at the ICE pacing rate).
#define ICE_BIRTHDAY_BATCH 4

xErrno xRtcIceSetBirthdayLimit(xRtcIceTransport handle, uint32_t limit) {
  Ice *ice = handle;
  if (!ice || limit > XRTC_ICE_BIRTHDAY_MAX ||
      (limit && ice->config.policy == xRtcIcePolicy_RelayOnly))
    return xErrno_InvalidArg;
  if (ice->pending.kind) return xErrno_Busy;
  if (ice->closed || ice->generation_id) return xErrno_InvalidState;
  ice->birthday_limit = limit;
  return xErrno_Ok;
}

// The inline proposal and subsequent batches use the same distribution.
// Reject the low 1024 values of a uniform 16-bit draw to avoid modulo bias.
xErrno iceSampleBirthdayPort(IceGeneration *gen, uint16_t *port) {
  IcePortSampler *sampler = &gen->birthday->sampler;
  do {
    if (!sampler->offset) {
      xErrno err = iceRandom(gen, sampler->bytes, sizeof(sampler->bytes));
      if (err) return err;
    }
    *port           = stunGet16(sampler->bytes + sampler->offset);
    sampler->offset = (sampler->offset + 2) % sizeof(sampler->bytes);
  } while (*port < XRTC_ICE_HINT_PORT_MIN);
  return xErrno_Ok;
}

xErrno iceQueueBirthday(IceGeneration *gen, const xRtcIceBirthday *offer) {
  IceBirthday *plan = gen->birthday;
  if (!plan || gen->stats.remote_done || gen->stats.state != xRtcIceState_Checking)
    return xErrno_Ok;
  if (!iceValidBirthday(offer)) return xErrno_InvalidArg;
  const xRtcIceBirthday *previous = &plan->remote;
  if (previous->count) {
    // A replay is harmless. A second proposal cannot replace the first one.
    if (!iceSameAddress(&previous->address, &offer->address) || previous->varies != offer->varies ||
        previous->count != offer->count || previous->extended_limit != offer->extended_limit ||
        memcmp(previous->ports, offer->ports, offer->count * sizeof(uint16_t)))
      return xErrno_InvalidArg;
    return xErrno_Ok;
  }
  plan->remote = *offer;
  return xErrno_Ok;
}

// Resolve the proposal against a real signaled mapping. Keep the address in
// the sealed candidate array since a triggered check may recycle a pair.
static const xRtcIceCandidate *remoteMapping(const IceGeneration *gen, const IceBirthday *plan) {
  for (size_t i = 0; i < gen->stats.remote_candidates; ++i) {
    const xRtcIceCandidate *candidate = &gen->candidates[i];
    if (candidate->type == xRtcIceCandidateType_ServerReflexive &&
        iceSameAddress(&candidate->address, &plan->remote.address))
      return candidate;
  }
  return NULL;
}

// Both end markers have arrived. Negotiate once, but leave the current
// checklist and the host's sockets alone until the earlier checks have run.
void icePlanBirthday(Ice *ice, IceGeneration *gen) {
  IceBirthday *plan = gen->birthday;
  if (!plan->limit || !plan->remote.count || plan->varies == plan->remote.varies ||
      gen->stats.state != xRtcIceState_Checking || plan->base->closed)
    return;
  plan->target = remoteMapping(gen, plan);
  if (!plan->target) return;

  uint32_t remote = xRtcIceBirthdayLimit(&plan->remote);
  uint32_t room   = iceBirthdayRoom(ice, gen);
  if (plan->limit > remote) plan->limit = remote;
  if (plan->limit > room) plan->limit = room;
  if (!plan->limit) return;
  if (!ice->config.max_pairs) gen->max_pairs = ICE_DEFAULT_PAIRS + plan->limit;

  // Give the stable peer time to try our predictions and receive a reply
  // before allocating any additional sockets on the varying side.
  uint64_t delay = ICE_PACING;
  if (plan->varies && plan->predictions) delay = plan->predictions * ICE_PACING + ICE_INITIAL_RTO;
  plan->due = iceAfter(ice->now, delay);
}

// Reserve pacing slots only for work that can start before the deadline.
// A late wakeup starts a fresh window, even if every write fails immediately.
static uint32_t beginBatch(const Ice *ice, IceGeneration *gen) {
  IceBirthday *plan  = gen->birthday;
  uint32_t     count = plan->limit - plan->issued;
  if (count > ICE_BIRTHDAY_BATCH) count = ICE_BIRTHDAY_BATCH;
  uint32_t room = gen->max_pairs - gen->stats.pairs;
  if (count > room) count = room;
  uint64_t first = ice->now > gen->next_check ? ice->now : gen->next_check;
  if (!count || first >= gen->check_deadline) {
    plan->due = ICE_NEVER;
    return 0;
  }
  uint64_t slots = 1 + (gen->check_deadline - first - 1) / ICE_PACING;
  if (count > slots) count = (uint32_t)slots;
  plan->due = iceAfter(first, count * ICE_PACING);
  return count;
}

// Keep the sampler and proposal cursor across batches. The checklist
// deduplicates against predictions as well as previous batches.
static xErrno pairBirthdayPorts(IceGeneration *gen, IceBirthday *plan, uint32_t count) {
  xRtcAddress address  = plan->target->address;
  uint32_t    attempts = plan->limit <= plan->remote.count ? plan->limit : 2 * plan->limit;
  uint32_t    before   = gen->stats.pairs;
  while (plan->cursor < attempts && gen->stats.pairs < before + count) {
    uint32_t i = plan->cursor++;
    if (i < plan->remote.count) {
      address.port = plan->remote.ports[i];
    } else {
      xErrno err = iceSampleBirthdayPort(gen, &address.port);
      if (err) return err;
      if (address.port == plan->target->address.port) continue;
    }
    xErrno err = icePairPort(gen, plan->base, &address, XRTC_ICE_PREDICTED_PORTS_MAX + i);
    if (err) return err;
  }
  plan->issued += gen->stats.pairs - before;
  if (plan->cursor >= attempts) plan->due = ICE_NEVER;
  return xErrno_Ok;
}

void iceAdvanceBirthday(Ice *ice, IceGeneration *gen) {
  IceBirthday *plan = gen->birthday;
  if (plan->varies) {
    // Recheck capacity at PollEvent, after draining any earlier events.
    plan->bind_pending = true;
    return;
  }
  uint32_t count = beginBatch(ice, gen);
  if (count) ice->error = pairBirthdayPorts(gen, plan, count);
}

xErrno icePollBirthday(Ice *ice, xRtcIceEvent *out) {
  IceGeneration *gen  = ice->current;
  IceBirthday   *plan = gen ? gen->birthday : NULL;
  if (!plan || !plan->bind_pending || gen->stats.state != xRtcIceState_Checking ||
      plan->base->closed || plan->base->blocked)
    return xErrno_Again;
  plan->bind_pending = false;
  plan->unbound      = beginBatch(ice, gen);
  if (!plan->unbound) return xErrno_Again;
  plan->issued += plan->unbound;
  *out = (xRtcIceEvent){.kind       = xRtcIceEventKind_BindBirthday,
                        .generation = gen->stats.generation,
                        .endpoint   = plan->base->id,
                        .bind_count = plan->unbound};
  return xErrno_Ok;
}
