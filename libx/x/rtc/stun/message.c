/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "stun_private.h"

#include <x/crypto/crc32.h>
#include <x/crypto/hmac_sha1.h>

#define FINGERPRINT_XOR 0x5354554eU

static size_t padded(size_t length) {
  return (length + 3) & ~(size_t)3;
}

bool rtcStunParse(StunMessage *msg, const uint8_t *data, size_t size) {
  if (!stunIsPacket(data, size) || (size & 3) || size != RTC_STUN_HEADER + stunGet16(data + 2))
    return false;
  *msg = (StunMessage){.data = data, .type = stunGet16(data), .end = size};
  for (size_t pos = RTC_STUN_HEADER; pos < size;) {
    uint16_t type   = stunGet16(data + pos);
    size_t   length = stunGet16(data + pos + 2);
    size_t   next   = pos + 4 + padded(length);
    if (next > size) return false;
    if (type == RTC_INTEGRITY) {
      if (length != 20 || msg->integrity) return false;
      msg->integrity = data + pos + 4;
      msg->end       = pos;
    } else if (type == RTC_FINGERPRINT) {
      if (length != 4 || next != size ||
          stunGet32(data + pos + 4) != (xCrc32(data, pos) ^ FINGERPRINT_XOR))
        return false;
      msg->fingerprint = true;
      if (!msg->integrity) msg->end = pos;
    }
    pos = next;
  }
  return true;
}

StunAttr rtcStunFind(const StunMessage *msg, uint16_t type) {
  for (size_t pos = RTC_STUN_HEADER; pos < msg->end;) {
    uint16_t length = stunGet16(msg->data + pos + 2);
    if (stunGet16(msg->data + pos) == type) return (StunAttr){msg->data + pos + 4, length};
    pos += 4 + padded(length);
  }
  return (StunAttr){0};
}

bool rtcStunVerify(const StunMessage *msg, const uint8_t *key, size_t size) {
  if (!msg->integrity) return false;
  // The HMAC covers the bytes before its attribute, with a length that
  // includes the attribute but excludes any trailing fingerprint.
  uint8_t header[4];
  memcpy(header, msg->data, 2);
  stunPut16(header + 2, (uint16_t)(msg->end + 24 - RTC_STUN_HEADER));
  xHmacCtx ctx;
  uint8_t  digest[20];
  if (xHmacInit(&ctx, &xHashVtableSha1, key, size) != xErrno_Ok) return false;
  if (xHmacUpdate(&ctx, header, sizeof(header)) != xErrno_Ok ||
      xHmacUpdate(&ctx, msg->data + 4, msg->end - 4) != xErrno_Ok) {
    xHmacFinal(&ctx, NULL);
    return false;
  }
  if (xHmacFinal(&ctx, digest) != xErrno_Ok) return false;
  volatile uint8_t difference = 0;
  for (size_t i = 0; i < sizeof(digest); ++i)
    difference |= digest[i] ^ msg->integrity[i];
  return difference == 0;
}

bool rtcStunAddress(const StunMessage *msg, uint16_t type, xRtcAddress *out) {
  StunAttr address = rtcStunFind(msg, type);
  if (address.size < 4) return false;
  uint8_t family = address.data[1];
  if (!((family == 1 && address.size == 8) || (family == 2 && address.size == 20))) return false;
  *out = (xRtcAddress){.family = family == 1 ? 4 : 6,
                       .port   = stunGet16(address.data + 2) ^ (RTC_STUN_COOKIE >> 16)};
  for (size_t i = 0; i < address.size - 4; ++i)
    out->ip[i] = address.data[i + 4] ^ msg->data[i + 4];
  return true;
}

int rtcStunError(const StunMessage *msg) {
  StunAttr code = rtcStunFind(msg, RTC_ERROR_CODE);
  if (code.size < 4 || code.data[3] >= 100) return 0;
  return 100 * (code.data[2] & 7) + code.data[3];
}

void rtcStunBegin(StunWriter *w, uint8_t *data, size_t capacity, uint16_t type, const uint8_t *id) {
  *w = (StunWriter){.data = data, .size = RTC_STUN_HEADER, .capacity = capacity};
  if (capacity < RTC_STUN_HEADER) {
    w->error = xErrno_InvalidArg;
    return;
  }
  stunPut16(data, type);
  stunPut16(data + 2, 0);
  stunPut32(data + 4, RTC_STUN_COOKIE);
  memcpy(data + 8, id, RTC_STUN_ID);
}

void rtcStunAdd(StunWriter *w, uint16_t type, const void *data, size_t size) {
  if (w->error) return;
  if (size > UINT16_MAX || 4 + padded(size) > w->capacity - w->size ||
      w->size + 4 + padded(size) - RTC_STUN_HEADER > UINT16_MAX) {
    w->error = xErrno_InvalidArg;
    return;
  }
  uint8_t *attr = w->data + w->size;
  stunPut16(attr, type);
  stunPut16(attr + 2, (uint16_t)size);
  if (size) memcpy(attr + 4, data, size);
  memset(attr + 4 + size, 0, padded(size) - size);
  w->size += 4 + padded(size);
  stunPut16(w->data + 2, (uint16_t)(w->size - RTC_STUN_HEADER));
}

void rtcStunAddAddress(StunWriter *w, uint16_t type, const xRtcAddress *addr) {
  if (w->error) return;
  uint8_t data[20] = {0};
  size_t  size     = addr->family == 4 ? 4 : 16;
  data[1]          = addr->family == 4 ? 1 : 2;
  stunPut16(data + 2, addr->port ^ (RTC_STUN_COOKIE >> 16));
  for (size_t i = 0; i < size; ++i)
    data[4 + i] = addr->ip[i] ^ w->data[4 + i];
  rtcStunAdd(w, type, data, 4 + size);
}

xErrno rtcStunFinish(StunWriter *w, const uint8_t *key, size_t key_size) {
  if (key) {
    size_t        pos       = w->size;
    const uint8_t empty[20] = {0};
    rtcStunAdd(w, RTC_INTEGRITY, empty, sizeof(empty));
    if (w->error) return w->error;
    xErrno err = xHmacSha1(key, key_size, w->data, pos, w->data + pos + 4);
    if (err) return err;
  }
  uint32_t zero = 0;
  size_t   pos  = w->size;
  rtcStunAdd(w, RTC_FINGERPRINT, &zero, sizeof(zero));
  if (w->error) return w->error;
  stunPut32(w->data + pos + 4, xCrc32(w->data, pos) ^ FINGERPRINT_XOR);
  return xErrno_Ok;
}
