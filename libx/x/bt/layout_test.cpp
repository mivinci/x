/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "test_helper.h"

#include <algorithm>
#include <cstring>

#include <x/bt/metainfo.h>

namespace {

TestBytes torrent(const TestBytes &info, const TestBytes &outer = "") {
  return "d" + outer + "4:info" + info + "e";
}

// BEP 52 requires the top-level piece layers dictionary even when empty.
TestBytes v2Torrent(const TestBytes &info, const TestBytes &layers = "de",
                    const TestBytes &outer = "") {
  return "d" + outer + "4:info" + info + "12:piece layers" + layers + "e";
}

TestBytes v1Info(const TestBytes &body, const TestBytes &pieces) {
  return "d" + body + "4:name4:demo12:piece lengthi16384e6:pieces" + encoded(pieces) + "e";
}

TestBytes v1Entry(const TestBytes &path, uint64_t length, bool pad = false) {
  TestBytes out = "d";
  if (pad) out += "4:attr1:p";
  out += "6:lengthi" + TestBytes::decimal(length) + "e";
  if (!pad) {
    out += "4:pathl";
    size_t at = 0;
    while (at <= path.size()) {
      const char *slash_at = std::strchr(path.data() + at, '/');
      size_t      slash    = slash_at ? static_cast<size_t>(slash_at - path.data()) : XSTRING_NONE;
      TestBytes   part     = path.slice(at, slash == XSTRING_NONE ? slash : slash - at);
      out += encoded(part);
      if (slash == XSTRING_NONE) break;
      at = slash + 1;
    }
    out += "e";
  }
  return out + "e";
}

TestBytes sha1Pieces(const TestBytes &data, size_t piece_length) {
  TestBytes out;
  for (size_t i = 0; i < data.size(); i += piece_length)
    out += sha1(data.slice(i, piece_length));
  return out;
}

TestBytes foldHashes(TestBytes level) {
  while (level.size() > 32) {
    TestBytes next;
    for (size_t i = 0; i < level.size(); i += 64)
      next += sha256(level.slice(i, 64));
    level = next;
  }
  return level;
}

TestBytes v2FileRoot(const TestBytes &data, size_t piece_length) {
  const size_t blocks = piece_length / XBT_BLOCK_SIZE;
  TestBytes    layer;
  for (size_t i = 0; i < data.size(); i += piece_length) {
    TestBytes leaves;
    for (size_t b = 0; b < blocks; ++b) {
      size_t at = i + b * XBT_BLOCK_SIZE;
      leaves += at < data.size() ? sha256(data.slice(at, XBT_BLOCK_SIZE)) : TestBytes(32, '\0');
    }
    layer += foldHashes(leaves);
  }
  size_t width = 1;
  while (width < layer.size() / 32)
    width <<= 1;
  while (layer.size() < width * 32)
    layer += TestBytes(32, '\0');
  return foldHashes(layer);
}

TestBytes v2Entry(const TestBytes &name, const TestBytes &data, size_t piece_length,
                  bool with_root = true) {
  TestBytes out = encoded(name) + "d0:d6:lengthi" + TestBytes::decimal(data.size()) + "e";
  if (with_root) out += "11:pieces root32:" + v2FileRoot(data, piece_length);
  return out + "ee";
}

TestBytes v2Info(uint64_t piece_length, const TestBytes &tree) {
  return "d9:file tree" + tree + "12:meta versioni2e4:name4:demo12:piece lengthi" +
         TestBytes::decimal(piece_length) + "ee";
}

TestBytes pattern(size_t length, int seed) {
  TestBytes data(length, '\0');
  for (size_t i = 0; i < length; ++i)
    data[i] = static_cast<char>(i * seed + i / 17);
  return data;
}

void expectReject(const TestBytes &bytes) {
  xBtMetainfo meta = nullptr;
  EXPECT_EQ(xBtMetainfoParse(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), &meta),
            xErrno_InvalidArg);
  EXPECT_EQ(meta, nullptr);
  xBtMetainfoRelease(meta);
}

void expectRange(xBtMetainfo meta, xBtFileId file, uint64_t offset, size_t len, uint32_t piece,
                 uint32_t begin, uint32_t length) {
  xBtRange range;
  ASSERT_EQ(xBtMapFile(meta, file, offset, len, &range), xErrno_Ok);
  EXPECT_EQ(range.piece, piece);
  EXPECT_EQ(range.begin, begin);
  EXPECT_EQ(range.length, length);
}

void expectV2Hash(xBtMetainfo meta, uint32_t piece, const TestBytes &data,
                  const TestBytes &digest) {
  xBtDigests out;
  ASSERT_EQ(
    xBtHashPiece(meta, piece, reinterpret_cast<const uint8_t *>(data.data()), data.size(), &out),
    xErrno_Ok);
  EXPECT_EQ(std::memcmp(out.v2, digest.data(), 32), 0);
  EXPECT_EQ(TestBytes(reinterpret_cast<const char *>(out.v1), sizeof(out.v1)), TestBytes(20, '\0'));
}

// SHA-1 of a wire piece with any implicit zero padding appended.
void expectV1Hash(xBtMetainfo meta, uint32_t piece, const TestBytes &data) {
  xBtPiece info;
  ASSERT_EQ(xBtMetainfoPiece(meta, piece, &info), xErrno_Ok);
  ASSERT_GE(info.wire_length, data.size());
  TestBytes  wire = data + TestBytes(info.wire_length - data.size(), '\0');
  xBtDigests out;
  ASSERT_EQ(
    xBtHashPiece(meta, piece, reinterpret_cast<const uint8_t *>(data.data()), data.size(), &out),
    xErrno_Ok);
  EXPECT_EQ(std::memcmp(out.v1, sha1(wire).data(), 20), 0);
  EXPECT_EQ(TestBytes(reinterpret_cast<const char *>(out.v2), sizeof(out.v2)), TestBytes(32, '\0'));
}

} // namespace

TEST(BtLayout, V1SingleFile) {
  const TestBytes data   = pattern(20000, 3);
  const TestBytes pieces = sha1Pieces(data, XBT_BLOCK_SIZE);
  const TestBytes info   = v1Info("6:lengthi20000e", pieces);
  Metadata        m(torrent(info));
  const xBtInfo  *head = xBtMetainfoInfo(m.value);
  ASSERT_NE(head, nullptr);
  EXPECT_EQ(head->length, 20000u);
  EXPECT_EQ(head->file_count, 1u);
  EXPECT_EQ(head->piece_length, XBT_BLOCK_SIZE);
  EXPECT_EQ(head->piece_count, 2u);
  EXPECT_FALSE(head->multi_file);
  EXPECT_FALSE(head->private_torrent);
  EXPECT_EQ(head->v1.kind, xBtHashKind_V1);
  EXPECT_EQ(head->v2.kind, 0);
  EXPECT_EQ(head->encoded_size, info.size());
  EXPECT_EQ(std::memcmp(head->encoded, info.data(), info.size()), 0);
  EXPECT_EQ(std::memcmp(head->v1.bytes, sha1(info).data(), 20), 0);

  const xBtFile *file = xBtMetainfoFile(m.value, 0);
  ASSERT_NE(file, nullptr);
  EXPECT_STREQ(file->path, "demo");
  EXPECT_EQ(file->offset, 0u);
  EXPECT_EQ(file->length, 20000u);
  EXPECT_EQ(file->root, nullptr);
  EXPECT_EQ(xBtMetainfoFile(m.value, 1), nullptr);

  xBtPiece piece;
  ASSERT_EQ(xBtMetainfoPiece(m.value, 0, &piece), xErrno_Ok);
  EXPECT_EQ(piece.length, XBT_BLOCK_SIZE);
  EXPECT_EQ(piece.wire_length, XBT_BLOCK_SIZE);
  EXPECT_EQ(piece.first_file, 0u);
  ASSERT_EQ(xBtMetainfoPiece(m.value, 1, &piece), xErrno_Ok);
  EXPECT_EQ(piece.length, 3616u);
  EXPECT_EQ(piece.wire_length, 3616u);
  EXPECT_EQ(piece.first_file, 0u);
  EXPECT_EQ(xBtMetainfoPiece(m.value, 2, &piece), xErrno_InvalidArg);

  expectRange(m.value, 0, 0, SIZE_MAX, 0, 0, XBT_BLOCK_SIZE);
  expectRange(m.value, 0, XBT_BLOCK_SIZE, SIZE_MAX, 1, 0, 3616);
  expectRange(m.value, 0, 20000, SIZE_MAX, 1, 3616, 0);
  expectV1Hash(m.value, 0, data.slice(0, XBT_BLOCK_SIZE));
  expectV1Hash(m.value, 1, data.slice(XBT_BLOCK_SIZE));
}

TEST(BtLayout, V1EmptyFileBetweenNonEmptyFiles) {
  const size_t    piece = XBT_BLOCK_SIZE;
  const TestBytes a     = pattern(20000, 3);
  const TestBytes b     = pattern(10000, 5);
  const size_t    pad   = piece - a.size() % piece;
  const TestBytes files = "l" + v1Entry("d/A", a.size()) + v1Entry("", pad, true) +
                          v1Entry("d/empty", 0) + v1Entry("d/B", b.size()) +
                          v1Entry("d/tail_empty", 0) + "e";
  const TestBytes pieces = sha1Pieces(a + TestBytes(pad, '\0') + b, piece);
  Metadata        m(torrent(v1Info("5:files" + files, pieces)));
  const xBtInfo  *head = xBtMetainfoInfo(m.value);
  ASSERT_NE(head, nullptr);
  EXPECT_EQ(head->length, 30000u);
  EXPECT_EQ(head->file_count, 4u);
  EXPECT_EQ(head->piece_count, 3u);
  EXPECT_TRUE(head->multi_file);

  struct Expected {
    const char *path;
    uint64_t    offset;
    uint64_t    length;
  };
  const Expected expected[] = {
    {"d/A", 0, 20000},
    {"d/empty", 32768, 0},
    {"d/B", 32768, 10000},
    {"d/tail_empty", 42768, 0},
  };
  for (uint32_t id = 0; id < 4; ++id) {
    const xBtFile *file = xBtMetainfoFile(m.value, id);
    ASSERT_NE(file, nullptr);
    EXPECT_STREQ(file->path, expected[id].path);
    EXPECT_EQ(file->offset, expected[id].offset);
    EXPECT_EQ(file->length, expected[id].length);
    EXPECT_EQ(file->root, nullptr);
  }
  expectRange(m.value, 0, 10000, SIZE_MAX, 0, 10000, 6384);
  expectRange(m.value, 1, 0, SIZE_MAX, 2, 0, 0);
  expectRange(m.value, 2, 0, SIZE_MAX, 2, 0, 10000);
  expectRange(m.value, 3, 0, SIZE_MAX, 2, 10000, 0);

  xBtPiece piece_info;
  ASSERT_EQ(xBtMetainfoPiece(m.value, 1, &piece_info), xErrno_Ok);
  EXPECT_EQ(piece_info.length, 3616u);
  EXPECT_EQ(piece_info.wire_length, piece);
  EXPECT_EQ(piece_info.first_file, 0u);
  ASSERT_EQ(xBtMetainfoPiece(m.value, 2, &piece_info), xErrno_Ok);
  EXPECT_EQ(piece_info.length, 10000u);
  EXPECT_EQ(piece_info.wire_length, 10000u);
  EXPECT_EQ(piece_info.first_file, 2u);
  expectV1Hash(m.value, 1, a.slice(piece));
  expectV1Hash(m.value, 2, b);
}

TEST(BtLayout, V2EmptyFileBetweenNonEmptyFiles) {
  const size_t    piece = XBT_BLOCK_SIZE;
  const TestBytes a     = pattern(10000, 3);
  const TestBytes b     = pattern(5000, 5);
  const TestBytes tree  = "d" + v2Entry("A", a, piece) + v2Entry("A_empty", "", piece, false) +
                         v2Entry("B", b, piece) + "e";
  Metadata       m(v2Torrent(v2Info(piece, tree)));
  const xBtInfo *head = xBtMetainfoInfo(m.value);
  ASSERT_NE(head, nullptr);
  EXPECT_EQ(head->length, 15000u);
  EXPECT_EQ(head->file_count, 3u);
  EXPECT_EQ(head->piece_count, 2u);
  EXPECT_TRUE(head->multi_file);
  EXPECT_EQ(head->v1.kind, 0);
  EXPECT_EQ(head->v2.kind, xBtHashKind_V2);

  const xBtFile *empty = xBtMetainfoFile(m.value, 1);
  ASSERT_NE(empty, nullptr);
  EXPECT_STREQ(empty->path, "A_empty");
  EXPECT_EQ(empty->offset, a.size());
  EXPECT_EQ(empty->length, 0u);
  EXPECT_EQ(empty->root, nullptr);
  const xBtFile *second = xBtMetainfoFile(m.value, 2);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(second->offset, piece);
  EXPECT_EQ(second->length, b.size());

  expectRange(m.value, 1, 0, SIZE_MAX, 0, static_cast<uint32_t>(a.size()), 0);
  expectRange(m.value, 2, 0, SIZE_MAX, 1, 0, static_cast<uint32_t>(b.size()));
  xBtPiece piece_info;
  ASSERT_EQ(xBtMetainfoPiece(m.value, 1, &piece_info), xErrno_Ok);
  EXPECT_EQ(piece_info.length, b.size());
  EXPECT_EQ(piece_info.wire_length, b.size());
  EXPECT_EQ(piece_info.first_file, 2u);
  expectV2Hash(m.value, 0, a, sha256(a));
  expectV2Hash(m.value, 1, b, sha256(b));
}

TEST(BtLayout, OnePieceSpansThreeFiles) {
  const size_t    piece = XBT_BLOCK_SIZE;
  const TestBytes a     = pattern(5000, 3);
  const TestBytes b     = pattern(6000, 5);
  const TestBytes c     = pattern(7000, 7);
  const TestBytes files =
    "l" + v1Entry("A", a.size()) + v1Entry("B", b.size()) + v1Entry("C", c.size()) + "e";
  const TestBytes all    = a + b + c;
  const TestBytes pieces = sha1Pieces(all, piece);
  Metadata        m(torrent(v1Info("5:files" + files, pieces)));
  const xBtInfo  *head = xBtMetainfoInfo(m.value);
  ASSERT_NE(head, nullptr);
  EXPECT_EQ(head->length, 18000u);
  EXPECT_EQ(head->file_count, 3u);
  EXPECT_EQ(head->piece_count, 2u);

  EXPECT_EQ(xBtMetainfoFile(m.value, 0)->offset, 0u);
  EXPECT_EQ(xBtMetainfoFile(m.value, 1)->offset, 5000u);
  EXPECT_EQ(xBtMetainfoFile(m.value, 2)->offset, 11000u);
  expectRange(m.value, 0, 0, SIZE_MAX, 0, 0, 5000);
  expectRange(m.value, 1, 0, SIZE_MAX, 0, 5000, 6000);
  expectRange(m.value, 2, 0, SIZE_MAX, 0, 11000, 5384);
  expectRange(m.value, 2, 5384, SIZE_MAX, 1, 0, 1616);

  xBtPiece info;
  ASSERT_EQ(xBtMetainfoPiece(m.value, 0, &info), xErrno_Ok);
  EXPECT_EQ(info.length, piece);
  EXPECT_EQ(info.wire_length, piece);
  EXPECT_EQ(info.first_file, 0u);
  ASSERT_EQ(xBtMetainfoPiece(m.value, 1, &info), xErrno_Ok);
  EXPECT_EQ(info.length, 1616u);
  EXPECT_EQ(info.wire_length, 1616u);
  EXPECT_EQ(info.first_file, 2u);
  expectV1Hash(m.value, 0, all.slice(0, piece));
  expectV1Hash(m.value, 1, all.slice(piece));
}

TEST(BtLayout, MapFileWithSizeMaxClipsToFileAndPiece) {
  const size_t    piece = XBT_BLOCK_SIZE;
  const TestBytes files =
    "l" + v1Entry("A", 10000) + v1Entry("B", 20000) + v1Entry("C", 5000) + "e";
  const TestBytes pieces = sha1Pieces(TestBytes(35000, '\0'), piece);
  Metadata        m(torrent(v1Info("5:files" + files, pieces)));
  const xBtInfo  *head = xBtMetainfoInfo(m.value);
  ASSERT_NE(head, nullptr);
  ASSERT_EQ(head->piece_length, piece);
  ASSERT_EQ(head->file_count, 3u);

  for (xBtFileId id = 0; id < head->file_count; ++id) {
    const xBtFile *file = xBtMetainfoFile(m.value, id);
    ASSERT_NE(file, nullptr);
    for (uint64_t offset = 0; offset <= file->length; ++offset) {
      uint64_t pos            = file->offset + offset;
      uint32_t expected_piece = static_cast<uint32_t>(pos / piece);
      uint32_t begin          = static_cast<uint32_t>(pos % piece);
      uint64_t avail          = std::min<uint64_t>(file->length - offset, piece - begin);
      xBtRange range;
      ASSERT_EQ(xBtMapFile(m.value, id, offset, SIZE_MAX, &range), xErrno_Ok);
      ASSERT_EQ(range.piece, expected_piece);
      ASSERT_EQ(range.begin, begin);
      ASSERT_EQ(range.length, static_cast<uint32_t>(avail));
    }
    xBtRange range;
    EXPECT_EQ(xBtMapFile(m.value, id, file->length + 1, SIZE_MAX, &range), xErrno_InvalidArg);
  }
}

TEST(BtLayout, RejectsAncestorPathConflict) {
  const TestBytes pieces = sha1Pieces(TestBytes(200, 'x'), XBT_BLOCK_SIZE);
  auto            make   = [&](const TestBytes &entries) {
    return torrent(v1Info("5:filesl" + entries + "e", pieces));
  };
  expectReject(make(v1Entry("A", 100) + v1Entry("A/B", 100)));
  expectReject(make(v1Entry("A/B", 100) + v1Entry("A/B/C", 100)));

  Metadata ok(make(v1Entry("A/B", 100) + v1Entry("A/C", 100)));
  ASSERT_NE(xBtMetainfoInfo(ok.value), nullptr);
  EXPECT_EQ(xBtMetainfoInfo(ok.value)->file_count, 2u);
}

TEST(BtLayout, RejectsV1DigestCountAndOversizedLength) {
  const TestBytes data   = pattern(20000, 3);
  const TestBytes pieces = sha1Pieces(data, XBT_BLOCK_SIZE);
  expectReject(torrent(v1Info("6:lengthi20000e", pieces.slice(0, 20))));
  expectReject(torrent(v1Info("6:lengthi20000e", pieces + sha1("extra"))));
  const uint64_t max_length = static_cast<uint64_t>(XBT_MAX_PIECES) * XBT_BLOCK_SIZE + 1;
  expectReject(
    torrent(v1Info("6:lengthi" + TestBytes::decimal(max_length) + "e", pieces.slice(0, 20))));
  const uint64_t illegal_piece = 64u * 1024u * 1024u + 1;
  expectReject(torrent("d6:lengthi1e4:name4:demo12:piece lengthi" +
                       TestBytes::decimal(illegal_piece) + "e6:pieces20:" + pieces.slice(0, 20) +
                       "e"));
}

TEST(BtLayout, V2SingleShortFileHash) {
  const TestBytes data = pattern(5000, 11);
  const TestBytes root = sha256(data);
  const TestBytes tree = "d" + v2Entry("short.bin", data, XBT_BLOCK_SIZE) + "e";
  const TestBytes info = v2Info(XBT_BLOCK_SIZE, tree);
  Metadata        m(v2Torrent(info));
  const xBtInfo  *head = xBtMetainfoInfo(m.value);
  ASSERT_NE(head, nullptr);
  EXPECT_EQ(head->length, 5000u);
  EXPECT_EQ(head->file_count, 1u);
  EXPECT_EQ(head->piece_count, 1u);
  EXPECT_FALSE(head->multi_file);
  EXPECT_EQ(head->v1.kind, 0);
  EXPECT_EQ(head->v2.kind, xBtHashKind_V2);
  EXPECT_EQ(std::memcmp(head->v2.bytes, sha256(info).data(), 32), 0);

  const xBtFile *file = xBtMetainfoFile(m.value, 0);
  ASSERT_NE(file, nullptr);
  EXPECT_STREQ(file->path, "short.bin");
  EXPECT_EQ(file->offset, 0u);
  EXPECT_EQ(file->length, 5000u);
  ASSERT_NE(file->root, nullptr);
  EXPECT_EQ(std::memcmp(file->root, root.data(), 32), 0);
  expectRange(m.value, 0, 0, SIZE_MAX, 0, 0, 5000);
  expectV2Hash(m.value, 0, data, root);

  xBtDigests out;
  EXPECT_EQ(
    xBtHashPiece(m.value, 0, reinterpret_cast<const uint8_t *>(data.data()), data.size() - 1, &out),
    xErrno_InvalidArg);
}

TEST(BtLayout, DuplicateRootsShareOneLayer) {
  const size_t    piece  = XBT_BLOCK_SIZE;
  const TestBytes data   = pattern(20000, 13);
  const TestBytes layer  = sha256(data.slice(0, piece)) + sha256(data.slice(piece));
  const TestBytes root   = sha256(layer);
  const TestBytes tree   = "d" + v2Entry("A", data, piece) + v2Entry("B", data, piece) + "e";
  const TestBytes info   = v2Info(piece, tree);
  const TestBytes layers = "d32:" + root + encoded(layer) + "e";
  Metadata        m(v2Torrent(info, layers));
  const xBtInfo  *head = xBtMetainfoInfo(m.value);
  ASSERT_NE(head, nullptr);
  EXPECT_EQ(head->length, 40000u);
  EXPECT_EQ(head->file_count, 2u);
  EXPECT_EQ(head->piece_count, 4u);
  EXPECT_EQ(xBtMetainfoFile(m.value, 0)->offset, 0u);
  EXPECT_EQ(xBtMetainfoFile(m.value, 1)->offset, 2 * piece);
  EXPECT_EQ(std::memcmp(xBtMetainfoFile(m.value, 0)->root, root.data(), 32), 0);
  EXPECT_EQ(std::memcmp(xBtMetainfoFile(m.value, 1)->root, root.data(), 32), 0);

  xBtPiece piece_info;
  ASSERT_EQ(xBtMetainfoPiece(m.value, 1, &piece_info), xErrno_Ok);
  EXPECT_EQ(piece_info.length, 3616u);
  EXPECT_EQ(piece_info.wire_length, 3616u);
  EXPECT_EQ(piece_info.first_file, 0u);
  ASSERT_EQ(xBtMetainfoPiece(m.value, 3, &piece_info), xErrno_Ok);
  EXPECT_EQ(piece_info.first_file, 1u);
  expectV2Hash(m.value, 0, data.slice(0, piece), layer.slice(0, 32));
  expectV2Hash(m.value, 1, data.slice(piece), layer.slice(32));
  expectV2Hash(m.value, 2, data.slice(0, piece), layer.slice(0, 32));
  expectV2Hash(m.value, 3, data.slice(piece), layer.slice(32));
}

TEST(BtLayout, RejectsIllegalV2PieceLength) {
  const TestBytes data = "abc";
  const TestBytes tree = "d" + v2Entry("f", data, XBT_BLOCK_SIZE) + "e";
  expectReject(v2Torrent(v2Info(0, tree)));
  expectReject(v2Torrent(v2Info(XBT_BLOCK_SIZE / 2, tree)));
  expectReject(v2Torrent(v2Info(XBT_BLOCK_SIZE * 3 / 2, tree)));

  Metadata ok(v2Torrent(v2Info(XBT_BLOCK_SIZE * 4, tree)));
  ASSERT_NE(xBtMetainfoInfo(ok.value), nullptr);
  EXPECT_EQ(xBtMetainfoInfo(ok.value)->piece_length, XBT_BLOCK_SIZE * 4);
}

TEST(BtLayout, MetadataOutlivesSourceBytesAndRetainRelease) {
  Sample          sample;
  const TestBytes url   = "http://tracker/announce";
  const TestBytes outer = "8:announce" + encoded(url);
  const TestBytes raw   = sample.torrent(true, true, false, outer);
  const size_t    at    = raw.find("4:info");
  ASSERT_NE(at, XSTRING_NONE);
  const size_t end = raw.find("12:piece layers");
  ASSERT_NE(end, XSTRING_NONE);
  ASSERT_GE(end, at + 6);
  const TestBytes info = raw.slice(at + 6, end - at - 6);
  const TestBytes v1   = sha1(info);
  const TestBytes v2   = sha256(info);

  Metadata m{TestBytes(raw)};
  xBtMetainfoRetain(nullptr);
  xBtMetainfoRelease(nullptr);

  xBtMetainfoRetain(m.value);
  xBtMetainfoRelease(m.value);
  const xBtInfo *head = xBtMetainfoInfo(m.value);
  ASSERT_NE(head, nullptr);
  ASSERT_EQ(head->encoded_size, info.size());
  EXPECT_EQ(std::memcmp(head->encoded, info.data(), info.size()), 0);
  EXPECT_STREQ(head->name, "demo");
  EXPECT_EQ(std::memcmp(head->v1.bytes, v1.data(), 20), 0);
  EXPECT_EQ(std::memcmp(head->v2.bytes, v2.data(), 32), 0);
  uint32_t tier = 99;
  EXPECT_STREQ(xBtMetainfoTracker(m.value, 0, &tier), url.data());
  EXPECT_EQ(tier, 0u);
  EXPECT_EQ(xBtMetainfoTracker(m.value, 1, &tier), nullptr);
  const xBtFile *first = xBtMetainfoFile(m.value, 0);
  ASSERT_NE(first, nullptr);
  EXPECT_STREQ(first->path, "A");
  ASSERT_NE(first->root, nullptr);
  EXPECT_EQ(std::memcmp(first->root, sample.root_a.data(), 32), 0);
  const xBtFile *second = xBtMetainfoFile(m.value, 1);
  ASSERT_NE(second, nullptr);
  EXPECT_STREQ(second->path, "B");
  EXPECT_EQ(std::memcmp(second->root, sample.root_b.data(), 32), 0);
  expectRange(m.value, 1, 0, SIZE_MAX, 2, 0, 22000);
  const auto bytes = sample.a.slice(sample.kPiece);
  xBtDigests digests;
  ASSERT_EQ(xBtHashPiece(m.value, 1, reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(),
                         &digests),
            xErrno_Ok);
  const auto wire = bytes + TestBytes(Sample::kPiece - bytes.size(), 0);
  EXPECT_EQ(std::memcmp(digests.v1, sha1(wire).data(), 20), 0);
  EXPECT_EQ(std::memcmp(digests.v2, sample.layer.data() + 32, 32), 0);
}
