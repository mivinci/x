/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBT_METAINFO_PRIVATE_H
#define XBT_METAINFO_PRIVATE_H

#include "bencode_private.h"

#include <string.h>

#include <x/bt/metainfo.h>

#define BT_TRACKERS  32
#define BT_MAX_URL   4096
#define BT_MAX_PIECE (64u * 1024u * 1024u)

typedef struct {
  char    *url;
  uint32_t tier;
} BtTrackerUrl;

typedef struct {
  unsigned        refs;
  xBtInfo         info;
  xBtFile        *files;
  const uint8_t **layers;
  const uint8_t  *pieces;
  BtTrackerUrl    trackers[BT_TRACKERS];
  uint64_t        extent;
  uint8_t        *bytes;
} BtMeta;

static inline uint32_t btCeilDiv(uint64_t n, uint32_t d) {
  return (uint32_t)(n / d + (n % d != 0));
}

static inline uint32_t btPowerOfTwo(uint32_t n) {
  uint32_t result = 1;
  while (result < n)
    result <<= 1;
  return result;
}

static inline uint32_t btLog2(uint32_t power) {
  uint32_t n = 0;
  while (power > 1) {
    ++n;
    power >>= 1;
  }
  return n;
}

static inline int btHashEqual(const xBtInfoHash *a, const xBtInfoHash *b) {
  return a->kind && a->kind == b->kind &&
         !memcmp(a->bytes, b->bytes, a->kind == xBtHashKind_V1 ? 20 : 32);
}

XCAPI_LOCAL(xErrno) btParseInfo(const uint8_t *data, size_t len, xBtMetainfo *out);
XCAPI_LOCAL(xErrno) btHashPair(const uint8_t *left, const uint8_t *right, uint8_t *out);
XCAPI_LOCAL(xErrno) btZeroHash(uint32_t level, uint8_t *out);
XCAPI_LOCAL(xErrno)
btLayerRoot(const uint8_t *hashes, uint32_t count, uint32_t level, uint8_t *out);
XCAPI_LOCAL(xErrno) btBlockHashes(const uint8_t *data, size_t len, uint8_t *out);
XCAPI_LOCAL(xErrno) btFoldLayer(uint8_t *hashes, uint32_t width);
XCAPI_LOCAL(const uint8_t *) btExpectedV2(const BtMeta *meta, uint32_t piece, xBtFileId file);

#endif // XBT_METAINFO_PRIVATE_H
