/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XHTTP_WEBTRANSPORT_WIRE_PRIVATE_H
#define XHTTP_WEBTRANSPORT_WIRE_PRIVATE_H

#ifdef X_HAS_WEBTRANSPORT

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Browser draft02 stream framing with RFC 9297 datagrams and capsules. */
enum {
  X_WT_SETTINGS_ENABLE_WEBTRANSPORT = 0x2b603742,
  X_WT_SETTINGS_H3_DATAGRAM         = 0x33,
  X_WT_STREAM_UNI                   = 0x54,
  X_WT_STREAM_BIDI                  = 0x41,
  X_WT_CLOSE                        = 0x2843,
  X_WT_DRAIN                        = 0x78ae,
  X_WT_MAX_REASON                   = 1024,
  X_WT_MAX_CLOSE                    = 8 + X_WT_MAX_REASON,
  X_WT_DRAIN_SIZE                   = 5,
  X_WT_MAX_STREAM_PREFIX            = 16,
  X_WT_INVALID                      = -1,
  X_WT_OTHER                        = -2,
  X_WT_MORE                         = 0
};

/* RFC 9000 section 16. Each threshold doubles the encoded width. A rewritten
 * field can keep the original prefix bits to preserve non-minimal encodings. */
static inline size_t xWtVarintWritePadded(uint8_t *dst, uint64_t value, unsigned min_prefix) {
  if (value >= (UINT64_C(1) << 62) || min_prefix > 3) return 0;
  unsigned prefix = (value >= (1u << 6)) + (value >= (1u << 14)) + (value >= (1u << 30));
  if (prefix < min_prefix) prefix = min_prefix;
  size_t n = 1u << prefix;
  for (size_t i = n; i; --i) {
    dst[i - 1] = (uint8_t)value;
    value >>= 8;
  }
  dst[0] |= (uint8_t)(prefix << 6);
  return n;
}

/* Reserve eight bytes. Out-of-range writes return zero. */
static inline size_t xWtVarintWrite(uint8_t *dst, uint64_t value) {
  return xWtVarintWritePadded(dst, value, 0);
}

/* Retry with the entire buffered prefix on zero. Accept non-minimal encodings. */
static inline size_t xWtVarintRead(const uint8_t *src, size_t len, uint64_t *value) {
  if (!len) return 0;
  size_t n = 1u << (src[0] >> 6);
  if (len < n) return 0;
  uint64_t v = src[0] & 63;
  for (size_t i = 1; i < n; ++i)
    v = (v << 8) | src[i];
  *value = v;
  return n;
}

/* Capsules and SETTINGS can straddle DATA or transport reads at any byte. */
typedef struct {
  uint8_t bytes[8];
  uint8_t len;
} xWtVarintReader;

static inline uint8_t xWtVarintFeed(xWtVarintReader *field, uint8_t byte, uint64_t *value) {
  field->bytes[field->len++] = byte;
  if (!xWtVarintRead(field->bytes, field->len, value)) return 0;
  uint8_t width = field->len;
  field->len    = 0;
  return width;
}

static inline bool xWtValidSessionId(uint64_t id) {
  return id < (UINT64_C(1) << 62) && !(id & 3);
}

/* Reserve ten bytes for a stream prefix, eight for a datagram. Both take the full
 * client-initiated bidirectional CONNECT stream ID and return zero on an invalid ID. */
static inline size_t xWtStreamWrite(uint8_t *dst, bool uni, uint64_t id) {
  if (!xWtValidSessionId(id)) return 0;
  size_t n = xWtVarintWrite(dst, uni ? X_WT_STREAM_UNI : X_WT_STREAM_BIDI);
  return n + xWtVarintWrite(dst + n, id);
}

/* Probe at offset zero. Only a positive result consumes bytes and sets id. Retain
 * up to two eight-byte varints for MORE. Pass the whole prefix to H3 on OTHER. */
static inline int xWtStreamRead(const uint8_t *src, size_t len, bool uni, uint64_t *id) {
  uint64_t type, session;
  size_t   n = xWtVarintRead(src, len, &type);
  if (!n) return X_WT_MORE;
  if (type != (uni ? X_WT_STREAM_UNI : X_WT_STREAM_BIDI)) return X_WT_OTHER;
  size_t m = xWtVarintRead(src + n, len - n, &session);
  if (!m) return X_WT_MORE;
  if (!xWtValidSessionId(session)) return X_WT_INVALID;
  *id = session;
  return (int)(n + m);
}

static inline size_t xWtDatagramWrite(uint8_t *dst, uint64_t id) {
  if (!xWtValidSessionId(id)) return 0;
  return xWtVarintWrite(dst, id / 4);
}

/* RFC 9297 section 2.1. A datagram is complete, including when its payload is empty. */
static inline int xWtDatagramRead(const uint8_t *src, size_t len, uint64_t *id) {
  uint64_t quarter;
  size_t   n = xWtVarintRead(src, len, &quarter);
  if (!n || quarter >= (UINT64_C(1) << 60)) return X_WT_INVALID;
  *id = quarter * 4;
  return (int)n;
}

/* Stream resets and STOP_SENDING use the browser's 32-bit mapping (draft-07
 * section 4.3). Every 31st HTTP/3 code is reserved. CLOSE carries the raw code. */
#define X_WT_ERROR_FIRST UINT64_C(0x52e4a40fa8db)

static inline uint64_t xWtErrorEncode(uint32_t code) {
  return X_WT_ERROR_FIRST + code + code / 30;
}

static inline bool xWtErrorDecode(uint64_t wire, uint32_t *code) {
  if (wire < X_WT_ERROR_FIRST || wire > xWtErrorEncode(UINT32_MAX) || (wire - 0x21) % 31 == 0)
    return false;
  uint64_t offset = wire - X_WT_ERROR_FIRST;
  *code           = (uint32_t)(offset - offset / 31);
  return true;
}

/* RFC 3629 section 4. The first continuation excludes overlong forms, surrogates
 * and values above U+10FFFF. NUL is valid within a length-delimited reason. */
static inline bool xWtReasonValid(const char *reason, size_t len) {
  if (len > X_WT_MAX_REASON || (len && !reason)) return false;
  const uint8_t *s = (const uint8_t *)reason;
  for (size_t i = 0; i < len;) {
    uint8_t c = s[i++];
    if (c < 0x80) continue;
    if (c < 0xc2 || c > 0xf4) return false;
    size_t tails = 1 + (c >= 0xe0) + (c >= 0xf0);
    if (len - i < tails) return false;
    if ((c == 0xe0 && s[i] < 0xa0) || (c == 0xed && s[i] >= 0xa0) || (c == 0xf0 && s[i] < 0x90) ||
        (c == 0xf4 && s[i] >= 0x90))
      return false;
    for (size_t end = i + tails; i < end; ++i)
      if ((s[i] & 0xc0) != 0x80) return false;
  }
  return true;
}

static inline size_t xWtCloseWrite(uint8_t *dst, size_t cap, uint32_t code, const char *reason,
                                   size_t reason_len) {
  if (!xWtReasonValid(reason, reason_len)) return 0;
  size_t payload = 4 + reason_len;
  if (cap < 2 + (payload < 64 ? 1 : 2) + payload) return 0;
  size_t n = xWtVarintWrite(dst, X_WT_CLOSE);
  n += xWtVarintWrite(dst + n, payload);
  for (int shift = 24; shift >= 0; shift -= 8)
    dst[n++] = (uint8_t)(code >> shift);
  if (reason_len) memcpy(dst + n, reason, reason_len);
  return n + reason_len;
}

static inline size_t xWtDrainWrite(uint8_t *dst, size_t cap) {
  if (cap < X_WT_DRAIN_SIZE) return 0;
  size_t n = xWtVarintWrite(dst, X_WT_DRAIN);
  dst[n]   = 0;
  return n + 1;
}

/* Zero-initialize one parser per CONNECT receive side. Only CLOSE publishes code
 * and reason. The parser owns exactly reason_len bytes, without a terminator. */
typedef struct {
  uint64_t        type;
  uint64_t        remaining;
  size_t          reason_len;
  uint32_t        code;
  xWtVarintReader field;
  bool            have_type;
  bool            closed;
  bool            failed;
  char            reason[X_WT_MAX_REASON];
} xWtCapsuleParser;

/* Feed new DATA bytes only. Advance by *used and repeat after DRAIN for any
 * suffix. MORE consumes the entire span, including skipped unknown capsules. */
static inline int xWtCapsuleRead(xWtCapsuleParser *p, const uint8_t *src, size_t len,
                                 size_t *used) {
  *used = 0;
  if (p->failed || (p->closed && len)) goto invalid;
  while (*used < len) {
    if (!p->remaining) {
      uint64_t value;
      if (!xWtVarintFeed(&p->field, src[(*used)++], &value)) continue;
      if (!p->have_type) {
        p->type      = value;
        p->have_type = true;
        continue;
      }
      p->have_type = false;
      if (p->type == X_WT_DRAIN) {
        if (value) goto invalid;
        return X_WT_DRAIN;
      }
      if (p->type == X_WT_CLOSE) {
        if (value < 4 || value > 4 + X_WT_MAX_REASON) goto invalid;
        p->reason_len = (size_t)value - 4;
      }
      p->remaining = value;
      continue;
    }

    /* The first four CLOSE bytes precede the reason. Unknown values need only
     * a 62-bit count, even when a single capsule spans many DATA frames. */
    if (p->type == X_WT_CLOSE && p->remaining > p->reason_len) {
      p->code = (p->code << 8) | src[(*used)++];
      --p->remaining;
    } else {
      size_t n = len - *used;
      if (p->remaining < n) n = (size_t)p->remaining;
      if (p->type == X_WT_CLOSE)
        memcpy(p->reason + (p->reason_len - (size_t)p->remaining), src + *used, n);
      p->remaining -= n;
      *used += n;
    }
    if (!p->remaining && p->type == X_WT_CLOSE) {
      if (*used != len || !xWtReasonValid(p->reason, p->reason_len)) goto invalid;
      p->closed = true;
      return X_WT_CLOSE;
    }
  }
  return X_WT_MORE;

invalid:
  p->failed = true;
  return X_WT_INVALID;
}

/* At FIN, RFC 9297 section 3.3 rejects even a truncated unknown capsule. */
static inline bool xWtCapsuleFinish(const xWtCapsuleParser *p) {
  return !p->failed && !p->field.len && !p->have_type && !p->remaining;
}

#endif /* X_HAS_WEBTRANSPORT */
#endif /* XHTTP_WEBTRANSPORT_WIRE_PRIVATE_H */
