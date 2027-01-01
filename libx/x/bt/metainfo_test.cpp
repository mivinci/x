/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "test_helper.h"

#include <cstring>

#include <x/bt/metainfo.h>

TEST(BtMetainfo, FileCoordinatesAndDigests) {
  Sample sample;
  for (int kind = 0; kind < 4; ++kind) {
    const bool     v1   = kind != 1;
    const bool     v2   = kind != 0;
    const bool     tail = kind == 3;
    Metadata       meta(sample.torrent(v1, v2, tail));
    const xBtInfo *info = xBtMetainfoInfo(meta.value);
    ASSERT_NE(info, nullptr);
    ASSERT_EQ(info->length, 62000u);
    ASSERT_EQ(info->file_count, 2u);
    ASSERT_EQ(info->piece_count, v2 ? 3u : 2u);
    TestBytes raw(reinterpret_cast<const char *>(info->encoded), info->encoded_size);
    if (v1) EXPECT_EQ(std::memcmp(info->v1.bytes, sha1(raw).data(), 20), 0);
    if (v2) EXPECT_EQ(std::memcmp(info->v2.bytes, sha256(raw).data(), 32), 0);
    xBtRange range;
    ASSERT_EQ(xBtMapFile(meta.value, 1, 0, SIZE_MAX, &range), xErrno_Ok);
    EXPECT_EQ(range.piece, v2 ? 2u : 1u);
    EXPECT_EQ(range.begin, v2 ? 0u : 7232u);
    EXPECT_EQ(range.length, 22000u);
    ASSERT_EQ(xBtMapFile(meta.value, 1, 22001, 0, &range), xErrno_InvalidArg);
    xBtPiece piece;
    ASSERT_EQ(xBtMetainfoPiece(meta.value, 1, &piece), xErrno_Ok);
    EXPECT_EQ(piece.length, v2 ? 7232u : 29232u);
    EXPECT_EQ(piece.wire_length, v1 && v2 ? 32768u : piece.length);
    const auto data = sample.a.slice(32768) + (v2 ? "" : sample.b);
    xBtDigests out;
    ASSERT_EQ(xBtHashPiece(meta.value, 1, reinterpret_cast<const uint8_t *>(data.data()),
                           data.size(), &out),
              xErrno_Ok);
    if (v2) EXPECT_EQ(std::memcmp(out.v2, sample.layer.data() + 32, 32), 0);
    if (v1) {
      auto wire = data + TestBytes(piece.wire_length - data.size(), 0);
      EXPECT_EQ(std::memcmp(out.v1, sha1(wire).data(), 20), 0);
    }
    if (v2) {
      ASSERT_EQ(xBtMetainfoPiece(meta.value, 2, &piece), xErrno_Ok);
      EXPECT_EQ(piece.wire_length, tail ? 32768u : 22000u);
      EXPECT_EQ(piece.length, 22000u);
    }
  }
}

TEST(BtMetainfo, RejectsInconsistentLayersAndUnsafeLayouts) {
  Sample sample;
  auto   reject = [](const TestBytes &input) {
    xBtMetainfo meta = nullptr;
    EXPECT_EQ(
      xBtMetainfoParse(reinterpret_cast<const uint8_t *>(input.data()), input.size(), &meta),
      xErrno_InvalidArg);
    EXPECT_EQ(meta, nullptr);
    xBtMetainfoRelease(meta);
  };
  auto hybrid = sample.torrent(true, true);
  hybrid[hybrid.size() - 3] ^= 1;
  reject(hybrid);
  hybrid                            = sample.torrent(true, true);
  hybrid[hybrid.find("l1:Aee") + 3] = 'X';
  reject(hybrid);
  auto v1  = sample.torrent();
  auto pos = v1.find("l1:Bee") + 3;
  v1[pos]  = 'A';
  reject(v1);
  v1[pos] = '.';
  reject(v1);
  v1[pos] = '\0';
  reject(v1);
  reject(sample.torrent() + "e");
  reject("d4:infod6:lengthi0e4:name2:..12:piece lengthi1e6:pieces0:ee");
}
