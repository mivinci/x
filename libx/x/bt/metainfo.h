/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBT_METAINFO_H
#define XBT_METAINFO_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>

/** Immutable, reference counted. The backing bytes of every borrowed field
 * remain valid until the last reference is released, including across threads. */
XDEF_HANDLE(xBtMetainfo);
typedef uint32_t xBtFileId;

#define XBT_BLOCK_SIZE   16384u
#define XBT_MAX_METADATA (16u * 1024u * 1024u)
#define XBT_MAX_PIECES   1048576u
#define XBT_MAX_FILES    65536u
#define XBT_MAX_PATH     4095u

XDEF_ENUM(xBtHashKind){
  xBtHashKind_V1 = 1,
  xBtHashKind_V2 = 2,
};

XDEF_STRUCT(xBtInfoHash) {
  xBtHashKind kind;
  uint8_t     bytes[32]; /**< Only the first 20 bytes participate in v1 comparisons. */
};

XDEF_STRUCT(xBtInfo) {
  const char    *name;
  uint64_t       length; /**< Real bytes, excluding padding and alignment gaps. */
  uint32_t       file_count;
  uint32_t       piece_length;
  uint32_t       piece_count;
  bool           multi_file;
  bool           private_torrent;
  xBtInfoHash    v1; /**< kind == 0 if absent. */
  xBtInfoHash    v2;
  const uint8_t *encoded; /**< Original bencoded info dictionary. */
  size_t         encoded_size;
  size_t         tracker_count;
};

XDEF_STRUCT(xBtFile) {
  const char    *path;   /**< Relative path, using '/' between components. */
  uint64_t       offset; /**< Logical coordinate of the first byte. */
  uint64_t       length;
  const uint8_t *root; /**< 32-byte v2 file root or NULL. */
};

XDEF_STRUCT(xBtPiece) {
  uint32_t  length;      /**< Real bytes. */
  uint32_t  wire_length; /**< Includes any explicit zero padding. */
  xBtFileId first_file;
};

XDEF_STRUCT(xBtRange) {
  uint32_t piece;
  uint32_t begin;
  uint32_t length;
};

XDEF_STRUCT(xBtDigests) {
  uint8_t v1[20];
  uint8_t v2[32];
};

/** Parse and copy a complete .torrent, including verification of v2 layers.
 * On success the caller owns one reference. A malformed input leaves *out NULL. */
XCAPI(xErrno)          xBtMetainfoParse(const uint8_t *data, size_t len, xBtMetainfo *out);
XCAPI(void)            xBtMetainfoRetain(xBtMetainfo meta);
XCAPI(void)            xBtMetainfoRelease(xBtMetainfo meta);
XCAPI(const xBtInfo *) xBtMetainfoInfo(xBtMetainfo meta);
XCAPI(const xBtFile *) xBtMetainfoFile(xBtMetainfo meta, xBtFileId id);
XCAPI(const char *)    xBtMetainfoTracker(xBtMetainfo meta, size_t index, uint32_t *tier);
XCAPI(xErrno)          xBtMetainfoPiece(xBtMetainfo meta, uint32_t index, xBtPiece *out);
/** Map the available prefix of a file range, clipped to one piece. */
XCAPI(xErrno) xBtMapFile(xBtMetainfo meta, xBtFileId file, uint64_t offset, size_t len,
                         xBtRange *out);
/** Compute the required digests of one real piece. Explicit padding is implicit
 * in this call. Safe to invoke on a worker holding the metadata and input. */
XCAPI(xErrno) xBtHashPiece(xBtMetainfo meta, uint32_t piece, const uint8_t *data, size_t len,
                           xBtDigests *out);

#endif // XBT_METAINFO_H
