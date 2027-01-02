/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBT_TEST_HELPER_H
#define XBT_TEST_HELPER_H

#include <cstdint>

#include <gtest/gtest.h>

#include <x/bt/bt.h>
#include <x/bt/test_bytes.h>
#include <x/crypto/sha1.h>
#include <x/crypto/sha256.h>

namespace {

TestBytes sha1(const TestBytes &data) {
  uint8_t hash[20];
  EXPECT_EQ(xSha1(reinterpret_cast<const uint8_t *>(data.data()), data.size(), hash), xErrno_Ok);
  return TestBytes(hash, sizeof(hash));
}

TestBytes sha256(const TestBytes &data) {
  uint8_t hash[32];
  EXPECT_EQ(xSha256(reinterpret_cast<const uint8_t *>(data.data()), data.size(), hash), xErrno_Ok);
  return TestBytes(hash, sizeof(hash));
}

TestBytes encoded(const TestBytes &value) {
  return TestBytes::decimal(value.size()) + ":" + value;
}

// Two pieces for A, one for B when aligned. The last leaves are short.
// The fixture builds expected trees from file bytes without using the BT layout.
struct Sample {
  static const size_t kPiece = 32768;
  TestBytes           a, b, root_a, root_b, layer;
  Sample() : a(40000, 0), b(22000, 0) {
    for (size_t i = 0; i < a.size(); ++i)
      a[i] = static_cast<char>(i * 7 + i / 101);
    for (size_t i = 0; i < b.size(); ++i)
      b[i] = static_cast<char>(i * 13 + i / 71);
    const auto zero = TestBytes(32, 0);
    layer           = sha256(sha256(a.slice(0, 16384)) + sha256(a.slice(16384, 16384))) +
            sha256(sha256(a.slice(kPiece)) + zero);
    root_a = sha256(layer);
    root_b = sha256(sha256(b.slice(0, 16384)) + sha256(b.slice(16384)));
  }

  TestBytes torrent(bool v1 = true, bool v2 = false, bool tail = false, const TestBytes &extra = "",
                    bool private_flag = false) const {
    TestBytes info = "d";
    if (v2) {
      info += "9:file treed1:Ad0:d6:lengthi40000e11:pieces root32:" + root_a +
              "ee1:Bd0:d6:lengthi22000e11:pieces root32:" + root_b + "eee";
    }
    TestBytes logical = a;
    if (v1) {
      info += "5:filesld6:lengthi40000e4:pathl1:Aee";
      if (v2) {
        info += "d4:attr1:p6:lengthi25536ee";
        logical += TestBytes(25536, 0);
      }
      info += "d6:lengthi22000e4:pathl1:Bee";
      logical += b;
      if (tail) {
        info += "d4:attr1:p6:lengthi10768ee";
        logical += TestBytes(10768, 0);
      }
      info += "e";
    }
    if (v2) info += "12:meta versioni2e";
    info += "4:name4:demo12:piece lengthi32768e";
    if (v1) {
      TestBytes hashes;
      for (size_t i = 0; i < logical.size(); i += kPiece)
        hashes += sha1(logical.slice(i, kPiece));
      info += "6:pieces" + encoded(hashes);
    }
    if (private_flag) info += "7:privatei1e";
    TestBytes result = "d" + extra + "4:info" + info + "e";
    if (v2) result += "12:piece layersd32:" + root_a + "64:" + layer + "e";
    return result + "e";
  }
};

struct SampleFiles {
  TestBytes files[2];

  TestBytes &operator[](size_t index) {
    if (index >= 2) std::abort();
    return files[index];
  }
  bool operator==(const SampleFiles &other) const {
    return files[0] == other.files[0] && files[1] == other.files[1];
  }
};

struct Metadata {
  xBtMetainfo value = nullptr;
  explicit Metadata(const TestBytes &bytes) {
    EXPECT_EQ(
      xBtMetainfoParse(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), &value),
      xErrno_Ok);
  }
  Metadata(const Metadata &)            = delete;
  Metadata &operator=(const Metadata &) = delete;
  ~Metadata() {
    xBtMetainfoRelease(value);
  }
};

} // namespace
#endif // XBT_TEST_HELPER_H
