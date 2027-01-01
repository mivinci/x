/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "metainfo_private.h"

#include <stdlib.h>
#include <string.h>

#include <x/crypto/sha1.h>
#include <x/crypto/sha256.h>

xErrno btHashPair(const uint8_t *left, const uint8_t *right, uint8_t *out) {
  uint8_t pair[64];
  memcpy(pair, left, 32);
  memcpy(pair + 32, right, 32);
  return xSha256(pair, sizeof(pair), out);
}

xErrno btZeroHash(uint32_t level, uint8_t *out) {
  memset(out, 0, 32);
  while (level--) {
    xErrno err = btHashPair(out, out, out);
    if (err) return err;
  }
  return xErrno_Ok;
}

// A missing subtree has a known hash at each layer. Only the right-hand path
// can be incomplete, so validation needs logarithmic scratch space.
static xErrno layerRoot(const uint8_t *hashes, uint32_t count, uint32_t width, uint32_t level,
                        uint8_t *out) {
  if (!count) return btZeroHash(level + btLog2(width), out);
  if (width == 1) {
    memcpy(out, hashes, 32);
    return xErrno_Ok;
  }
  uint32_t half = width / 2;
  uint32_t used = count < half ? count : half;
  uint8_t  left[32], right[32];
  xErrno   err = layerRoot(hashes, used, half, level, left);
  if (!err) err = layerRoot(hashes + used * 32, count - used, half, level, right);
  if (!err) err = btHashPair(left, right, out);
  return err;
}

xErrno btLayerRoot(const uint8_t *hashes, uint32_t count, uint32_t level, uint8_t *out) {
  return layerRoot(hashes, count, btPowerOfTwo(count), level, out);
}

xErrno btFoldLayer(uint8_t *hashes, uint32_t width) {
  for (uint32_t i = 0; i < width / 2; ++i) {
    xErrno err = btHashPair(hashes + 64 * i, hashes + 64 * i + 32, hashes + 32 * i);
    if (err) return err;
  }
  return xErrno_Ok;
}

xErrno btBlockHashes(const uint8_t *data, size_t len, uint8_t *out) {
  while (len) {
    size_t n   = len < XBT_BLOCK_SIZE ? len : XBT_BLOCK_SIZE;
    xErrno err = xSha256(data, n, out);
    if (err) return err;
    data += n;
    len -= n;
    out += 32;
  }
  return xErrno_Ok;
}

const uint8_t *btExpectedV2(const BtMeta *meta, uint32_t piece, xBtFileId file) {
  if (!meta->info.v2.kind) return NULL;
  const xBtFile *f = &meta->files[file];
  if (f->length <= meta->info.piece_length) return f->root;
  if (!meta->layers[file]) return NULL;
  return meta->layers[file] + 32 * (piece - f->offset / meta->info.piece_length);
}

static xErrno hashV1(const uint8_t *data, size_t len, size_t pad, uint8_t *out) {
  if (!pad) return xSha1(data, len, out);
  static const uint8_t zeros[4096] = {0};
  xSha1Ctx             ctx;
  xErrno               err = xSha1Init(&ctx);
  if (!err) err = xSha1Update(&ctx, data, len);
  while (!err && pad) {
    size_t n = pad < sizeof(zeros) ? pad : sizeof(zeros);
    err      = xSha1Update(&ctx, zeros, n);
    pad -= n;
  }
  return err ? err : xSha1Final(&ctx, out);
}

xErrno xBtHashPiece(xBtMetainfo handle, uint32_t index, const uint8_t *data, size_t len,
                    xBtDigests *out) {
  const BtMeta *meta = handle;
  xBtPiece      piece;
  if (!data || !out || xBtMetainfoPiece(handle, index, &piece) || len != piece.length)
    return xErrno_InvalidArg;
  memset(out, 0, sizeof(*out));
  if (meta->info.v1.kind) {
    xErrno err = hashV1(data, len, piece.wire_length - len, out->v1);
    if (err) return err;
  }
  if (!meta->info.v2.kind) return xErrno_Ok;

  // A single-piece file uses its own tree height. In a larger file even the
  // short last piece has to reach the file's piece layer.
  uint32_t width = meta->info.piece_length / XBT_BLOCK_SIZE;
  if (meta->files[piece.first_file].length <= meta->info.piece_length)
    width = btPowerOfTwo(btCeilDiv(len, XBT_BLOCK_SIZE));
  uint8_t *hashes = calloc(width, 32);
  if (!hashes) return xErrno_NoMemory;
  xErrno err = btBlockHashes(data, len, hashes);
  while (!err && width > 1) {
    err = btFoldLayer(hashes, width);
    width /= 2;
  }
  if (!err) memcpy(out->v2, hashes, 32);
  free(hashes);
  return err;
}
