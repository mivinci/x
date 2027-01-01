/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sctp_internal.h"

#include <stdlib.h>
#include <string.h>

SctpStream *sctpStream(Sctp *a, uint16_t id) {
  SctpStream **bucket = &a->streams[id & 255U];
  for (SctpStream *s = *bucket; s; s = s->next)
    if (s->id == id) return s;
  SctpStream *s = calloc(1, sizeof(*s));
  if (!s) return NULL;
  s->id   = id;
  s->next = *bucket;
  *bucket = s;
  return s;
}

bool sctpOpen(Sctp *a, SctpStream *s) {
  if (s->opened) return true;
  if (!sctpRoom(a)) return false;
  s->opened = true;
  sctpEvent(a, (xRtcSctpEvent){.kind              = xRtcSctpEventKind_StreamOpened,
                               .stream            = s->id,
                               .stream_generation = s->generation});
  return true;
}

static bool sctpApplication(uint32_t ppid) {
  return ppid != XRTC_SCTP_PPID_DCEP && ppid != 56 && ppid != 57;
}

xErrno xRtcSctpHandleWrite(xRtcSctp handle, uint64_t now, const xRtcSctpMessage *message) {
  Sctp *a = handle;
  if (!message || (!message->data && message->size) || sctpTime(a, now)) return xErrno_InvalidArg;
  if (a->stats.state != xRtcSctpState_Established) return xErrno_InvalidState;
  size_t   size = message->size ? message->size : 1;
  uint32_t ppid = message->ppid;
  if (!message->size) ppid = ppid == 51 || ppid == 56 ? 56 : 57;
  if (message->stream >= a->stats.outbound_streams || size > a->config.max_message_size ||
      size > SIZE_MAX - sizeof(SctpMessage) || ((ppid == 56 || ppid == 57) && size != 1) ||
      (size - 1) / sctpPayload(a) >= a->config.max_fragments ||
      message->reliability < xRtcSctpReliability_Reliable ||
      message->reliability > xRtcSctpReliability_MaxLifetimeMs)
    return xErrno_InvalidArg;
  xRtcSctpReliability policy =
    ppid == XRTC_SCTP_PPID_DCEP ? xRtcSctpReliability_Reliable : message->reliability;
  if (policy != xRtcSctpReliability_Reliable && !a->peer.forward_tsn) return xErrno_NotSupported;
  sctpExpire(a);
  if (!sctpLive(a)) return xErrno_InvalidState;
  if (a->send_count >= a->config.queue_capacity ||
      size > a->config.send_buffer_size - a->send_bytes || !sctpRoom(a))
    return xErrno_Again;
  SctpStream *s = sctpStream(a, message->stream);
  if (!s) return xErrno_NoMemory;
  if (s->resetting) return xErrno_InvalidState;
  SctpMessage *m = calloc(1, sizeof(*m) + size);
  if (!m) return xErrno_NoMemory;
  m->stream  = s;
  m->ordered = message->ordered || ppid == XRTC_SCTP_PPID_DCEP;
  m->ppid    = ppid;
  m->policy  = policy;
  m->limit   = message->reliability_value;
  m->deadline =
    policy == xRtcSctpReliability_MaxLifetimeMs ? sctpDue(a, m->limit) : XRTC_SCTP_NEVER;
  m->size = size;
  if (message->size) memcpy(m->data, message->data, size);
  sctpOpen(a, s);
  if (a->tail)
    a->tail->next = m;
  else
    a->messages = m;
  a->tail = m;
  ++a->send_count;
  a->send_bytes += size;
  ++s->queued;
  s->bytes += size;
  return xErrno_Ok;
}

void sctpRelease(Sctp *a, SctpMessage *m) {
  SctpMessage  *previous = NULL;
  SctpMessage **link     = &a->messages;
  while (*link != m) {
    previous = *link;
    link     = &previous->next;
  }
  *link = m->next;
  if (a->tail == m) a->tail = previous;
  if (a->segmenting == m) a->segmenting = NULL;
  SctpStream *s = m->stream;
  --s->queued;
  s->bytes -= m->size;
  --a->send_count;
  a->send_bytes -= m->size;
  if (sctpApplication(m->ppid)) {
    a->stats.data_released += m->size;
    sctpEvent(a, (xRtcSctpEvent){.kind              = xRtcSctpEventKind_StreamReleased,
                                 .stream            = s->id,
                                 .stream_generation = s->generation,
                                 .value             = (uint32_t)m->size,
                                 .reliability       = m->policy});
  }
  free(m);
}

/* Classic DATA requires consecutive TSNs for one message. Rotate streams
 * at message boundaries, preserving FIFO order within each stream. */
static SctpMessage *sctpSelect(Sctp *a) {
  if (a->segmenting) return a->segmenting;
  SctpMessage *best     = NULL;
  uint32_t     distance = UINT32_MAX;
  for (SctpMessage *m = a->messages; m; m = m->next) {
    if (m->offset == m->size) continue;
    uint16_t rank = (uint16_t)(m->stream->id - a->last_stream - 1);
    if (rank < distance) {
      best     = m;
      distance = rank;
    }
  }
  return best;
}

static xErrno sctpPrepareData(Sctp *a) {
  for (SctpTx *t = a->tx; t; t = t->next) {
    if (t->retransmit) {
      a->out.tx = t;
      return xErrno_Ok;
    }
  }
  if (a->flight >= a->stats.cwnd || (a->flight && a->flight >= a->peer_window) ||
      a->next_tsn - a->cumulative_ack >= UINT16_MAX)
    return xErrno_Again;
  SctpMessage *m = sctpSelect(a);
  if (!m) return xErrno_Again;
  size_t size = m->size - m->offset;
  if (size > sctpPayload(a)) size = sctpPayload(a);
  // Wait one RTO for a window update before sending a single probe. Its
  // subsequent retransmissions use T3 with independent backoff (RFC 9260 §6.1).
  if (size > a->peer_window - a->flight) {
    if (a->flight) return xErrno_Again;
    if (!a->window_probe_at) a->window_probe_at = sctpDue(a, a->rto);
    if (a->now < a->window_probe_at) return xErrno_Again;
  }
  a->window_probe_at = 0;
  SctpTx *t          = calloc(1, sizeof(*t));
  if (!t) return xErrno_NoMemory;
  t->message = m;
  t->stream  = m->stream->id;
  t->tsn     = a->next_tsn;
  t->ssn     = m->offset ? m->ssn : m->stream->tx_ssn;
  if (!m->ordered) {
    t->flags = XRTC_SCTP_DATA_UNORDERED;
    t->ssn   = 0;
  }
  t->offset = m->offset;
  t->size   = size;
  if (!t->offset) t->flags |= XRTC_SCTP_DATA_BEGIN;
  if (t->offset + t->size == m->size) t->flags |= XRTC_SCTP_DATA_END;
  a->out.tx    = t;
  a->out.fresh = true;
  return xErrno_Ok;
}

xErrno sctpDataBuild(Sctp *a, XRtcSctpPacketWriter *w) {
  xErrno err = sctpPrepareData(a);
  if (err) return err;
  SctpTx *t = a->out.tx;
  return xRtcSctpDataWrite(w, t->tsn, t->stream, t->ssn, t->message->ppid, t->flags,
                           t->message->data + t->offset, t->size);
}

void sctpDataSent(Sctp *a) {
  SctpTx      *t = a->out.tx;
  SctpMessage *m = t->message;
  if (a->out.fresh) {
    /* Consume TSN, SSN and flight credit only after DTLS accepts the packet. */
    a->out.fresh = false;
    if (!m->offset) {
      m->ssn = t->ssn;
      if (m->ordered) ++m->stream->tx_ssn;
    }
    ++a->next_tsn;
    ++m->outstanding;
    ++m->fragments;
    m->offset += t->size;
    a->segmenting  = m->offset == m->size ? NULL : m;
    a->last_stream = t->stream;
    if (a->tx_tail)
      a->tx_tail->next = t;
    else
      a->tx = t;
    a->tx_tail = t;
    a->flight += t->size;
  } else {
    ++a->stats.retransmissions;
    if (t->fast) ++a->stats.fast_retransmissions;
    ++t->retries;
    t->misses     = 0;
    t->fast       = false;
    t->retransmit = false;
  }
  t->sent = a->now;
  sctpArmT3(a, t->retries != 0 && t == a->tx);
}

void sctpDropSend(Sctp *a) {
  while (a->tx) {
    SctpTx *next = a->tx->next;
    free(a->tx);
    a->tx = next;
  }
  a->tx_tail = NULL;
  while (a->messages)
    sctpRelease(a, a->messages);
  a->flight = 0;
}
