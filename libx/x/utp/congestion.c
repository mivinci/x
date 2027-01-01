/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "utp_private.h"

static void sampleRtt(Utp *u, uint64_t sample) {
  if (!sample) sample = 1;
  if (!u->stats.rtt_ns) {
    u->stats.rtt_ns = sample;
    u->variance     = sample / 2;
  } else {
    uint64_t rtt    = u->stats.rtt_ns;
    uint64_t error  = sample < rtt ? rtt - sample : sample - rtt;
    u->variance     = (3 * u->variance + error) / 4;
    u->stats.rtt_ns = (7 * rtt + sample) / 8;
  }
  uint64_t timeout = u->stats.rtt_ns + 4 * u->variance;
  if (timeout < UTP_SECOND / 2) timeout = UTP_SECOND / 2;
  if (timeout > 60 * UTP_SECOND) timeout = 60 * UTP_SECOND;
  u->rto = timeout;
}

static void adjustWindow(Utp *u, uint32_t delay, uint32_t bytes) {
  if (!bytes || !delay) return;
  // Wrapped timestamp differences include the clock offset. Only their
  // distance from a recent minimum estimates queueing delay.
  size_t    bucket = (size_t)((u->now / (10 * UTP_SECOND)) % 12);
  UtpDelay *slot   = &u->delays[bucket];
  if (slot->expires <= u->now || (int32_t)(delay - slot->value) < 0) slot->value = delay;
  slot->expires = utpAfter(u->now, 120 * UTP_SECOND);
  uint32_t base = delay;
  for (size_t i = 0; i < 12; ++i) {
    const UtpDelay *sample = &u->delays[i];
    if (sample->expires > u->now && (int32_t)(sample->value - base) < 0) base = sample->value;
  }
  uint32_t queue = delay - base;
  if (queue > 200000) queue = 200000;
  int64_t window = u->stats.congestion_window;
  window += (100000 - (int64_t)queue) * u->config.max_payload * bytes / (100000 * window);
  if (window < UTP_MIN_WINDOW) window = UTP_MIN_WINDOW;
  if (window > u->config.send_bytes) window = u->config.send_bytes;
  u->stats.congestion_window = (uint32_t)window;
}

static bool selective(uint16_t seq, uint16_t ack, const uint8_t *sack, size_t size) {
  uint16_t distance = (uint16_t)(seq - ack - 2);
  return distance / 8 < size && (sack[distance / 8] & (1u << (distance % 8)));
}

void utpAcknowledge(Utp *u, uint16_t ack, const uint8_t *sack, size_t size, uint32_t delay) {
  if (utpBefore(ack, u->last_ack) || !utpBefore(ack, u->sequence)) return;
  if (ack != u->last_ack) {
    u->last_ack   = ack;
    u->duplicates = 0;
  } else if (u->stats.in_flight) {
    ++u->duplicates;
  }
  uint32_t bytes  = 0;
  unsigned passed = 0;
  for (UtpSegment *seg = u->transmit.head; seg && seg->attempts; seg = seg->next) {
    if (utpBefore(ack, seg->seq)) {
      if (!selective(seg->seq, ack, sack, size)) continue;
      ++passed;
    }
    if (seg->acked) continue;
    seg->acked = true;
    if (seg->type == UTP_FIN) u->fin_acked = true;
    if (seg->attempts == 1) sampleRtt(u, u->now - seg->sent);
    bytes += seg->length;
    u->stats.in_flight -= seg->length;
  }
  while (u->transmit.head && u->transmit.head->acked) {
    u->stats.queued -= u->transmit.head->length;
    utpPop(&u->transmit);
  }
  adjustWindow(u, delay, bytes);
  if (u->fin_acked && !u->transmit.head) u->stats.state = xUtpState_Closed;
  UtpSegment *oldest = u->transmit.head;
  if (!oldest || !oldest->attempts || oldest->retry) return;
  if (u->duplicates < 3 && passed < 3) return;
  if (u->last_loss && u->now - u->last_loss < u->stats.rtt_ns) return;
  oldest->retry = true;
  u->duplicates = 0;
  u->last_loss  = u->now;
  u->stats.congestion_window /= 2;
  if (u->stats.congestion_window < UTP_MIN_WINDOW) u->stats.congestion_window = UTP_MIN_WINDOW;
}
