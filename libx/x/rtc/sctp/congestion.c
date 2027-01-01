/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sctp_internal.h"

#include <stdlib.h>
#include <string.h>

static uint32_t sctpBoundRto(const Sctp *a, uint32_t rto) {
  if (rto < XRTC_SCTP_RTO_MIN_MS) rto = XRTC_SCTP_RTO_MIN_MS;
  if (rto > a->config.max_retransmit_rto_ms) rto = a->config.max_retransmit_rto_ms;
  return rto;
}

void sctpPathReset(Sctp *a) {
  size_t mtu       = a->stats.mtu;
  size_t initial   = 2 * mtu > 4380 ? 2 * mtu : 4380;
  a->stats.cwnd    = 4 * mtu < initial ? 4 * mtu : initial;
  a->ssthresh      = a->peer_window;
  a->partial_acked = 0;
  a->recovering    = false;
  a->rto           = sctpBoundRto(a, XRTC_SCTP_RTO_INITIAL_MS);
  a->srtt = a->rttvar = 0;
  a->errors           = 0;
}

void sctpSample(Sctp *a, uint64_t sent) {
  uint64_t ms     = (a->now - sent) / XRTC_SCTP_MS;
  uint32_t sample = ms > XRTC_SCTP_RTO_MAX_MS ? XRTC_SCTP_RTO_MAX_MS : (uint32_t)ms;
  if (!sample) sample = 1;
  if (!a->srtt) {
    a->srtt   = sample;
    a->rttvar = sample / 2;
  } else {
    uint32_t diff = sample > a->srtt ? sample - a->srtt : a->srtt - sample;
    a->rttvar     = (3 * a->rttvar + diff) / 4;
    a->srtt       = (7 * a->srtt + sample) / 8;
  }
  if (!a->rttvar) a->rttvar = 1;
  a->rto = sctpBoundRto(a, a->srtt + 4 * a->rttvar);
}

uint32_t sctpBackoff(const Sctp *a, unsigned retry) {
  uint32_t rto = a->rto;
  while (retry && rto < a->config.max_retransmit_rto_ms) {
    rto *= 2;
    --retry;
  }
  return sctpBoundRto(a, rto);
}

void sctpLoss(Sctp *a, bool fast) {
  if (fast && a->recovering) return;
  a->ssthresh = a->stats.cwnd / 2;
  if (a->ssthresh < 4 * a->stats.mtu) a->ssthresh = 4 * a->stats.mtu;
  a->stats.cwnd    = fast ? a->ssthresh : a->stats.mtu;
  a->partial_acked = 0;
  a->recovering    = fast;
  a->recovery_tsn  = a->next_tsn - 1;
  if (!fast) a->rto = sctpBackoff(a, 1);
}

void sctpGrow(Sctp *a, size_t bytes, size_t before) {
  size_t window = a->stats.cwnd;
  if (a->recovering || before < window || window > UINT32_MAX - a->stats.mtu) return;
  if (window <= a->ssthresh) {
    a->stats.cwnd += bytes < a->stats.mtu ? bytes : a->stats.mtu;
  } else {
    a->partial_acked += bytes;
    if (a->partial_acked >= window) {
      a->partial_acked -= window;
      a->stats.cwnd += a->stats.mtu;
    }
  }
}

xErrno xRtcSctpUpdateMtu(xRtcSctp handle, uint64_t now, size_t mtu) {
  Sctp *a = handle;
  if (mtu < XRTC_SCTP_MIN_MTU || mtu > UINT16_MAX || sctpTime(a, now)) return xErrno_InvalidArg;
  if (a->stats.state == xRtcSctpState_Closed || a->stats.state == xRtcSctpState_Failed)
    return xErrno_InvalidState;
  size_t payload = (mtu & ~(size_t)3) - 28;
  for (SctpTx *t = a->tx; t; t = t->next)
    if (t->message && t->size > payload) return xErrno_Again;
  for (SctpMessage *m = a->messages; m; m = m->next)
    if (m->size - m->offset > (a->config.max_fragments - m->fragments) * payload)
      return xErrno_Again;
  if (a->echo_size && 16 + xRtcSctpPad4(a->echo_size) > mtu) return xErrno_Again;
  for (SctpReply *r = a->replies; r; r = r->next)
    if (16 + xRtcSctpPad4(r->size) > mtu) return xErrno_Again;
  if (mtu > a->stats.mtu) {
    uint8_t *data = realloc(a->out.data, mtu);
    if (!data) return xErrno_NoMemory;
    a->out.data = data;
  }
  sctpInvalidate(a);
  a->stats.mtu = mtu;
  sctpPathReset(a);
  sctpArmT3(a, true);
  ++a->probe_id;
  a->probe          = true;
  a->probe_due      = XRTC_SCTP_NEVER;
  a->probe_attempts = 0;
  return xErrno_Ok;
}

/* Probe only within the DTLS payload budget. A PAD chunk grows the request
 * to the largest aligned packet while keeping the response small. */
xErrno sctpProbeBuild(Sctp *a, XRtcSctpPacketWriter *w) {
  uint8_t info[16];
  xRtcSctpPut16(info, 1);
  xRtcSctpPut16(info + 2, sizeof(info));
  xRtcSctpPut32(info + 4, a->local.initiate_tag);
  xRtcSctpPut32(info + 8, a->probe_id);
  xRtcSctpPut32(info + 12, (uint32_t)a->stats.mtu);
  xErrno err = xRtcSctpPacketChunk(w, XRTC_SCTP_CHUNK_HEARTBEAT, 0, info, sizeof(info));
  if (err) return err;
  size_t   padding = (a->stats.mtu & ~(size_t)3) - w->size - 4;
  uint8_t *body    = sctpReserve(w, XRTC_SCTP_CHUNK_PAD, 0, padding);
  if (!body) return xErrno_NoMemory;
  memset(body, 0, padding);
  return xErrno_Ok;
}

void sctpHeartbeat(Sctp *a, const XRtcSctpChunk *chunk) {
  const uint8_t *info = chunk->value;
  if (chunk->value_size < 4 || xRtcSctpGet16(info) != 1) return;
  uint16_t length = xRtcSctpGet16(info + 2);
  if (length < 4 || length > chunk->value_size) return;
  if (chunk->type == XRTC_SCTP_CHUNK_HEARTBEAT) {
    sctpReply(a, XRTC_SCTP_CHUNK_HEARTBEAT_ACK, info, length);
  } else if (a->probe && a->probe_attempts && length == 16 &&
             xRtcSctpGet32(info + 4) == a->local.initiate_tag &&
             xRtcSctpGet32(info + 8) == a->probe_id && xRtcSctpGet32(info + 12) == a->stats.mtu) {
    if (a->out.size && a->out.type == XRTC_SCTP_CHUNK_HEARTBEAT) sctpInvalidate(a);
    a->probe     = false;
    a->probe_due = XRTC_SCTP_NEVER;
    if (sctpRoom(a))
      sctpEvent(
        a, (xRtcSctpEvent){.kind = xRtcSctpEventKind_MtuProbe, .value = (uint32_t)a->stats.mtu});
  }
}
