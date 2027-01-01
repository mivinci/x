/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sctp_internal.h"

#include <stdlib.h>

static SctpTx *sctpOldest(const Sctp *a) {
  for (SctpTx *t = a->tx; t; t = t->next)
    if (t->message && !t->gap) return t;
  return NULL;
}

static bool windowProbe(const Sctp *a, const SctpTx *t) {
  return t && t->size == a->flight && t->size > a->peer_window;
}

void sctpArmT3(Sctp *a, bool restart) {
  SctpTx *first = sctpOldest(a);
  if (!first || first->retransmit)
    a->t3 = XRTC_SCTP_NEVER;
  else if (restart || a->t3 == XRTC_SCTP_NEVER)
    a->t3 = sctpDue(a, windowProbe(a, first) ? sctpBackoff(a, first->retries) : a->rto);
}

static void sctpMark(Sctp *a, SctpTx *t, bool fast) {
  SctpMessage *m = t->message;
  if (m->policy == xRtcSctpReliability_MaxRetransmits && t->retries >= m->limit) {
    sctpAbandon(a, m);
    return;
  }
  t->fast       = fast;
  t->retransmit = true;
}

void sctpT3(Sctp *a) {
  a->t3     = XRTC_SCTP_NEVER;
  SctpTx *t = sctpOldest(a);
  if (!t) return;
  ++a->stats.timeouts;
  if (++a->errors > XRTC_SCTP_MAX_RETRIES) {
    sctpFinish(a, xErrno_Timeout, XRTC_SCTP_CHUNK_DATA);
    return;
  }
  if (!windowProbe(a, t)) sctpLoss(a, false);
  sctpMark(a, t, false);
}

static size_t sctpCumulative(Sctp *a, uint32_t cumulative) {
  size_t bytes   = 0;
  bool   sampled = false;
  while (a->tx && !sctpAfter(a->tx->tsn, cumulative)) {
    SctpTx *t = a->tx;
    a->tx     = t->next;
    if (a->out.tx == t) sctpInvalidate(a);
    SctpMessage *m = t->message;
    if (m) {
      if (!t->gap) {
        if (!sampled && !t->retries && !t->retransmit) {
          sctpSample(a, t->sent);
          sampled = true;
        }
        bytes += t->size;
        a->flight -= t->size;
      }
      if (!--m->outstanding && m->offset == m->size) sctpRelease(a, m);
    }
    free(t);
  }
  if (!a->tx) a->tx_tail = NULL;
  a->cumulative_ack = cumulative;
  if (a->out.size && a->out.type == XRTC_SCTP_CHUNK_FORWARD_TSN) sctpInvalidate(a);
  a->forward_due      = XRTC_SCTP_NEVER;
  a->forward_attempts = 0;
  if (a->recovering && !sctpAfter(a->recovery_tsn, cumulative)) a->recovering = false;
  return bytes;
}

static uint32_t sctpGaps(Sctp *a, const XRtcSctpSack *sack, size_t *bytes) {
  size_t   i       = 0;
  uint32_t highest = sack->cumulative_tsn;
  for (SctpTx *t = a->tx; t; t = t->next) {
    if (!t->message) continue;
    uint32_t offset = t->tsn - sack->cumulative_tsn;
    while (i < sack->gap_count && offset > xRtcSctpGet16(sack->gaps + 4 * i + 2))
      ++i;
    /* A cumulative ACK cannot leave its immediate successor gap-acked.
     * That TSN has been reneged even if every gap block disappeared. */
    if (i == sack->gap_count && offset > 1) break;
    bool reported = offset > 1 && offset >= xRtcSctpGet16(sack->gaps + 4 * i);
    if (reported == t->gap) continue;
    t->gap = reported;
    if (reported) {
      if (a->out.tx == t) sctpInvalidate(a);
      t->retransmit = false;
      a->flight -= t->size;
      *bytes += t->size;
      highest = t->tsn;
    } else {
      /* A revoked gap ACK puts DATA back in flight. */
      a->flight += t->size;
      t->misses = 0;
    }
  }
  return highest;
}

void sctpAck(Sctp *a, const XRtcSctpSack *sack) {
  uint32_t cumulative  = sack->cumulative_tsn;
  uint32_t outstanding = a->next_tsn - 1 - a->cumulative_ack;
  if (cumulative - a->cumulative_ack > outstanding) return;
  if (sack->gap_count &&
      xRtcSctpGet16(sack->gaps + 4 * sack->gap_count - 2) > a->next_tsn - 1 - cumulative) {
    ++a->stats.packets_dropped;
    return;
  }
  bool     advanced = cumulative != a->cumulative_ack;
  size_t   before   = a->flight;
  size_t   bytes    = advanced ? sctpCumulative(a, cumulative) : 0;
  uint32_t highest  = sctpGaps(a, sack, &bytes);
  if (advanced || bytes || !sack->rwnd) {
    a->errors = 0;
  } else {
    // A SACK that still cannot fit the probe confirms a live receiver.
    // On reopening, retry the same TSN without waiting out the probe timer.
    SctpTx *first = sctpOldest(a);
    if (first && first->size == a->flight) {
      if (first->size > sack->rwnd)
        a->errors = 0;
      else if (windowProbe(a, first))
        sctpMark(a, first, false);
    }
  }
  a->peer_window = sack->rwnd;
  if (advanced) sctpGrow(a, bytes, before);
  /* Only a newly acknowledged higher TSN is evidence of loss. Repeating a
   * SACK, including a window update, cannot manufacture missing reports. */
  for (SctpTx *t = a->tx; t && sctpAfter(highest, t->tsn); t = t->next) {
    if (t->message && !t->gap && !t->retransmit && !t->retries && ++t->misses == 3) {
      sctpLoss(a, true);
      sctpMark(a, t, true);
      if (!sctpLive(a)) return;
    }
  }
  sctpArmT3(a, advanced);
}
