/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBASE_ENDIAN_PRIVATE_H
#define XBASE_ENDIAN_PRIVATE_H

#include <stdint.h>

static inline uint16_t xReadBe16(const uint8_t *data) {
  return (uint16_t)((uint16_t)data[0] << 8 | data[1]);
}

static inline void xWriteBe16(uint8_t *data, uint16_t value) {
  data[0] = (uint8_t)(value >> 8);
  data[1] = (uint8_t)value;
}

static inline uint32_t xReadBe32(const uint8_t *data) {
  return (uint32_t)xReadBe16(data) << 16 | xReadBe16(data + 2);
}

static inline void xWriteBe32(uint8_t *data, uint32_t value) {
  xWriteBe16(data, (uint16_t)(value >> 16));
  xWriteBe16(data + 2, (uint16_t)value);
}

static inline uint64_t xReadBe64(const uint8_t *data) {
  return (uint64_t)xReadBe32(data) << 32 | xReadBe32(data + 4);
}

static inline void xWriteBe64(uint8_t *data, uint64_t value) {
  xWriteBe32(data, (uint32_t)(value >> 32));
  xWriteBe32(data + 4, (uint32_t)value);
}

#endif // XBASE_ENDIAN_PRIVATE_H
