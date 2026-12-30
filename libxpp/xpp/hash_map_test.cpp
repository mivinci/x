/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "hash_map.h"

#include <cstdint>

#include <gtest/gtest.h>
#include <xpp/compiler.h>
#include <xpp/hash_set.h>
#include <xpp/own.h>

namespace {

struct Collision {
  uint64_t operator()(int) const noexcept {
    return 7;
  }
};

TEST(HashMap, SearchesPastTombstonesAcrossWrapAndRebuild) {
  xpp::HashMap<int, int, Collision> map;
  for (int i = 0; i < 6; ++i)
    map.insert(i, i);
  ASSERT_TRUE(map.remove(0));
  ASSERT_TRUE(map.remove(4));
  EXPECT_EQ(map.entry(5).or_insert(11), 5);
  EXPECT_EQ(map.len(), 4u);
  for (int i = 6; i < 180; ++i)
    map.insert(i, i);
  auto copy = map;
  map.clear();
  for (int i = 0; i < 180; ++i) {
    if (i == 0 || i == 4) {
      EXPECT_FALSE(copy.contains(i));
      continue;
    }
    auto old = copy.remove(i);
    ASSERT_TRUE(old);
    EXPECT_EQ(old.unwrap(), i);
  }
  EXPECT_TRUE(copy.empty());
  EXPECT_EQ(map.entry(7).or_insert(99), 99);
}

TEST(HashSet, ReusesDeletedSlotsAndReservesAdditionalKeys) {
  xpp::HashSet<int> set;
  set.reserve(24);
  const size_t initial = set.capacity();
  for (int i = 0; i < 1024; ++i) {
    ASSERT_TRUE(set.insert(i));
    EXPECT_FALSE(set.insert(i));
    if (i >= 10) ASSERT_TRUE(set.remove(i - 10));
  }
  EXPECT_EQ(set.capacity(), initial);
  ASSERT_TRUE(set.try_reserve(100));
  EXPECT_GE(set.capacity(), set.len() + 100);
  EXPECT_FALSE(set.try_reserve(SIZE_MAX));
  EXPECT_EQ(set.len(), 10u);
  for (int i = 1014; i < 1024; ++i)
    EXPECT_TRUE(set.contains(i));
}

#if XPP_HAS_EXCEPTIONS
TEST(HashMap, ThrowingHashDuringGrowthKeepsMoveOnlyValues) {
  struct Failure {};
  struct Hash {
    int     *until_failure;
    uint64_t operator()(int key) const {
      if (--*until_failure == 0) throw Failure{};
      return xpp::DefaultHash<int>{}(key);
    }
  };
  int                                    until_failure = 100;
  xpp::HashMap<int, xpp::Own<int>, Hash> map(Hash{&until_failure});
  for (int key = 0; key < 6; ++key)
    map.insert(key, xpp::Own<int>(new int(key + 1)));
  until_failure = 3;
  EXPECT_THROW(map.reserve(100), Failure);
  EXPECT_EQ(map.len(), 6u);
  for (int key = 0; key < 6; ++key) {
    auto found = map.find(key);
    ASSERT_TRUE(found != map.end());
    ASSERT_NE(found->second.get(), nullptr);
    EXPECT_EQ(*found->second, key + 1);
  }
}
#endif

} // namespace
