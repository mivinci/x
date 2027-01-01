/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sctp_internal.h"

#include <stdlib.h>
#include <string.h>

uint32_t sctpWindow(const Sctp *a) {
  if (a->ready_count + a->backlog_count >= a->config.queue_capacity) return 0;
  uint32_t limit = a->config.receive_buffer_size;
  /* Allow an in-progress message to complete even if the nominal window
   * is smaller than that message. A completed read restores the hard limit. */
  if (!a->ready && !a->backlog_count && a->fragments && limit < a->config.max_message_size)
    limit = a->config.max_message_size;
  uint64_t used = a->receive_bytes + a->backlog_bytes;
  return used < limit ? limit - (uint32_t)used : 0;
}

void sctpSackNow(Sctp *a) {
  if (a->out.size && a->out.type == XRTC_SCTP_CHUNK_SACK) sctpInvalidate(a);
  a->sack    = true;
  a->ack_due = XRTC_SCTP_NEVER;
}

static void windowChanged(Sctp *a, uint32_t before) {
  if (!sctpLive(a)) return;
  uint32_t after = sctpWindow(a);
  if (before == after) return;
  // Count small reads cumulatively from the last committed SACK. Reopening
  // a zero window must wake the sender even if no more packets arrive.
  uint32_t last = a->advertised_window;
  if (a->sack || !after || !last ||
      (after > last && after - last >= a->config.receive_buffer_size / 4))
    sctpSackNow(a);
}

void xRtcSctpSetReceiveBacklog(xRtcSctp handle, size_t messages, uint64_t bytes) {
  Sctp *a = handle;
  if (a->backlog_count == messages && a->backlog_bytes == bytes) return;
  uint32_t before  = sctpWindow(a);
  a->backlog_count = messages;
  a->backlog_bytes = bytes;
  windowChanged(a, before);
}

xErrno sctpSackBuild(Sctp *a, XRtcSctpPacketWriter *w) {
  uint16_t gaps[2 * XRTC_SCTP_MAX_GAP_BLOCKS];
  size_t   count = a->gap_count;
  size_t   space = (a->stats.mtu - 28) / 4;
  if (count > space) count = space;
  size_t duplicates = a->duplicate_count;
  if (duplicates > space - count) duplicates = space - count;
  for (size_t i = 0; i < count; ++i) {
    gaps[2 * i]     = (uint16_t)(a->gaps[i].first - a->received);
    gaps[2 * i + 1] = (uint16_t)(a->gaps[i].last - a->received);
  }
  return xRtcSctpSackWrite(w, a->received, sctpWindow(a), gaps, count, a->duplicates, duplicates);
}

static void sctpAdvance(Sctp *a, uint32_t tsn) {
  a->received = tsn;
  size_t n    = 0;
  while (n < a->gap_count && !sctpAfter(a->gaps[n].first, a->received + 1)) {
    if (sctpAfter(a->gaps[n].last, a->received)) a->received = a->gaps[n].last;
    ++n;
  }
  a->gap_count -= n;
  if (n) memmove(a->gaps, a->gaps + n, a->gap_count * sizeof(SctpGap));
}

/* Track receipt independently of payload ownership. Unordered messages can
 * be consumed while the missing TSN is still awaiting retransmission. */
static bool sctpRemember(Sctp *a, uint32_t tsn) {
  if (tsn == a->received + 1) {
    sctpAdvance(a, tsn);
    return true;
  }
  size_t i = 0;
  while (i < a->gap_count && sctpAfter(tsn, a->gaps[i].last))
    ++i;
  if (i < a->gap_count && !sctpAfter(a->gaps[i].first, tsn)) return false;
  bool left  = i && a->gaps[i - 1].last + 1 == tsn;
  bool right = i < a->gap_count && a->gaps[i].first == tsn + 1;
  if (left && right) {
    a->gaps[i - 1].last = a->gaps[i].last;
    --a->gap_count;
    memmove(a->gaps + i, a->gaps + i + 1, (a->gap_count - i) * sizeof(SctpGap));
  } else if (left) {
    a->gaps[i - 1].last = tsn;
  } else if (right) {
    a->gaps[i].first = tsn;
  } else {
    if (a->gap_count == XRTC_SCTP_MAX_GAP_BLOCKS) return false;
    memmove(a->gaps + i + 1, a->gaps + i, (a->gap_count - i) * sizeof(SctpGap));
    a->gaps[i] = (SctpGap){tsn, tsn};
    ++a->gap_count;
  }
  return true;
}

static void sctpRemove(Sctp *a, SctpRx **link) {
  SctpRx *r = *link;
  *link     = r->next;
  --a->fragment_count;
  if (r->flags & XRTC_SCTP_DATA_BEGIN) --a->pending_count;
  a->receive_bytes -= r->size;
  free(r);
}

static SctpRx *sctpEnd(Sctp *a, SctpRx *first, size_t *size) {
  size_t count = 0;
  *size        = 0;
  for (SctpRx *r = first; r; r = r->next) {
    if (r->tsn != first->tsn + (uint32_t)count) return NULL;
    if (r->stream != first->stream || ((r->flags ^ first->flags) & XRTC_SCTP_DATA_UNORDERED) ||
        (!(r->flags & XRTC_SCTP_DATA_UNORDERED) && r->ssn != first->ssn) ||
        (r != first && (r->flags & XRTC_SCTP_DATA_BEGIN)))
      return NULL;
    if (++count > a->config.max_fragments || r->size > a->config.max_message_size - *size) {
      sctpFinish(a, xErrno_InvalidArg, XRTC_SCTP_CHUNK_DATA);
      return NULL;
    }
    *size += r->size;
    if (r->flags & XRTC_SCTP_DATA_END) return r;
  }
  return NULL;
}

static bool sctpCollect(Sctp *a, SctpRx **link, SctpRx *last, size_t size) {
  SctpRx     *first     = *link;
  SctpStream *s         = first->stream;
  bool        unordered = (first->flags & XRTC_SCTP_DATA_UNORDERED) != 0;
  SctpReady  *item      = malloc(sizeof(*item));
  uint8_t    *data      = malloc(size);
  if (!item || !data) {
    free(item);
    free(data);
    sctpFinish(a, xErrno_NoMemory, XRTC_SCTP_CHUNK_DATA);
    return false;
  }
  item->read    = (xRtcSctpRead){s->id, s->generation, first->ppid, unordered, data, size};
  item->next    = NULL;
  SctpRx *after = last->next;
  while (*link != after) {
    memcpy(data, (*link)->data, (*link)->size);
    data += (*link)->size;
    sctpRemove(a, link);
  }
  if (a->ready_tail)
    a->ready_tail->next = item;
  else
    a->ready = item;
  a->ready_tail = item;
  ++a->ready_count;
  a->receive_bytes += size;
  a->stats.data_received += size;
  if (!unordered) ++s->rx_ssn;
  return true;
}

void sctpDeliver(Sctp *a) {
  SctpRx **link = &a->fragments;
  while (*link && a->ready_count < a->config.queue_capacity) {
    SctpRx     *r = *link;
    SctpStream *s = r->stream;
    if (!(r->flags & XRTC_SCTP_DATA_BEGIN) || s->incoming_done ||
        (!(r->flags & XRTC_SCTP_DATA_UNORDERED) && r->ssn != s->rx_ssn)) {
      link = &r->next;
      continue;
    }
    size_t  size;
    SctpRx *last = sctpEnd(a, r, &size);
    if (!last) {
      if (a->stats.state == xRtcSctpState_Failed) return;
      link = &r->next;
      continue;
    }
    if (!sctpOpen(a, s) || !sctpCollect(a, link, last, size)) return;
  }
}

static bool sctpKnown(const Sctp *a, uint32_t tsn) {
  if (!sctpAfter(tsn, a->received)) return true;
  for (size_t i = 0; i < a->gap_count; ++i) {
    if (sctpAfter(a->gaps[i].first, tsn)) break;
    if (!sctpAfter(tsn, a->gaps[i].last)) return true;
  }
  return false;
}

static bool sctpReceiveRoom(Sctp *a, uint32_t tsn, size_t size, uint8_t flags, uint32_t ppid) {
  // A zero-window probe solicits a fresh SACK. Only a missing TSN below a
  // gap can still make reassembly progress in an advertised zero window.
  if (!a->advertised_window && (!a->gap_count || sctpAfter(tsn, a->gaps[a->gap_count - 1].last)))
    return false;
  size_t capacity = a->config.queue_capacity;
  // The host has already dequeued the backlog. Keep it charged for DATA,
  // while DCEP still has access to the bounded internal reassembly queue.
  bool     control = ppid == XRTC_SCTP_PPID_DCEP;
  size_t   ready   = a->ready_count + (control ? 0 : a->backlog_count);
  uint64_t used    = a->receive_bytes + (control ? 0 : a->backlog_bytes);
  if (ready >= capacity || size > a->config.max_message_size) return false;
  /* Leave a slot for the missing prefix even when all later pieces arrived.
   * Out-of-order traffic must never consume this reserve. */
  bool     prefix = tsn == a->received + 1 && !ready;
  uint64_t limit  = a->config.receive_buffer_size;
  if (prefix) limit += a->config.max_message_size;
  if (used + size > limit) return false;
  if (prefix) ++capacity;
  if ((flags & XRTC_SCTP_DATA_BEGIN) && a->pending_count + ready >= capacity) return false;
  return a->fragment_count < capacity * a->config.max_fragments;
}

void sctpReceive(Sctp *a, const XRtcSctpChunk *chunk) {
  if (chunk->value_size <= XRTC_SCTP_DATA_BODY) {
    ++a->stats.packets_dropped;
    return;
  }
  const uint8_t *body   = chunk->value;
  uint32_t       tsn    = xRtcSctpGet32(body);
  uint16_t       id     = xRtcSctpGet16(body + 4);
  uint32_t       ppid   = xRtcSctpGet32(body + 8);
  size_t         size   = chunk->value_size - XRTC_SCTP_DATA_BODY;
  uint32_t       offset = tsn - a->received;
  if (sctpKnown(a, tsn)) {
    if (a->duplicate_count < XRTC_SCTP_MAX_DUPLICATES) a->duplicates[a->duplicate_count++] = tsn;
    sctpSackNow(a);
    return;
  }
  if (offset > UINT16_MAX || !sctpReceiveRoom(a, tsn, size, chunk->flags, ppid)) {
    sctpSackNow(a);
    return;
  }
  if (id >= a->stats.inbound_streams) {
    uint8_t error[8] = {0, 1, 0, 8};
    xRtcSctpPut16(error + 4, id);
    if (sctpRemember(a, tsn)) sctpReply(a, XRTC_SCTP_CHUNK_ERROR, error, sizeof(error));
    sctpSackNow(a);
    return;
  }
  SctpStream *s = sctpStream(a, id);
  if (!s || (!s->incoming_done && !sctpOpen(a, s))) {
    sctpSackNow(a);
    return;
  }
  SctpRx *r   = malloc(sizeof(*r) + size);
  bool    gap = a->gap_count != 0 || offset != 1;
  if (!r || !sctpRemember(a, tsn)) {
    free(r);
    sctpSackNow(a);
    return;
  }
  r->stream = s;
  r->tsn    = tsn;
  r->ssn    = xRtcSctpGet16(body + 6);
  r->ppid   = ppid;
  r->flags  = chunk->flags;
  r->size   = size;
  memcpy(r->data, body + XRTC_SCTP_DATA_BODY, size);
  SctpRx **at = &a->fragments;
  while (*at && sctpAfter(tsn, (*at)->tsn))
    at = &(*at)->next;
  r->next = *at;
  *at     = r;
  ++a->fragment_count;
  if (r->flags & XRTC_SCTP_DATA_BEGIN) ++a->pending_count;
  a->receive_bytes += size;
  sctpDeliver(a);
  if (a->first_data || gap || a->ack_due != XRTC_SCTP_NEVER || a->sack ||
      (chunk->flags & XRTC_SCTP_DATA_IMMEDIATE) || !sctpWindow(a))
    sctpSackNow(a);
  else
    a->ack_due = sctpDue(a, a->config.ack_delay_ms);
  a->first_data = false;
}

void sctpForwardReceive(Sctp *a, const XRtcSctpChunk *chunk) {
  if (chunk->value_size < 4 || chunk->value_size % 4) return;
  uint32_t cumulative = xRtcSctpGet32(chunk->value);
  sctpSackNow(a);
  if (!sctpAfter(cumulative, a->received)) return;
  for (size_t i = 4; i < chunk->value_size; i += 4) {
    uint16_t id  = xRtcSctpGet16(chunk->value + i);
    uint16_t ssn = xRtcSctpGet16(chunk->value + i + 2);
    if (id >= a->stats.inbound_streams) continue;
    SctpStream *s = sctpStream(a, id);
    if (!s) return;
    if (!sctpSsnAfter(s->rx_ssn, ssn)) s->rx_ssn = (uint16_t)(ssn + 1);
  }
  SctpRx **link = &a->fragments;
  while (*link) {
    SctpRx *r = *link;
    if (!sctpAfter(r->tsn, cumulative) &&
        ((r->flags & XRTC_SCTP_DATA_UNORDERED) || sctpSsnAfter(r->stream->rx_ssn, r->ssn)))
      sctpRemove(a, link);
    else
      link = &r->next;
  }
  sctpAdvance(a, cumulative);
  sctpDeliver(a);
}

xErrno xRtcSctpPollRead(xRtcSctp handle, xRtcSctpRead *out) {
  Sctp *a = handle;
  if (!a || !out) return xErrno_InvalidArg;
  if (!a->ready) return xErrno_Again;
  uint32_t   before = sctpWindow(a);
  SctpReady *item   = a->ready;
  *out              = item->read;
  a->ready          = item->next;
  if (!a->ready) a->ready_tail = NULL;
  --a->ready_count;
  a->receive_bytes -= out->size;
  free(item);
  sctpDeliver(a);
  if (sctpLive(a)) sctpResetProgress(a);
  windowChanged(a, before);
  return xErrno_Ok;
}

void xRtcSctpReadRelease(xRtcSctpRead *read) {
  if (!read) return;
  free((void *)read->data);
  *read = (xRtcSctpRead){0};
}

void sctpDropReceive(Sctp *a) {
  while (a->fragments)
    sctpRemove(a, &a->fragments);
  while (a->ready) {
    SctpReady *next = a->ready->next;
    xRtcSctpReadRelease(&a->ready->read);
    free(a->ready);
    a->ready = next;
  }
}
