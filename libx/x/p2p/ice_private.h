/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XP2P_ICE_PRIVATE_H
#define XP2P_ICE_PRIVATE_H

#include "ice_types.h"

/* ───────────────────── ICE Default Timeouts ───────────────────── */

/** Candidate gathering timeout in milliseconds. */
#define XICE_GATHER_TIMEOUT_MS 5000

/** Connectivity check timeout in milliseconds. */
#define XICE_CHECK_TIMEOUT_MS 10000

/** Extended check timeout for aggressive spray mode (ms). */
#define XICE_CHECK_TIMEOUT_AGGRESSIVE_MS 30000

/** Connectivity check pacing interval in milliseconds. */
#define XICE_CHECK_PACING_MS 50

/** Faster pacing interval for aggressive spray mode (ms). */
#define XICE_CHECK_PACING_AGGRESSIVE_MS 5

/** Port spray range: ±N ports around each known srflx port (sequential NAT). */
#define XICE_SPRAY_RANGE 50

/** Number of random ports for birthday-attack spray (cone side). */
#define XICE_BIRTHDAY_SPRAY_COUNT 256

/** Keepalive interval for symmetric side pinhole refresh (ms). */
#define XICE_SYMMETRIC_KEEPALIVE_MS 500

/**
 * Maximum port delta to consider as sequential (predictable) NAT.
 * If the delta between mapped ports from different STUN servers exceeds
 * this threshold, the NAT is classified as symmetric (unpredictable).
 * Should be kept small enough that delta × predict_count is meaningful.
 */
#define XICE_SYMMETRIC_NAT_PORT_THRESHOLD 20

/** Consent freshness interval in milliseconds (RFC 7675). */
#define XICE_CONSENT_INTERVAL_MS 15000

/** Consent freshness failure timeout in milliseconds. */
#define XICE_CONSENT_TIMEOUT_MS 30000

/* ───────────────────── Utility Macros ───────────────────── */

/** Align a value up to the next multiple of 4. */
#define XSTUN_ALIGN4(n) (((n) + 3) & ~3)

/** Read a 16-bit big-endian value from a byte pointer. */
static inline uint16_t xReadU16BE(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

/** Read a 32-bit big-endian value from a byte pointer. */
static inline uint32_t xReadU32BE(const uint8_t *p) {
  return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

/** Read a 64-bit big-endian value from a byte pointer. */
static inline uint64_t xReadU64BE(const uint8_t *p) {
  return (uint64_t)xReadU32BE(p) << 32 | xReadU32BE(p + 4);
}

/** Write a 16-bit big-endian value to a byte pointer. */
static inline void xWriteU16BE(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)(v);
}

/** Write a 32-bit big-endian value to a byte pointer. */
static inline void xWriteU32BE(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)(v);
}

/** Write a 64-bit big-endian value to a byte pointer. */
static inline void xWriteU64BE(uint8_t *p, uint64_t v) {
  xWriteU32BE(p, (uint32_t)(v >> 32));
  xWriteU32BE(p + 4, (uint32_t)(v));
}

/* ───────────────────── RFC 7983 Demux (first-byte ranges) ───────────── */

/**
 * @brief Classify a UDP packet by its first byte per RFC 7983.
 *
 * Returns:
 *   0 = STUN      [0, 3]
 *   1 = DTLS      [20, 63]
 *   2 = TURN ChannelData [64, 79]  (0x40-0x4F, subset of [64,79])
 *   3 = RTP/RTCP  [128, 191]  (reserved, not implemented)
 *  -1 = Unknown / discard
 */
static inline int xIceDemuxClassify(uint8_t first_byte) {
  if (first_byte <= 3) return 0;                        /* STUN */
  if (first_byte >= 20 && first_byte <= 63) return 1;   /* DTLS */
  if (first_byte >= 64 && first_byte <= 79) return 2;   /* TURN ChannelData */
  if (first_byte >= 128 && first_byte <= 191) return 3; /* RTP/RTCP (reserved) */
  return -1;                                            /* Unknown */
}

#define XICE_DEMUX_STUN         0
#define XICE_DEMUX_DTLS         1
#define XICE_DEMUX_TURN_CHANNEL 2
#define XICE_DEMUX_RTP          3

#endif /* XP2P_ICE_PRIVATE_H */
