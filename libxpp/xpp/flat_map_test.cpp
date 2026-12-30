/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "flat_map.h"

#include <cstdint>
#include <type_traits>

#include <gtest/gtest.h>
#include <xpp/compiler.h>
#include <xpp/flat_set.h>

namespace {

TEST(FlatMap, KeepsKeyAndValueTogetherAcrossGrowthAndSuffixMoves) {
  xpp::FlatMap<int, int> map;
  for (int key : {9, 1, 7, 5, 3, 11, 2, 8, 4, 6, 10})
    map.insert(key, -key);
  for (int key : {2, 5, 8})
    ASSERT_TRUE(map.remove(key));
  for (auto item : map.range(2, 8))
    item.second *= 2;
  const int keys[] = {1, 3, 4, 6, 7, 9, 10, 11};
  ASSERT_EQ(map.len(), sizeof(keys) / sizeof(keys[0]));
  size_t index = 0;
  for (const auto &item : map) {
    EXPECT_EQ(item.first, keys[index++]);
    EXPECT_EQ(item.second, item.first >= 2 && item.first < 8 ? -2 * item.first : -item.first);
  }
  EXPECT_EQ(map.lower_bound(2)->first, 3);
  EXPECT_EQ(map.upper_bound(7)->first, 9);
  EXPECT_TRUE(map.lower_bound(12) == map.end());
}

TEST(FlatSet, OnlyLendsConstKeysAndPreservesOrderOnDuplicate) {
  xpp::FlatSet<int> keys;
  static_assert(std::is_same<decltype(*keys.begin()), const int &>::value, "immutable set key");
  ASSERT_TRUE(keys.try_reserve(3));
  const auto capacity = keys.capacity();
  EXPECT_TRUE(keys.insert(10));
  EXPECT_TRUE(keys.insert(3));
  EXPECT_TRUE(keys.insert(6));
  EXPECT_FALSE(keys.insert(6));
  EXPECT_EQ(keys.capacity(), capacity);
  EXPECT_FALSE(keys.try_reserve(SIZE_MAX));
  EXPECT_EQ(keys.len(), 3u);
  XPP_IF_SOME(first, keys.first()) {
    EXPECT_EQ(*first, 3);
  }
  else {
    FAIL() << "missing first key";
  }
  XPP_IF_SOME(last, keys.last()) {
    EXPECT_EQ(*last, 10);
  }
  else {
    FAIL() << "missing last key";
  }
  EXPECT_EQ(*keys.upper_bound(3), 6);
}

struct NonAssignableKey {
  int id;

  explicit NonAssignableKey(int id) : id(id) {}
  NonAssignableKey(NonAssignableKey &&) noexcept   = default;
  NonAssignableKey &operator=(NonAssignableKey &&) = delete;
  bool              operator<(const NonAssignableKey &other) const {
    return id < other.id;
  }
};

TEST(FlatMap, MapAndSetShiftNonAssignableKeysInBothDirections) {
  xpp::FlatMap<NonAssignableKey, int> map;
  xpp::FlatSet<NonAssignableKey>      keys;
  for (int id : {1, 3, 4, 5, 2}) {
    ASSERT_TRUE(keys.insert(NonAssignableKey(id)));
    EXPECT_FALSE(map.insert(NonAssignableKey(id), -id));
  }
  ASSERT_TRUE(keys.remove(NonAssignableKey(3)));
  ASSERT_TRUE(map.remove(NonAssignableKey(3)));
  const int expected[] = {1, 2, 4, 5};
  ASSERT_EQ(keys.len(), 4u);
  ASSERT_EQ(map.len(), keys.len());
  size_t index = 0;
  for (const auto &key : keys) {
    EXPECT_EQ(key.id, expected[index++]);
    XPP_IF_SOME(value, map.get(key)) {
      EXPECT_EQ(*value, -key.id);
    }
    else {
      FAIL() << "missing key " << key.id;
    }
  }
}

#if XPP_HAS_EXCEPTIONS
struct RelocationError {};

struct ThrowingKey {
  int         id;
  const bool *fail;

  explicit ThrowingKey(int id, const bool *fail = nullptr) : id(id), fail(fail) {}
  ThrowingKey(const ThrowingKey &other) : id(other.id), fail(other.fail) {
    if (fail && *fail) throw RelocationError{};
  }
  ThrowingKey(ThrowingKey &&other) : id(other.id), fail(other.fail) {
    other.id = -1;
    if (fail && *fail) throw RelocationError{};
  }
  ThrowingKey &operator=(ThrowingKey &&) noexcept = default;
  bool         operator<(const ThrowingKey &other) const {
    return id < other.id;
  }
};

TEST(FlatSet, FailedTailConstructionPreservesSortedKeys) {
  bool                      fail = false;
  xpp::FlatSet<ThrowingKey> keys;
  keys.reserve(3);
  ASSERT_TRUE(keys.insert(ThrowingKey(1)));
  ASSERT_TRUE(keys.insert(ThrowingKey(3, &fail)));
  fail = true;
  EXPECT_THROW(keys.insert(ThrowingKey(2)), RelocationError);
  ASSERT_EQ(keys.len(), 2u);
  EXPECT_TRUE(keys.contains(ThrowingKey(1)));
  EXPECT_TRUE(keys.contains(ThrowingKey(3)));
  fail = false;
  EXPECT_TRUE(keys.insert(ThrowingKey(2)));
  auto next = keys.upper_bound(ThrowingKey(2));
  ASSERT_TRUE(next != keys.end());
  EXPECT_EQ(next->id, 3);
}

struct ThrowingAssignment {
  int value;

  explicit ThrowingAssignment(int value) : value(value) {}
  ThrowingAssignment(ThrowingAssignment &&) noexcept = default;
  ThrowingAssignment &operator=(ThrowingAssignment &&) {
    throw RelocationError{};
  }
};

TEST(FlatMap, MiddleInsertAndRemoveAvoidThrowingValueAssignment) {
  xpp::FlatMap<int, ThrowingAssignment> map;
  for (int key : {1, 3, 4, 5, 2})
    map.insert(key, ThrowingAssignment(-key));
  XPP_IF_SOME(removed, map.remove(3)) {
    EXPECT_EQ(removed->value, -3);
  }
  else {
    FAIL() << "missing middle entry";
  }
  const int keys[] = {1, 2, 4, 5};
  ASSERT_EQ(map.len(), 4u);
  size_t index = 0;
  for (auto entry : map) {
    EXPECT_EQ(entry.first, keys[index++]);
    EXPECT_EQ(entry.second.value, -entry.first);
  }
}
#endif

} // namespace
