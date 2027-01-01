/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "datachannel_private.h"

#include <string.h>

#define DCEP_OPEN       0x03
#define DCEP_ACK        0x02
#define DCEP_OPEN_FIXED 12

static uint16_t dcepGet16(const uint8_t *data) {
  return (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
}

static uint32_t dcepGet32(const uint8_t *data) {
  return ((uint32_t)dcepGet16(data) << 16) | dcepGet16(data + 2);
}

static void dcepPut16(uint8_t *data, uint16_t value) {
  data[0] = (uint8_t)(value >> 8);
  data[1] = (uint8_t)value;
}

static void dcepPut32(uint8_t *data, uint32_t value) {
  dcepPut16(data, (uint16_t)(value >> 16));
  dcepPut16(data + 2, (uint16_t)value);
}

// Reject overlong encodings, surrogate code points and values above U+10FFFF.
bool rtcDcValidUtf8(const uint8_t *data, size_t size) {
  for (size_t i = 0; i < size;) {
    uint8_t first = data[i++];
    if (first < 0x80) continue;
    if (first < 0xc2 || first > 0xf4) return false;
    size_t count = first < 0xe0 ? 1 : (first < 0xf0 ? 2 : 3);
    if (count > size - i) return false;
    if ((first == 0xe0 && data[i] < 0xa0) || (first == 0xed && data[i] >= 0xa0) ||
        (first == 0xf0 && data[i] < 0x90) || (first == 0xf4 && data[i] >= 0x90))
      return false;
    while (count--) {
      if ((data[i++] & 0xc0) != 0x80) return false;
    }
  }
  return true;
}

static bool dcepTextSize(const char *text, size_t capacity, size_t *size) {
  const char *end = memchr(text, 0, capacity);
  if (!end) return false;
  *size = (size_t)(end - text);
  return rtcDcValidUtf8((const uint8_t *)text, *size);
}

xErrno rtcDcepEncodeOpen(const xRtcDcChannelOptions *options, uint8_t *data, size_t capacity,
                         size_t *size) {
  if (!options || !data || !size) return xErrno_InvalidArg;
  size_t label, protocol;
  if (!dcepTextSize(options->label, sizeof(options->label), &label) ||
      !dcepTextSize(options->protocol, sizeof(options->protocol), &protocol))
    return xErrno_InvalidArg;
  xRtcDcReliability mode = options->reliability.mode;
  if (mode < xRtcDcReliability_Reliable || mode > xRtcDcReliability_MaxLifetimeMs)
    return xErrno_InvalidArg;
  *size = DCEP_OPEN_FIXED + label + protocol;
  if (capacity < *size) return xErrno_Again;

  // The three policy values occupy the low bits of the RFC 8832 channel type.
  data[0] = DCEP_OPEN;
  data[1] = (uint8_t)(mode | (options->ordered ? 0 : 0x80));
  dcepPut16(data + 2, 256); // WebRTC low priority.
  dcepPut32(data + 4, mode == xRtcDcReliability_Reliable ? 0 : options->reliability.value);
  dcepPut16(data + 8, (uint16_t)label);
  dcepPut16(data + 10, (uint16_t)protocol);
  memcpy(data + DCEP_OPEN_FIXED, options->label, label);
  memcpy(data + DCEP_OPEN_FIXED + label, options->protocol, protocol);
  return xErrno_Ok;
}

xErrno rtcDcepDecodeOpen(const uint8_t *data, size_t size, xRtcDcChannelOptions *out) {
  if (!data || !out || size < DCEP_OPEN_FIXED || data[0] != DCEP_OPEN) return xErrno_InvalidArg;
  xRtcDcReliability mode     = data[1] & 0x7f;
  size_t            label    = dcepGet16(data + 8);
  size_t            protocol = dcepGet16(data + 10);
  if (mode > xRtcDcReliability_MaxLifetimeMs || label > XRTC_DC_LABEL_MAX ||
      protocol > XRTC_DC_PROTOCOL_MAX || DCEP_OPEN_FIXED + label + protocol != size)
    return xErrno_InvalidArg;
  const uint8_t *text = data + DCEP_OPEN_FIXED;
  if (memchr(text, 0, label + protocol) || !rtcDcValidUtf8(text, label) ||
      !rtcDcValidUtf8(text + label, protocol))
    return xErrno_InvalidArg;

  *out                  = (xRtcDcChannelOptions){0};
  out->ordered          = (data[1] & 0x80) == 0;
  out->reliability.mode = mode;
  if (mode != xRtcDcReliability_Reliable) out->reliability.value = dcepGet32(data + 4);
  memcpy(out->label, text, label);
  memcpy(out->protocol, text + label, protocol);
  return xErrno_Ok;
}

bool rtcDcepIsAck(const uint8_t *data, size_t size) {
  return data && size == 1 && data[0] == DCEP_ACK;
}

void rtcDcepEncodeAck(uint8_t ack[1]) {
  ack[0] = DCEP_ACK;
}
