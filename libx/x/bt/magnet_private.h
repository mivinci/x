/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBT_MAGNET_PRIVATE_H
#define XBT_MAGNET_PRIVATE_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/error.h>

#define BT_MAGNET_MAX_ITEMS 32u

/** String fields borrow one allocation owned by the parsed URI. */
typedef struct {
  int     has_v1;
  int     has_v2;
  uint8_t v1[20];
  uint8_t v2[32];
  char   *display_name;
  char   *trackers[BT_MAGNET_MAX_ITEMS];
  char   *peers[BT_MAGNET_MAX_ITEMS];
  size_t  tracker_count;
  size_t  peer_count;
  char   *storage;
  size_t  storage_size;
} BtMagnet;

/** Parse exactly len bytes of a magnet URI. On failure *out is zeroed and no
 * memory is allocated. On success the caller owns *out and must call
 * btMagnetFree. */
XCAPI_LOCAL(xErrno) btMagnetParse(const char *uri, size_t len, BtMagnet *out);
/** Wipe decoded strings and hashes, release storage, and zero *magnet. */
XCAPI_LOCAL(void) btMagnetFree(BtMagnet *magnet);

#endif // XBT_MAGNET_PRIVATE_H
