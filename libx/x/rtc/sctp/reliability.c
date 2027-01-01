/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sctp_internal.h"

#include <stdlib.h>

void sctpAbandon(Sctp *a, SctpMessage *m) {
  if (a->out.tx && a->out.tx->message == m) sctpInvalidate(a);
  if (m->offset && m->offset < m->size) {
    /* The transmitted prefix may already be cumulatively acknowledged.
     * Assign its unsent tail a TSN so the receiver can discard the partial
     * message even when there is no outstanding gap left to forward. */
    SctpTx *tail = calloc(1, sizeof(*tail));
    if (!tail) {
      sctpFinish(a, xErrno_NoMemory, XRTC_SCTP_CHUNK_FORWARD_TSN);
      return;
    }
    tail->tsn    = a->next_tsn++;
    tail->stream = m->stream->id;
    tail->ssn    = m->ssn;
    tail->flags  = m->ordered ? 0 : XRTC_SCTP_DATA_UNORDERED;
    if (a->tx_tail)
      a->tx_tail->next = tail;
    else
      a->tx = tail;
    a->tx_tail = tail;
  }
  for (SctpTx *t = a->tx; t; t = t->next) {
    if (t->message != m) continue;
    if (!t->gap) a->flight -= t->size;
    t->message    = NULL;
    t->retransmit = false;
  }
  sctpRelease(a, m);
  sctpArmT3(a, false);
}

void sctpExpire(Sctp *a) {
  SctpMessage *m = a->messages;
  while (m && sctpLive(a)) {
    SctpMessage *next = m->next;
    if (m->deadline != XRTC_SCTP_NEVER && a->now >= m->deadline) sctpAbandon(a, m);
    m = next;
  }
}

xErrno sctpForwardBuild(Sctp *a, XRtcSctpPacketWriter *w) {
  uint16_t ids[XRTC_SCTP_MAX_GAP_BLOCKS];
  uint16_t ssns[XRTC_SCTP_MAX_GAP_BLOCKS];
  size_t   count      = 0;
  uint32_t cumulative = a->cumulative_ack;
  /* Stop at the first reliable TSN. A gap ACK can still be revoked. */
  for (SctpTx *t = a->tx; t && !t->message; t = t->next) {
    if (!(t->flags & XRTC_SCTP_DATA_UNORDERED)) {
      size_t i = 0;
      while (i < count && ids[i] != t->stream)
        ++i;
      if (i == count) {
        if (count == XRTC_SCTP_MAX_GAP_BLOCKS || 24 + count * 4 > a->stats.mtu) break;
        ids[count++] = t->stream;
      }
      ssns[i] = t->ssn;
    }
    cumulative = t->tsn;
  }
  return xRtcSctpForwardTsnWrite(w, cumulative, ids, ssns, count);
}
