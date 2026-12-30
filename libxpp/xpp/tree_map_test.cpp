/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "tree_map.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <set>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/allocator.h>
#include <xpp/box.h>
#include <xpp/compiler.h>
#include <xpp/hash.h>
#include <xpp/option.h>
#include <xpp/result.h>
#include <xpp/span.h>
#include <xpp/tree_set.h>

namespace {

TEST(TreeMap, ReferencesSurviveRotationsAndRemovalOfTwoChildNode) {
  struct Ascending {
    bool operator()(int a, int b) const {
      return a < b;
    }
  };
  xpp::TreeMap<int, int, Ascending> map;
  for (int i : {4, 2, 6, 1, 3, 5, 7})
    map.insert(i, i * 3);
  int *kept = &map.entry(5).or_insert(0);
  ASSERT_TRUE(map.remove(4));
  for (int i = 8; i < 256; ++i)
    map.insert(i, i * 3);
  for (int i = 255; i > 5; --i)
    ASSERT_TRUE(map.remove(i));
  ASSERT_EQ(&map.entry(5).or_insert(0), kept);
  EXPECT_EQ(*kept, 15);
  EXPECT_EQ(map.lower_bound(4)->first, 5);
  EXPECT_EQ(map.upper_bound(3)->first, 5);
  EXPECT_TRUE(map.upper_bound(5) == map.end());
  const auto copy = map;
  map.clear();
  XPP_IF_SOME(first, copy.first()) {
    EXPECT_EQ(first->first, 1);
  }
  else {
    FAIL() << "missing first key";
  }
  XPP_IF_SOME(last, copy.last()) {
    EXPECT_EQ(last->first, 5);
  }
  else {
    FAIL() << "missing last key";
  }
}

TEST(TreeSet, WalksHalfOpenRangesInComparatorOrder) {
  struct Descending {
    bool operator()(int a, int b) const {
      return a > b;
    }
  };
  xpp::TreeSet<int, Descending> set;
  EXPECT_FALSE(set.first());
  EXPECT_FALSE(set.last());
  for (int i = 0; i < 21; ++i)
    EXPECT_TRUE(set.insert(i));
  EXPECT_FALSE(set.insert(10));
  const auto &view     = set;
  int         expected = 17;
  for (int key : view.range(17, 4))
    EXPECT_EQ(key, expected--);
  EXPECT_EQ(expected, 4);
  auto reversed = view.range(4, 17);
  EXPECT_TRUE(reversed.begin() == reversed.end());
  for (int i = 0; i < 21; ++i)
    EXPECT_TRUE(set.remove(i));
  EXPECT_TRUE(set.empty());
}

TEST(TreeSet, SignedClustersStayOrderedAcrossGapsAndOutliers) {
  constexpr int64_t     kNear = INT64_C(1) << 24;
  constexpr int64_t     kFar  = INT64_C(1) << 48;
  xpp::TreeSet<int64_t> set;
  std::set<int64_t>     expected;
  // Add the nearer outlier after the far one so it lands between existing prefixes.
  const int64_t outliers[] = {kFar, kNear, -kFar, INT64_MIN, INT64_MAX};
  for (int key = 0; key < 256; key += 2) {
    ASSERT_TRUE(set.insert(key));
    expected.insert(key);
  }
  for (int64_t key : outliers) {
    ASSERT_TRUE(set.insert(key));
    expected.insert(key);
  }
  auto next = expected.begin();
  for (int64_t key : set) {
    ASSERT_NE(next, expected.end());
    EXPECT_EQ(key, *next++);
  }
  EXPECT_EQ(next, expected.end());
  EXPECT_TRUE(set.upper_bound(INT64_MAX) == set.end());
  EXPECT_TRUE(set.lower_bound(-1) == set.find(0));
  EXPECT_TRUE(set.upper_bound(kNear - 1) == set.find(kNear));
  next = expected.lower_bound(-kFar + 1);
  for (int64_t key : set.range(-kFar + 1, kFar - 1)) {
    ASSERT_NE(next, expected.end());
    EXPECT_EQ(key, *next++);
  }
  EXPECT_EQ(next, expected.lower_bound(kFar - 1));
  for (int64_t key : outliers)
    ASSERT_TRUE(set.remove(key));
  EXPECT_TRUE(set.lower_bound(kNear) == set.end());
  EXPECT_TRUE(set.contains(0));
}

TEST(TreeMap, SurvivingReferencesStayValidThroughScatteredErasesAndRefill) {
  constexpr int          kStride = 8;
  std::array<int, 256>   keys;
  xpp::TreeMap<int, int> map;
  for (size_t i = 0; i < keys.size(); ++i) {
    keys[i] = static_cast<int>(i) * kStride;
    map.insert(keys[i], -keys[i]);
  }
  std::shuffle(keys.begin(), keys.end(), std::mt19937(42));
  const size_t erased = keys.size() * 7 / 8;
  auto         before = map.find(keys.back());
  ASSERT_TRUE(before != map.end());
  auto survivor = *before;
  for (size_t i = 0; i < erased; ++i)
    ASSERT_TRUE(map.remove(keys[i]));

  auto moved = std::move(map);
  for (size_t i = 0; i < erased; ++i)
    ASSERT_FALSE(moved.insert(keys[i], -keys[i]));
  auto found = moved.find(keys.back());
  ASSERT_TRUE(found != moved.end());
  EXPECT_EQ(&found->first, &survivor.first);
  EXPECT_EQ(&found->second, &survivor.second);
  int expected = 0;
  for (auto entry : moved) {
    EXPECT_EQ(entry.first, expected);
    EXPECT_EQ(entry.second, -expected);
    expected += kStride;
  }
  EXPECT_EQ(expected, static_cast<int>(keys.size()) * kStride);
}

TEST(TreeMap, IteratorsSurviveGrowthOnBothSidesAndCollapseToOneEntry) {
  xpp::TreeMap<int64_t, int> map;
  map.insert(0, 42);
  auto              kept  = map.begin();
  const auto       *value = &kept->second;
  constexpr int64_t kFar  = INT64_C(1) << 48;
  for (int i = 1; i <= 96; ++i) {
    map.insert(i, i);
    map.insert(-i, -i);
  }
  for (int i = 0; i < 96; ++i) {
    map.insert(-kFar - i, -i);
    map.insert(kFar + i, i);
  }
  EXPECT_TRUE(kept == map.find(0));
  auto next = kept;
  ASSERT_TRUE(++next != map.end());
  EXPECT_EQ(next->first, 1);
  EXPECT_TRUE(map.lower_bound(-kFar + 1) == map.find(-96));
  EXPECT_TRUE(map.upper_bound(96) == map.find(kFar));

  for (int i = 0; i < 96; ++i) {
    ASSERT_TRUE(map.remove(-kFar - i));
    ASSERT_TRUE(map.remove(kFar + i));
    ASSERT_TRUE(map.remove(-i - 1));
    ASSERT_TRUE(map.remove(i + 1));
  }
  ASSERT_EQ(map.len(), 1u);
  ASSERT_TRUE(map.begin() == kept);
  EXPECT_EQ(&kept->second, value);
  EXPECT_EQ(kept->second, 42);
  EXPECT_TRUE(++kept == map.end());
}

struct FailOnce {
  size_t fail_at  = 0;
  size_t attempts = 0;
  size_t live     = 0;

  xpp::Result<xpp::Span<uint8_t>, xpp::AllocError> allocate(xpp::Layout layout) {
    if (++attempts == fail_at) return xpp::err(xpp::AllocError{});
    auto block = xpp::GlobalAllocator{}.allocate(layout);
    if (block) ++live;
    return block;
  }

  void deallocate(void *ptr, xpp::Layout layout) {
    --live;
    xpp::GlobalAllocator{}.deallocate(ptr, layout);
  }
};

TEST(TreeMap, EveryAllocationDuringOrderedGrowthCanFailAndRetry) {
  using Value           = xpp::Box<int>;
  using Map             = xpp::TreeMap<int, Value, xpp::Less<int>, FailOnce>;
  constexpr int kStride = 8;
  // Count allocations on a successful pass, then fail each one in turn, including index splits.
  size_t allocations = 0;
  for (size_t fail_at = 0; fail_at <= allocations; ++fail_at) {
    SCOPED_TRACE(fail_at);
    Map   map;
    auto &alloc   = map.allocator();
    alloc.fail_at = fail_at;
    bool failed   = false;
    for (int i = 0; i < 128; ++i) {
      const int key = i * kStride;
      XPP_IF_OK(old, map.try_insert(key, Value::from_raw(new int(key)))) {
        ASSERT_FALSE(*old);
        continue;
      }
      ASSERT_EQ(alloc.attempts, fail_at);
      failed = true;
      EXPECT_FALSE(map.contains(key));
      ASSERT_EQ(map.len(), static_cast<size_t>(i));
      for (int prior = 0; prior < key; prior += kStride) {
        XPP_IF_SOME(value, map.get(prior)) {
          EXPECT_EQ(**value, prior);
        }
        else {
          FAIL() << "lost key " << prior;
        }
      }
      ASSERT_TRUE(map.try_insert(key, Value::from_raw(new int(key))));
      ASSERT_TRUE(map.contains(key));
    }
    if (!fail_at) allocations = alloc.attempts;
    EXPECT_EQ(failed, fail_at != 0);
    map.clear();
    EXPECT_EQ(alloc.live, 0u);
  }
  EXPECT_GT(allocations, 0u);
}

#if XPP_HAS_EXCEPTIONS
TEST(TreeMap, AssignmentTakesOverAllocatorWithoutThrowingMove) {
  struct Failure {};
  struct Alloc : xpp::GlobalAllocator {
    explicit Alloc(int id) : id(id) {}
    Alloc(const Alloc &)                     = default;
    Alloc &operator=(const Alloc &) noexcept = default;
    Alloc &operator=(Alloc &&) {
      throw Failure{};
    }
    int id;
  };
  using Map = xpp::TreeMap<int, int, xpp::Less<int>, Alloc>;
  Map source(Alloc{1});
  Map dest(Alloc{2});
  source.insert(11, 1);
  dest.insert(22, 2);
  ASSERT_NO_THROW(dest = source);
  EXPECT_EQ(dest.allocator().id, 1);
  EXPECT_TRUE(source.contains(11));
  EXPECT_TRUE(dest.contains(11));
  EXPECT_FALSE(dest.contains(22));
}
#endif

} // namespace
