/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "ice_private.h"

#include <stdlib.h>

static xErrno enqueue(IceQueue *q, const uint8_t *data, size_t size) {
  IceData *entry = malloc(sizeof(*entry) + size);
  if (!entry) return xErrno_NoMemory;
  entry->next = NULL;
  entry->size = size;
  if (size) memcpy(entry->data, data, size);
  if (q->last)
    q->last->next = entry;
  else
    q->first = entry;
  q->last = entry;
  ++q->size;
  return xErrno_Ok;
}

static IceData *take(IceQueue *q) {
  IceData *entry = q->first;
  q->first       = entry->next;
  if (!q->first) q->last = NULL;
  --q->size;
  return entry;
}

void iceClearQueue(IceQueue *q) {
  while (q->first)
    free(take(q));
}

void iceWritable(Ice *ice) {
  IceGeneration *gen = iceActive(ice);
  if (!ice->write_waiter || !gen || !gen->selected ||
      ice->outgoing.size >= ice->config.queue_capacity)
    return;
  ice->write_waiter = false;
  iceEmit(ice,
          &(xRtcIceEvent){.kind = xRtcIceEventKind_Writable, .generation = gen->stats.generation});
}

xErrno iceAdvance(Ice *ice, uint64_t now) {
  if (!ice || now < ice->now || now == ICE_NEVER) return xErrno_InvalidArg;
  if (ice->pending.kind) return xErrno_Busy;
  if (!ice->current || ice->closed) return xErrno_InvalidState;
  if (ice->error) return ice->error;
  ice->now = now;
  // Expire the old path before a pending restart can fall back to it.
  if (ice->previous) iceCheckTimers(ice, ice->previous);
  iceCheckTimers(ice, ice->current);
  return ice->error;
}

xErrno xRtcIceHandleTimeout(xRtcIceTransport handle, uint64_t now) {
  return iceAdvance(handle, now);
}

xErrno xRtcIcePollTimeout(xRtcIceTransport handle, uint64_t *deadline) {
  Ice *ice = handle;
  if (!ice || !deadline) return xErrno_InvalidArg;
  if (ice->error) return ice->error;
  uint64_t next = iceNextDeadline(ice->current);
  iceEarlier(&next, iceNextDeadline(ice->previous));
  if (next == ICE_NEVER) return xErrno_Again;
  *deadline = next < ice->now ? ice->now : next;
  return xErrno_Ok;
}

xErrno xRtcIceHandleRead(xRtcIceTransport handle, uint64_t now, uint64_t generation,
                         uint32_t endpoint, const xRtcAddress *source, const uint8_t *data,
                         size_t size) {
  Ice *ice = handle;
  if ((!data && size) || !iceValidAddress(source)) return xErrno_InvalidArg;
  xErrno err = iceAdvance(ice, now);
  if (err) return err;
  IceGeneration *gen = iceGeneration(ice, generation);
  if (!gen) return xErrno_NotFound;
  IceEndpoint *ep = iceEndpoint(gen, endpoint);
  if (!ep) return xErrno_NotFound;
  if (!ep->stream && size > 65535) return xErrno_InvalidArg;
  if (ep->turn) {
    if (!iceSameAddress(source, &ep->server)) return xErrno_Ok;
    return iceRelayInput(ice, gen, ep, data, size);
  }
  return iceReceive(ice, gen, ep, source, data, size);
}

xErrno iceReceive(Ice *ice, IceGeneration *gen, IceEndpoint *ep, const xRtcAddress *source,
                  const uint8_t *data, size_t size) {
  if (ep->host.address.family != source->family) return xErrno_Ok;
  if (stunIsPacket(data, size)) {
    StunMessage msg;
    if (!rtcStunParse(&msg, data, size)) return xErrno_Ok;
    return iceReceiveStun(ice, gen, ep, source, &msg);
  }
  if (ep != gen->selected || !iceSameAddress(source, &gen->path.remote.address)) return xErrno_Ok;
  if (size > ice->config.max_receive_size) return xErrno_InvalidArg;
  if (ice->incoming.size >= ice->config.queue_capacity) return xErrno_Again;
  return enqueue(&ice->incoming, data, size);
}

xErrno xRtcIcePollRead(xRtcIceTransport handle, xRtcIceDatagram *out) {
  Ice *ice = handle;
  if (!ice || !out) return xErrno_InvalidArg;
  if (ice->pending.kind) return xErrno_Busy;
  if (!ice->incoming.first) return xErrno_Again;
  IceData *entry = take(&ice->incoming);
  *out           = (xRtcIceDatagram){.data = entry->data, .size = entry->size};
  return xErrno_Ok;
}

void xRtcIceDatagramRelease(xRtcIceDatagram *datagram) {
  if (!datagram || !datagram->data) return;
  free(xContainerOf(datagram->data, IceData, data));
  *datagram = (xRtcIceDatagram){0};
}

xErrno xRtcIceHandleWrite(xRtcIceTransport handle, uint64_t now, const uint8_t *data, size_t size) {
  Ice *ice = handle;
  if (!ice || (!data && size) || size > ice->config.max_datagram_size || stunIsPacket(data, size))
    return xErrno_InvalidArg;
  xErrno err = iceAdvance(ice, now);
  if (err) return err;
  IceGeneration *gen = iceActive(ice);
  if (gen->stats.state == xRtcIceState_Failed) return xErrno_InvalidState;
  if (!gen->selected || ice->outgoing.size >= ice->config.queue_capacity) {
    ice->write_waiter = true;
    return xErrno_Again;
  }
  if (size > gen->path.max_datagram_size) return xErrno_InvalidArg;
  return enqueue(&ice->outgoing, data, size);
}

xErrno xRtcIcePollWrite(xRtcIceTransport handle, uint64_t now, xRtcIceWrite *out) {
  Ice *ice = handle;
  if (!ice || !out) return xErrno_InvalidArg;
  if (ice->pending.kind) return xErrno_Busy;
  if (now < ice->now || now == ICE_NEVER) return xErrno_InvalidArg;
  // Advancing through a gathering or consent deadline can itself retire a
  // relay. Expose its final write on this poll even if no timer remains.
  xErrno err = ice->current ? iceAdvance(ice, now) : xErrno_Ok;
  if (err) return err;
  if (ice->retired) {
    ice->now       = now;
    xErrno release = icePollRelease(ice, out);
    if (release != xErrno_Again) return release;
  }
  if (!ice->current) return xErrno_Again;
  err = icePollRelay(ice, ice->current, out);
  if (err == xErrno_Again) err = icePollRelay(ice, ice->previous, out);
  if (err == xErrno_Again) err = icePollControl(ice, ice->current, out);
  if (err == xErrno_Again) err = icePollControl(ice, ice->previous, out);
  if (err == xErrno_Again) {
    IceGeneration *gen = iceActive(ice);
    if (!ice->outgoing.first || !gen->selected || gen->selected->blocked) return xErrno_Again;
    ice->pending.kind       = IceWriteData;
    ice->pending.endpoint   = gen->selected;
    ice->pending.generation = gen;
    out->data               = ice->outgoing.first->data;
    out->size               = ice->outgoing.first->size;
    out->destination        = gen->path.remote.address;
  } else if (err)
    return err;
  if (ice->pending.endpoint->turn && ice->pending.kind != IceWriteTurn) {
    err = iceWrapRelay(ice, out);
    if (err) return err;
  }
  out->endpoint   = ice->pending.endpoint->id;
  out->generation = ice->pending.generation->stats.generation;
  out->id         = ++ice->write_id;
  return xErrno_Ok;
}

xErrno xRtcIceHandleWriteResult(xRtcIceTransport handle, uint64_t now, uint64_t id, xErrno result) {
  Ice *ice = handle;
  if (!ice || now < ice->now || now == ICE_NEVER || result == xErrno_Pending)
    return xErrno_InvalidArg;
  if (!ice->pending.kind || id != ice->write_id) return xErrno_NotFound;
  ice->now = now;
  if (ice->pending.endpoint->turn) {
    // A blocked encapsulated payload remains owned by ICE. Discard its
    // transient envelope and regenerate it only once the socket is writable.
    xErrno outer = result;
    if (result == xErrno_Again && ice->pending.kind != IceWriteTurn &&
        ice->pending.kind != IceWriteRelease)
      outer = xErrno_Cancelled;
    xErrno err =
      xRtcTurnHandleWriteResult(ice->pending.endpoint->turn, now, ice->pending.turn_id, outer);
    if (ice->pending.kind == IceWriteRelease) {
      ice->pending.kind = IceWriteNone;
      if (result == xErrno_Again && !err)
        ice->pending.endpoint->blocked = true;
      else
        iceFinishRelease(ice);
      return err;
    }
    if (err) {
      ice->pending.kind = IceWriteNone;
      return err;
    }
  }
  if (result == xErrno_Again)
    ice->pending.endpoint->blocked = true;
  else if (ice->pending.kind == IceWriteData) {
    free(take(&ice->outgoing));
    iceWritable(ice);
  } else {
    iceControlResult(ice, &ice->pending, result);
  }
  ice->pending.kind = IceWriteNone;
  return iceAdvance(ice, now);
}
