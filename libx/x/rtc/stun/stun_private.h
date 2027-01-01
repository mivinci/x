/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_STUN_STUN_PRIVATE_H
#define XRTC_STUN_STUN_PRIVATE_H

#include <string.h>

#include <x/rtc/ice.h>

#define RTC_STUN_HEADER 20
#define RTC_STUN_ID     12
#define RTC_STUN_COOKIE 0x2112a442U

enum {
  RTC_BINDING         = 0x0001,
  RTC_BINDING_SUCCESS = 0x0101,
  RTC_BINDING_ERROR   = 0x0111,
  RTC_USERNAME        = 0x0006,
  RTC_INTEGRITY       = 0x0008,
  RTC_ERROR_CODE      = 0x0009,
  RTC_XOR_MAPPED      = 0x0020,
  RTC_PRIORITY        = 0x0024,
  RTC_USE_CANDIDATE   = 0x0025,
  RTC_FINGERPRINT     = 0x8028,
  RTC_ICE_CONTROLLED  = 0x8029,
  RTC_ICE_CONTROLLING = 0x802a,
};

typedef struct {
  const uint8_t *data;
  size_t         size;
} StunAttr;

typedef struct {
  const uint8_t *data;
  size_t         end; /**< Attributes following MESSAGE-INTEGRITY are never exposed. */
  uint16_t       type;
  bool           fingerprint;
  const uint8_t *integrity;
} StunMessage;

typedef struct {
  uint8_t *data;
  size_t   size;
  size_t   capacity;
  xErrno   error;
} StunWriter;

static inline uint16_t stunGet16(const uint8_t *p) {
  return (uint16_t)((p[0] << 8) | p[1]);
}

static inline uint32_t stunGet32(const uint8_t *p) {
  return ((uint32_t)stunGet16(p) << 16) | stunGet16(p + 2);
}

static inline void stunPut16(uint8_t *p, uint16_t value) {
  p[0] = (uint8_t)(value >> 8);
  p[1] = (uint8_t)value;
}

static inline void stunPut32(uint8_t *p, uint32_t value) {
  stunPut16(p, (uint16_t)(value >> 16));
  stunPut16(p + 2, (uint16_t)value);
}

static inline bool stunIsPacket(const uint8_t *data, size_t size) {
  return size >= RTC_STUN_HEADER && (data[0] & 0xc0) == 0 && stunGet32(data + 4) == RTC_STUN_COOKIE;
}

XCAPI_LOCAL(bool) rtcStunParse(StunMessage *msg, const uint8_t *data, size_t size);
XCAPI_LOCAL(StunAttr) rtcStunFind(const StunMessage *msg, uint16_t type);
XCAPI_LOCAL(bool) rtcStunVerify(const StunMessage *msg, const uint8_t *key, size_t size);
XCAPI_LOCAL(bool) rtcStunAddress(const StunMessage *msg, uint16_t type, xRtcAddress *out);
XCAPI_LOCAL(int) rtcStunError(const StunMessage *msg);

XCAPI_LOCAL(void)
rtcStunBegin(StunWriter *w, uint8_t *data, size_t capacity, uint16_t type, const uint8_t *id);
XCAPI_LOCAL(void) rtcStunAdd(StunWriter *w, uint16_t type, const void *data, size_t size);
XCAPI_LOCAL(void) rtcStunAddAddress(StunWriter *w, uint16_t type, const xRtcAddress *addr);
XCAPI_LOCAL(xErrno) rtcStunFinish(StunWriter *w, const uint8_t *key, size_t key_size);

#endif /* XRTC_STUN_STUN_PRIVATE_H */
