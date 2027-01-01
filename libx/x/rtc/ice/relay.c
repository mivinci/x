/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "ice_private.h"

#include <stdlib.h>

// Each relay owns a dedicated host transport. The TURN protocol sees the
// server address; the checklist and selected path see the inner peer.
static xErrno relayEvents(Ice *ice, IceGeneration *gen, IceEndpoint *ep) {
  xRtcTurnEvent event;
  while (xRtcTurnPollEvent(ep->turn, &event) == xErrno_Ok) {
    if (event.state == xRtcTurnState_Allocated) {
      iceActivateRelay(ice, gen, ep, &event);
    } else if (event.state == xRtcTurnState_Failed || event.state == xRtcTurnState_Closed) {
      iceReleaseEndpoint(ice, ep);
      iceGatherProgress(ice, gen);
      if (gen->selected == ep) return event.error ? event.error : xErrno_SysError;
      break;
    }
  }
  return ice->error;
}

xErrno iceRelayTick(Ice *ice, IceGeneration *gen) {
  for (IceEndpoint *ep = gen->endpoints; ep; ep = ep->next) {
    if (!ep->turn) continue;
    uint64_t next;
    if (xRtcTurnPollTimeout(ep->turn, &next) == xErrno_Ok && next <= ice->now) {
      xErrno err = xRtcTurnHandleTimeout(ep->turn, ice->now);
      if (err) return err;
    }
    xErrno err = relayEvents(ice, gen, ep);
    if (err) return err;
  }
  if (gen->selected) {
    IceEndpoint *ep = gen->selected;
    if (ep->turn &&
        xRtcTurnPermissionReady(ep->turn, ice->now, &gen->path.remote.address) != xErrno_Ok) {
      xErrno err = xRtcTurnHandlePermission(ep->turn, ice->now, &gen->path.remote.address);
      if (err && err != xErrno_Again) return err;
    }
    return xErrno_Ok;
  }
  if (ice->config.policy == xRtcIcePolicy_RelayOnly && gen->stats.gathering_done &&
      !gen->stats.local_candidates)
    return xErrno_NotFound;
  for (IcePair *pair = gen->pairs; pair; pair = pair->next) {
    if (!pair->endpoint->turn || pair->failed) continue;
    xRtcTurn turn = pair->endpoint->turn;
    if (!pair->waiting_permission &&
        xRtcTurnPermissionReady(turn, ice->now, &pair->remote.address) == xErrno_Ok)
      continue;
    xErrno err               = xRtcTurnHandlePermission(turn, ice->now, &pair->remote.address);
    pair->waiting_permission = err == xErrno_Again;
    if (err && !pair->waiting_permission) {
      if (pair->tx.sends) --gen->stats.in_progress;
      pair->tx     = (IceTransaction){0};
      pair->failed = true;
    }
  }
  return xErrno_Ok;
}

xErrno iceRelayInput(Ice *ice, IceGeneration *gen, IceEndpoint *ep, const uint8_t *data,
                     size_t size) {
  xErrno err = xRtcTurnHandleRead(ep->turn, ice->now, data, size);
  if (err) return err;
  uint32_t refreshes = xRtcTurnRefreshes(ep->turn);
  gen->stats.turn_refreshes += refreshes - ep->refreshes;
  ep->refreshes = refreshes;
  err           = relayEvents(ice, gen, ep);
  if (err) {
    iceFail(ice, gen, err);
    return ice->error;
  }
  if (!ep->turn) return xErrno_Ok;
  xRtcTurnRead packet;
  uint64_t     generation = gen->stats.generation;
  while (xRtcTurnPollRead(ep->turn, &packet) == xErrno_Ok) {
    err = iceReceive(ice, gen, ep, &packet.peer, packet.data, packet.size);
    // A consent failure may have pruned the endpoint or the whole generation.
    if (err || !iceGeneration(ice, generation) || gen->stats.state == xRtcIceState_Failed ||
        ep->closed)
      return err;
  }
  return xErrno_Ok;
}

static xErrno relayWrite(Ice *ice, IceEndpoint *ep, xRtcIceWrite *out) {
  xRtcTurnWrite packet;
  xErrno        err = xRtcTurnPollWrite(ep->turn, ice->now, &packet);
  if (err) return err;
  ice->pending.turn_id  = packet.id;
  ice->pending.endpoint = ep;
  out->destination      = packet.destination;
  out->data             = packet.data;
  out->size             = packet.size;
  return xErrno_Ok;
}

xErrno icePollRelay(Ice *ice, IceGeneration *gen, xRtcIceWrite *out) {
  if (!gen || !gen->relay_count || gen->stats.state == xRtcIceState_Failed) return xErrno_Again;
  for (IceEndpoint *ep = gen->endpoints; ep; ep = ep->next) {
    if (!ep->turn || ep->blocked) continue;
    xErrno err = relayWrite(ice, ep, out);
    if (err == xErrno_Again) continue;
    if (err) return err;
    ice->pending.kind       = IceWriteTurn;
    ice->pending.generation = gen;
    return xErrno_Ok;
  }
  return xErrno_Again;
}

xErrno iceWrapRelay(Ice *ice, xRtcIceWrite *out) {
  IceEndpoint *ep = ice->pending.endpoint;
  // All TURN maintenance frames are drained before preparing the inner
  // write, so this datagram is the only outstanding application frame.
  xErrno err = xRtcTurnHandleWrite(ep->turn, ice->now, &out->destination, out->data, out->size);
  if (!err) err = relayWrite(ice, ep, out);
  if (err) ice->pending.kind = IceWriteNone;
  return err;
}

void iceFinishRelease(Ice *ice) {
  IceEndpoint *ep = ice->retired;
  ice->retired    = ep->next;
  iceReleaseEndpoint(ice, ep);
  free(ep);
}

xErrno icePollRelease(Ice *ice, xRtcIceWrite *out) {
  while (ice->retired) {
    IceEndpoint **slot = &ice->retired;
    while (*slot && (*slot)->blocked)
      slot = &(*slot)->next;
    if (!*slot) return xErrno_Again;
    // Keep the borrowed release at the head until its result arrives.
    IceEndpoint *ep = *slot;
    *slot           = ep->next;
    ep->next        = ice->retired;
    ice->retired    = ep;
    xErrno err      = relayWrite(ice, ep, out);
    if (err) {
      iceFinishRelease(ice);
      if (err != xErrno_Again) return err;
      continue;
    }
    ice->pending.kind = IceWriteRelease;
    out->id           = ++ice->write_id;
    out->generation   = ep->release->generation;
    out->endpoint     = ep->id;
    return xErrno_Ok;
  }
  return xErrno_Again;
}
