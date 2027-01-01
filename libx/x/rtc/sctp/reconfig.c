/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sctp_internal.h"

#include <stdlib.h>

static void sctpBeginReset(Sctp *a, SctpStream *s, uint32_t response) {
  s->resetting  = true;
  s->request    = a->next_request++;
  s->response   = response;
  s->attempts   = 0;
  s->due        = XRTC_SCTP_NEVER;
  s->reset_next = NULL;
  if (a->reset_tail)
    a->reset_tail->reset_next = s;
  else
    a->resets = s;
  a->reset_tail = s;
  ++a->reset_count;
}

xErrno xRtcSctpResetStream(xRtcSctp handle, uint64_t now, uint16_t id, uint32_t *request_id) {
  Sctp *a = handle;
  if (!request_id || sctpTime(a, now)) return xErrno_InvalidArg;
  if (a->stats.state != xRtcSctpState_Established) return xErrno_InvalidState;
  if (!a->peer.reconfig) return xErrno_NotSupported;
  if (id >= a->stats.outbound_streams || id >= a->stats.inbound_streams) return xErrno_InvalidArg;
  SctpStream *s = sctpStream(a, id);
  if (!s) return xErrno_NoMemory;
  if (!s->resetting) {
    if (a->reset_count >= a->config.queue_capacity || !sctpRoom(a)) return xErrno_Again;
    sctpBeginReset(a, s, a->expected_request - 1);
  }
  *request_id = s->request;
  return xErrno_Ok;
}

SctpStream *sctpNextReset(Sctp *a) {
  for (SctpStream *s = a->resets; s; s = s->reset_next)
    if (!s->outgoing_done) return s;
  return NULL;
}

xErrno sctpResetBuild(Sctp *a, XRtcSctpPacketWriter *w) {
  SctpStream *s = a->out.reset;
  if (!s->attempts) s->last_tsn = a->next_tsn - 1;
  uint8_t body[18];
  xRtcSctpPut16(body, XRTC_SCTP_PARAM_OUT_RESET);
  xRtcSctpPut16(body + 2, sizeof(body));
  xRtcSctpPut32(body + 4, s->request);
  xRtcSctpPut32(body + 8, s->response);
  xRtcSctpPut32(body + 12, s->last_tsn);
  xRtcSctpPut16(body + 16, s->id);
  return xRtcSctpPacketChunk(w, XRTC_SCTP_CHUNK_RECONFIG, 0, body, sizeof(body));
}

static void sctpRespond(Sctp *a, uint32_t request, uint32_t result) {
  uint8_t body[12];
  xRtcSctpPut16(body, XRTC_SCTP_PARAM_RECONFIG_RESPONSE);
  xRtcSctpPut16(body + 2, sizeof(body));
  xRtcSctpPut32(body + 4, request);
  xRtcSctpPut32(body + 8, result);
  sctpReply(a, XRTC_SCTP_CHUNK_RECONFIG, body, sizeof(body));
}

static void sctpRememberReset(Sctp *a, uint32_t result) {
  /* RFC 6525, section 5.2. Keep the last two replies across stream reuse. */
  a->results[1] = a->results[0];
  a->results[0] = result;
  if (a->history < 2) ++a->history;
  sctpRespond(a, a->expected_request++, result);
}

static void sctpComplete(Sctp *a) {
  SctpStream **link = &a->resets;
  a->reset_tail     = NULL;
  while (*link) {
    SctpStream *s = *link;
    if (!s->incoming_done || !s->outgoing_done) {
      a->reset_tail = s;
      link          = &s->reset_next;
      continue;
    }
    *link = s->reset_next;
    --a->reset_count;
    s->resetting = s->incoming_done = s->outgoing_done = s->opened = false;
    s->tx_ssn = s->rx_ssn = 0;
    sctpEvent(a, (xRtcSctpEvent){.kind              = xRtcSctpEventKind_StreamReset,
                                 .stream            = s->id,
                                 .stream_generation = s->generation,
                                 .reason            = XRTC_SCTP_RESET_SUCCESS_PERFORMED});
    ++s->generation;
    sctpDeliver(a);
  }
}

static bool sctpResetReady(Sctp *a) {
  if (sctpAfter(a->peer_last_tsn, a->received)) return false;
  size_t slots = 0;
  for (size_t i = 0; i < a->peer_count; ++i) {
    SctpStream *s = sctpStream(a, a->peer_streams[i]);
    if (!s || s->incoming_done) return false;
    if (!s->resetting) ++slots;
    for (SctpReady *item = a->ready; item; item = item->next)
      if (item->read.stream == s->id) return false;
    for (SctpRx *r = a->fragments; r; r = r->next)
      if (r->stream == s && !sctpAfter(r->tsn, a->peer_last_tsn)) return false;
  }
  return a->reset_count + slots <= 2U * a->config.queue_capacity &&
         a->event_count + a->send_count + a->reset_count + slots + 2 < a->event_capacity;
}

void sctpResetProgress(Sctp *a) {
  if (!a->peer_pending || !sctpResetReady(a)) return;
  for (size_t i = 0; i < a->peer_count; ++i) {
    SctpStream *s = sctpStream(a, a->peer_streams[i]);
    if (!s->resetting) sctpBeginReset(a, s, a->expected_request);
    if (!a->peer_incoming) s->incoming_done = true;
  }
  a->peer_pending = false;
  free(a->peer_streams);
  a->peer_streams = NULL;
  a->peer_count   = 0;
  sctpRememberReset(a, XRTC_SCTP_RESET_SUCCESS_PERFORMED);
  sctpComplete(a);
}

static void sctpRequest(Sctp *a, const uint8_t *value, size_t size, bool incoming) {
  size_t header = incoming ? 4 : 12;
  if (size < header || (size & 1U)) return;
  uint32_t request = xRtcSctpGet32(value);
  uint32_t age     = a->expected_request - request;
  if (age) {
    sctpRespond(a, request, age <= a->history ? a->results[age - 1] : XRTC_SCTP_RESET_BAD_SEQUENCE);
    return;
  }
  if (a->peer_pending) {
    sctpRespond(a, request, XRTC_SCTP_RESET_IN_PROGRESS);
    return;
  }
  size_t count = (size - header) / 2;
  if (count > a->config.queue_capacity) {
    sctpRememberReset(a, XRTC_SCTP_RESET_DENIED);
    return;
  }
  uint16_t *ids = malloc(a->config.queue_capacity * sizeof(*ids));
  if (!ids) return;
  if (!count) {
    for (size_t i = 0; i < 256; ++i) {
      for (SctpStream *s = a->streams[i]; s; s = s->next) {
        if (!s->opened && !s->resetting) continue;
        if (count == a->config.queue_capacity) {
          free(ids);
          sctpRememberReset(a, XRTC_SCTP_RESET_DENIED);
          return;
        }
        ids[count++] = s->id;
      }
    }
  } else {
    for (size_t i = 0; i < count; ++i) {
      ids[i] = xRtcSctpGet16(value + header + 2 * i);
      if (ids[i] >= a->stats.inbound_streams || ids[i] >= a->stats.outbound_streams) {
        free(ids);
        sctpRememberReset(a, XRTC_SCTP_RESET_DENIED);
        return;
      }
    }
  }
  a->peer_streams  = ids;
  a->peer_count    = count;
  a->peer_pending  = true;
  a->peer_incoming = incoming;
  a->peer_last_tsn = incoming ? a->received : xRtcSctpGet32(value + 8);
  sctpResetProgress(a);
  if (a->peer_pending) sctpRespond(a, request, XRTC_SCTP_RESET_IN_PROGRESS);
}

static void sctpResponse(Sctp *a, const uint8_t *value, size_t size) {
  if (size != 8 && size != 16) return;
  SctpStream *s = sctpNextReset(a);
  if (!s || !s->attempts || xRtcSctpGet32(value) != s->request) return;
  uint32_t result = xRtcSctpGet32(value + 4);
  if (result == XRTC_SCTP_RESET_IN_PROGRESS || result == XRTC_SCTP_RESET_BUSY) {
    s->due = sctpDue(a, a->rto);
    return;
  }
  if (result != XRTC_SCTP_RESET_SUCCESS_PERFORMED && result != XRTC_SCTP_RESET_SUCCESS_NOP) {
    sctpFinish(a, xErrno_NotSupported, result);
    return;
  }
  if (a->out.reset == s) sctpInvalidate(a);
  s->outgoing_done = true;
  s->due           = XRTC_SCTP_NEVER;
  sctpComplete(a);
}

void sctpReconfig(Sctp *a, const XRtcSctpChunk *chunk) {
  size_t offset = 0;
  for (int i = 0; i < 2 && offset < chunk->value_size && sctpLive(a); ++i) {
    uint16_t       type;
    const uint8_t *value;
    size_t         size;
    if (sctpParamNext(chunk->value, chunk->value_size, &offset, &type, &value, &size)) break;
    if (type == XRTC_SCTP_PARAM_RECONFIG_RESPONSE)
      sctpResponse(a, value, size);
    else if (type == XRTC_SCTP_PARAM_OUT_RESET || type == XRTC_SCTP_PARAM_IN_RESET)
      sctpRequest(a, value, size, type == XRTC_SCTP_PARAM_IN_RESET);
  }
}

void sctpResetTimeout(Sctp *a) {
  SctpStream *s = sctpNextReset(a);
  if (!s || s->due == XRTC_SCTP_NEVER || s->due > a->now) return;
  ++a->stats.timeouts;
  s->due = XRTC_SCTP_NEVER;
  if (s->attempts > XRTC_SCTP_MAX_RETRIES) sctpFinish(a, xErrno_Timeout, s->request);
}
