/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XHTTP_WEBTRANSPORT_SETTINGS_PRIVATE_H
#define XHTTP_WEBTRANSPORT_SETTINGS_PRIVATE_H

#include "webtransport_wire_private.h"

#ifdef X_HAS_WEBTRANSPORT

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
  X_WT_MAX_SETTINGS            = 512,
  X_WT_SETTINGS_FRAME          = 4,
  X_WT_SETTINGS_ENABLE_CONNECT = 8,
  X_WT_SEEN_CONNECT            = 1,
  X_WT_SEEN_DATAGRAM           = 2,
  X_WT_SEEN_WEBTRANSPORT       = 4
};

typedef struct {
  bool            done, connect, datagram, webtransport;
  bool            failed, have_key;
  uint8_t         seen, enabled, key_bit;
  xWtVarintReader field;
  uint8_t         type_len, length_len;
  uint16_t        length, remaining;
} xWtSettings;

/* Zero-initialize and feed new bytes after the control stream type. Observe only
 * the first frame (RFC 9114 section 7.2.4). Publish flags together on success.
 * Return 0 for more bytes, -1 on malformed input and 1 once complete. */
static inline int xWtSettingsRead(xWtSettings *s, const uint8_t *buf, size_t len) {
  if (s->done) return 1;
  if (s->failed || (!buf && len)) goto invalid;
  for (size_t i = 0; i < len; ++i) {
    uint64_t value;
    uint8_t  width = xWtVarintFeed(&s->field, buf[i], &value);
    /* A partial field at the frame boundary cannot borrow bytes from the next frame. */
    if (s->length_len) {
      --s->remaining;
      if (!s->remaining && !width) goto invalid;
    }
    if (!width) continue;
    if (!s->type_len) {
      if (value != X_WT_SETTINGS_FRAME) goto invalid;
      s->type_len = width;
      continue;
    }
    if (!s->length_len) {
      if (value > X_WT_MAX_SETTINGS) goto invalid;
      s->length_len = width;
      s->remaining = s->length = (uint16_t)value;
    } else if (!s->have_key) {
      if (!s->remaining) goto invalid;
      s->key_bit = 0;
      if (value == X_WT_SETTINGS_ENABLE_CONNECT) s->key_bit = X_WT_SEEN_CONNECT;
      if (value == X_WT_SETTINGS_H3_DATAGRAM) s->key_bit = X_WT_SEEN_DATAGRAM;
      if (value == X_WT_SETTINGS_ENABLE_WEBTRANSPORT) s->key_bit = X_WT_SEEN_WEBTRANSPORT;
      if (s->seen & s->key_bit) goto invalid;
      s->have_key = true;
    } else {
      /* All three draft02 switches are boolean. Unknown identifiers,
       * including GREASE and later session-count settings, have no bit. */
      if (s->key_bit && value > 1) goto invalid;
      s->seen |= s->key_bit;
      if (value) s->enabled |= s->key_bit;
      s->have_key = false;
    }
    if (!s->remaining) {
      s->connect      = (s->enabled & X_WT_SEEN_CONNECT) != 0;
      s->datagram     = (s->enabled & X_WT_SEEN_DATAGRAM) != 0;
      s->webtransport = (s->enabled & X_WT_SEEN_WEBTRANSPORT) != 0;
      s->done         = true;
      return 1;
    }
  }
  return 0;

invalid:
  s->failed = true;
  return -1;
}

/* Edit the caller's copy of nghttp3's initial control bytes, including stream type
 * zero. Return the new total (including any suffix), or zero before any mutation. */
static inline size_t xWtSettingsAppend(uint8_t *buf, size_t len, size_t cap) {
  if (!buf || len > cap) return 0;
  uint64_t type;
  size_t   stream_len = xWtVarintRead(buf, len, &type);
  if (!stream_len || type != 0) return 0;
  xWtSettings s;
  memset(&s, 0, sizeof(s));
  if (xWtSettingsRead(&s, buf + stream_len, len - stream_len) != 1 ||
      (s.seen & X_WT_SEEN_WEBTRANSPORT))
    return 0;

  uint8_t extra[9], encoded[8];
  size_t  added  = xWtVarintWrite(extra, X_WT_SETTINGS_ENABLE_WEBTRANSPORT);
  extra[added++] = 1;
  size_t length  = s.length + added;
  if (length > X_WT_MAX_SETTINGS) return 0;

  /* Preserve padding so the extra byte count used for ACK translation stays positive. */
  size_t pos    = stream_len + s.type_len;
  size_t width  = xWtVarintWritePadded(encoded, length, buf[pos] >> 6);
  size_t growth = width - s.length_len;
  if (added + growth > cap - len) return 0;
  size_t body = pos + s.length_len;
  size_t end  = body + s.length;
  memmove(buf + end + growth + added, buf + end, len - end);
  if (growth) memmove(buf + body + growth, buf + body, s.length);
  memcpy(buf + pos, encoded, width);
  memcpy(buf + end + growth, extra, added);
  return len + growth + added;
}

#endif /* X_HAS_WEBTRANSPORT */
#endif /* XHTTP_WEBTRANSPORT_SETTINGS_PRIVATE_H */
