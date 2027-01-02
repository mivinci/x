/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * magnet_test.cpp - Tests for magnet URI decomposition
 */

#include <cstring>

#include <gtest/gtest.h>

#include <x/bt/magnet_private.h>
#include <x/bt/test_bytes.h>

namespace {

// v1 = bytes 0x00..0x13, v2 = bytes 0x64..0x83.
constexpr const char *kV1Hex    = "000102030405060708090a0b0c0d0e0f10111213";
constexpr const char *kV1Base32 = "AAAQEAYEAUDAOCAJBIFQYDIOB4IBCEQT";
constexpr const char *kV2Hex = "6465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f80818283";
constexpr const char *kOtherV1Hex    = "1111111111111111111111111111111111111111";
constexpr const char *kOtherV1Base32 = "CEIRCEIRCEIRCEIRCEIRCEIRCEIRCEIRCEIR";
constexpr const char *kOtherV2Hex =
  "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";

struct MagnetGuard {
  BtMagnet magnet{};
  ~MagnetGuard() {
    btMagnetFree(&magnet);
  }
};

void expectCleared(const BtMagnet &m) {
  EXPECT_EQ(m.has_v1, 0);
  EXPECT_EQ(m.has_v2, 0);
  EXPECT_EQ(m.display_name, nullptr);
  EXPECT_EQ(m.tracker_count, 0u);
  EXPECT_EQ(m.peer_count, 0u);
  EXPECT_EQ(m.storage, nullptr);
  for (size_t i = 0; i < sizeof(m.v1); ++i)
    EXPECT_EQ(m.v1[i], 0u) << "v1[" << i << "]";
  for (size_t i = 0; i < sizeof(m.v2); ++i)
    EXPECT_EQ(m.v2[i], 0u) << "v2[" << i << "]";
  for (size_t i = 0; i < 32; ++i) {
    EXPECT_EQ(m.trackers[i], nullptr) << "tracker[" << i << "]";
    EXPECT_EQ(m.peers[i], nullptr) << "peer[" << i << "]";
  }
}

} // namespace

TEST(Magnet, HybridIdentitiesEscapedTrackerAndIpv6Peer) {
  TestBytes uri = TestBytes("MAGNET:?xt=urn:btih:") + kV1Hex + "&xt=urn:btmh:1220" + kV2Hex +
                  "&xt=urn:sha1:unsupported" + "&dn=A%20Torrent%20%26%20More" +
                  "&tr=http%3A%2F%2Ftracker.example%2Fannounce%3Fk%3Dv%26x%3D1" +
                  "&x.pe=%5B2001%3Adb8%3A%3A1%5D%3A6881";
  MagnetGuard g;
  ASSERT_EQ(btMagnetParse(uri.data(), uri.size(), &g.magnet), xErrno_Ok);

  EXPECT_EQ(g.magnet.has_v1, 1);
  EXPECT_EQ(g.magnet.has_v2, 1);
  for (size_t i = 0; i < 20; ++i)
    EXPECT_EQ(g.magnet.v1[i], static_cast<uint8_t>(i));
  for (size_t i = 0; i < 32; ++i)
    EXPECT_EQ(g.magnet.v2[i], static_cast<uint8_t>(100 + i));
  ASSERT_NE(g.magnet.display_name, nullptr);
  EXPECT_STREQ(g.magnet.display_name, "A Torrent & More");
  ASSERT_EQ(g.magnet.tracker_count, 1u);
  EXPECT_STREQ(g.magnet.trackers[0], "http://tracker.example/announce?k=v&x=1");
  ASSERT_EQ(g.magnet.peer_count, 1u);
  EXPECT_STREQ(g.magnet.peers[0], "[2001:db8::1]:6881");
  EXPECT_NE(g.magnet.storage, nullptr);
}

TEST(Magnet, DuplicateEquivalentIdentities) {
  TestBytes upper_v2(kV2Hex);
  for (size_t i = 0; i < upper_v2.size(); ++i) {
    char &c = upper_v2[i];
    if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
  }

  TestBytes uri = TestBytes("magnet:?xt=urn:btih:") + kV1Hex + "&xt=urn:btih:" + kV1Base32 +
                  "&xt=urn:btmh:1220" + upper_v2 + "&xt=urn:btmh:1220" + kV2Hex;
  MagnetGuard g;
  ASSERT_EQ(btMagnetParse(uri.data(), uri.size(), &g.magnet), xErrno_Ok);
  EXPECT_EQ(g.magnet.has_v1, 1);
  EXPECT_EQ(g.magnet.has_v2, 1);
  for (size_t i = 0; i < 20; ++i)
    EXPECT_EQ(g.magnet.v1[i], static_cast<uint8_t>(i));
  for (size_t i = 0; i < 32; ++i)
    EXPECT_EQ(g.magnet.v2[i], static_cast<uint8_t>(100 + i));
  EXPECT_EQ(g.magnet.storage, nullptr);
}

TEST(Magnet, Base32OnlyAndV2Only) {
  {
    TestBytes uri = "magnet:?xt=urn:btih:";
    uri += kV1Base32;
    MagnetGuard g;
    ASSERT_EQ(btMagnetParse(uri.data(), uri.size(), &g.magnet), xErrno_Ok);
    EXPECT_EQ(g.magnet.has_v1, 1);
    EXPECT_EQ(g.magnet.has_v2, 0);
    for (size_t i = 0; i < sizeof(g.magnet.v1); ++i)
      EXPECT_EQ(g.magnet.v1[i], static_cast<uint8_t>(i));
  }
  {
    TestBytes   uri = TestBytes("magnet:?xt=urn:btmh:1220") + kV2Hex;
    MagnetGuard g;
    ASSERT_EQ(btMagnetParse(uri.data(), uri.size(), &g.magnet), xErrno_Ok);
    EXPECT_EQ(g.magnet.has_v1, 0);
    EXPECT_EQ(g.magnet.has_v2, 1);
    for (size_t i = 0; i < sizeof(g.magnet.v2); ++i)
      EXPECT_EQ(g.magnet.v2[i], static_cast<uint8_t>(100 + i));
  }
}

TEST(Magnet, SinglePercentDecodeAndStrictLength) {
  TestBytes uri =
    TestBytes("magnet:?xt=urn:btih:") + kV1Hex + "&dn=100%2525&tr=%2526%3D&x.pe=%5B%3A%3A1%5D%3A1";
  // Extra bytes beyond len must never be read, including NUL and bad escapes.
  size_t actual_len = uri.size();
  uri += TestBytes(1, '\0');
  uri += "&xt=urn:btih:bad%GG";
  MagnetGuard g;
  ASSERT_EQ(btMagnetParse(uri.data(), actual_len, &g.magnet), xErrno_Ok);
  ASSERT_NE(g.magnet.display_name, nullptr);
  EXPECT_STREQ(g.magnet.display_name, "100%25");
  ASSERT_EQ(g.magnet.tracker_count, 1u);
  EXPECT_STREQ(g.magnet.trackers[0], "%26=");
  ASSERT_EQ(g.magnet.peer_count, 1u);
  EXPECT_STREQ(g.magnet.peers[0], "[::1]:1");

  BtMagnet truncated{};
  size_t   dn_start = uri.find("&dn=");
  ASSERT_NE(dn_start, XSTRING_NONE);
  EXPECT_EQ(btMagnetParse(uri.data(), dn_start - 2, &truncated), xErrno_InvalidArg);
  expectCleared(truncated);
}

TEST(Magnet, ArrayLimits) {
  TestBytes base = TestBytes("magnet:?xt=urn:btih:") + kV1Hex;
  TestBytes uri  = base;
  for (int i = 0; i < 32; ++i) {
    uri += "&tr=tr" + TestBytes::decimal(i);
    uri += "&x.pe=peer" + TestBytes::decimal(i);
  }
  {
    MagnetGuard g;
    ASSERT_EQ(btMagnetParse(uri.data(), uri.size(), &g.magnet), xErrno_Ok);
    EXPECT_EQ(g.magnet.tracker_count, 32u);
    EXPECT_EQ(g.magnet.peer_count, 32u);
    EXPECT_STREQ(g.magnet.trackers[0], "tr0");
    EXPECT_STREQ(g.magnet.trackers[31], "tr31");
    EXPECT_STREQ(g.magnet.peers[0], "peer0");
    EXPECT_STREQ(g.magnet.peers[31], "peer31");
  }
  {
    BtMagnet  m{};
    TestBytes too_many_tr = uri + "&tr=overflow";
    EXPECT_EQ(btMagnetParse(too_many_tr.data(), too_many_tr.size(), &m), xErrno_InvalidArg);
    expectCleared(m);
  }
  {
    BtMagnet  m{};
    TestBytes too_many_peers = uri + "&x.pe=overflow";
    EXPECT_EQ(btMagnetParse(too_many_peers.data(), too_many_peers.size(), &m), xErrno_InvalidArg);
    expectCleared(m);
  }
}

TEST(Magnet, RejectConflictingHashes) {
  const TestBytes cases[] = {
    TestBytes("magnet:?xt=urn:btih:") + kV1Hex + "&xt=urn:btih:" + kOtherV1Hex,
    TestBytes("magnet:?xt=urn:btih:") + kV1Hex + "&xt=urn:btih:" + kOtherV1Base32,
    TestBytes("magnet:?xt=urn:btmh:1220") + kV2Hex + "&xt=urn:btmh:1220" + kOtherV2Hex,
  };
  for (const auto &uri : cases) {
    BtMagnet m{};
    EXPECT_EQ(btMagnetParse(uri.data(), uri.size(), &m), xErrno_InvalidArg);
    expectCleared(m);
  }
}

TEST(Magnet, RejectInvalidEscapesAndNul) {
  const TestBytes base    = TestBytes("magnet:?xt=urn:btih:") + kV1Hex;
  const TestBytes cases[] = {
    base + "&tr=http%3A%2F%2F%ZZ",
    base + "&dn=%2",
    base + "&dn=%",
    base + "&dn=abc%00def",
    base + "&ignored=%G1",
    "magnet:?xt=urn:btih:" + TestBytes(kV1Hex, 10) + "%GG" + TestBytes(kV1Hex + 12),
    TestBytes(base.data(), 20) + TestBytes(1, '\0') + TestBytes(base.data() + 20, base.size() - 20),
  };
  for (const auto &uri : cases) {
    BtMagnet m{};
    EXPECT_EQ(btMagnetParse(uri.data(), uri.size(), &m), xErrno_InvalidArg);
    expectCleared(m);
  }
}

TEST(Magnet, RejectMalformedInput) {
  BtMagnet m{};
  EXPECT_EQ(btMagnetParse(nullptr, 0, &m), xErrno_InvalidArg);
  expectCleared(m);
  EXPECT_EQ(btMagnetParse("magnet:?xt=urn:btih:", 0, &m), xErrno_InvalidArg);
  expectCleared(m);
  EXPECT_EQ(btMagnetParse(nullptr, 8, nullptr), xErrno_InvalidArg);

  const TestBytes cases[] = {
    "notmagnet:?xt=urn:btih:" + TestBytes(kV1Hex),
    "magnet:xt=urn:btih:" + TestBytes(kV1Hex),
    "magnet:?dn=no-hash",
    "magnet:?xt=urn:sha1:unknown",
    "magnet:?xt=urn:btih:",
    "magnet:?xt=urn:btih:" + TestBytes(kV1Hex, 39),
    "magnet:?xt=urn:btih:" + TestBytes(kV1Hex, 40) + "A",
    "magnet:?xt=urn:btih:" + TestBytes(kV1Hex, 38) + "ZZ",
    "magnet:?xt=urn:btih:" + TestBytes(kV1Base32, 31) + "8",
    "magnet:?xt=urn:btmh:1220" + TestBytes(kV2Hex, 63),
    "magnet:?xt=urn:btmh:1221" + TestBytes(kV2Hex),
  };
  for (const auto &uri : cases) {
    BtMagnet candidate{};
    EXPECT_EQ(btMagnetParse(uri.data(), uri.size(), &candidate), xErrno_InvalidArg) << uri.data();
    expectCleared(candidate);
  }
}

TEST(Magnet, LengthLimit) {
  TestBytes base = TestBytes("magnet:?xt=urn:btih:") + kV1Hex + "&pad=";
  TestBytes uri  = base + TestBytes(65536 - base.size(), 'a');
  ASSERT_EQ(uri.size(), 65536u);
  {
    MagnetGuard g;
    ASSERT_EQ(btMagnetParse(uri.data(), uri.size(), &g.magnet), xErrno_Ok);
    EXPECT_EQ(g.magnet.has_v1, 1);
  }
  uri += "a";
  BtMagnet m{};
  EXPECT_EQ(btMagnetParse(uri.data(), uri.size(), &m), xErrno_InvalidArg);
  expectCleared(m);
}

TEST(Magnet, FreeResetsStruct) {
  TestBytes uri = TestBytes("magnet:?xt=urn:btih:") + kV1Hex + "&dn=name";
  BtMagnet  m{};
  ASSERT_EQ(btMagnetParse(uri.data(), uri.size(), &m), xErrno_Ok);
  btMagnetFree(&m);
  expectCleared(m);
  btMagnetFree(&m);
  btMagnetFree(nullptr);
}
