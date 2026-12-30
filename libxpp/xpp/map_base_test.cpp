/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "map_base.h"

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/box.h>
#include <xpp/flat_map.h>
#include <xpp/hash_map.h>
#include <xpp/string.h>
#include <xpp/tree_map.h>

namespace {

template <class Map> void check_text_keys() {
  Map  map;
  auto text = xpp::String::from_utf8("a\0b", 3);
  ASSERT_TRUE(text);
  EXPECT_FALSE(map.insert(*text, 5));
  EXPECT_FALSE(map.contains("a"));
  EXPECT_TRUE(map.contains(text->as_str()));
  EXPECT_EQ(++map.entry(*text).or_insert(42), 6);
  auto old = map.insert(*text, 9);
  ASSERT_TRUE(old);
  EXPECT_EQ(old.unwrap(), 6);
  auto duplicate = map.entry(*text).try_or_insert(42);
  ASSERT_TRUE(duplicate);
  EXPECT_FALSE(duplicate->inserted);
  EXPECT_EQ(duplicate->value, 9);
  const Map &borrowed = map;
  static_assert(std::is_same<decltype(borrowed.get(*text)), xpp::Option<const int &>>::value,
                "a const map must lend a const value");
  for (auto entry : map) {
    static_assert(std::is_same<decltype(entry.first), const xpp::String &>::value,
                  "iteration must not allow key mutation");
    EXPECT_EQ(entry.first, *text);
    ++entry.second;
  }
  auto value = borrowed.get(text->as_str());
  ASSERT_TRUE(value);
  EXPECT_EQ(value.unwrap(), 10);
  auto removed = map.remove(text->as_str());
  ASSERT_TRUE(removed);
  EXPECT_EQ(removed.unwrap(), 10);
  EXPECT_TRUE(map.empty());
  EXPECT_FALSE(map.remove(*text));
}

TEST(Map, BorrowedLookupRetainsEmbeddedNulAndMutableValue) {
  check_text_keys<xpp::HashMap<xpp::String, int>>();
  check_text_keys<xpp::TreeMap<xpp::String, int>>();
  check_text_keys<xpp::FlatMap<xpp::String, int>>();
}

template <class Map> void check_move_only() {
  Map map;
  for (int i = 75; i >= 0; --i)
    map.insert(i, xpp::Box<int>::from_raw(new int(i)));
  Map moved(std::move(map));
  EXPECT_TRUE(map.empty());
  map = std::move(moved);
  EXPECT_TRUE(moved.empty());
  for (int i = 0; i <= 75; ++i) {
    auto old = map.insert(i, xpp::Box<int>::from_raw(new int(-i)));
    ASSERT_TRUE(old);
    EXPECT_EQ(*old.unwrap(), i);
    XPP_IF_SOME(removed, map.remove(i)) {
      EXPECT_EQ(**removed, -i);
    }
    else {
      FAIL() << "missing move-only value for " << i;
    }
  }
  EXPECT_TRUE(map.empty());
}

TEST(Map, MoveOnlyValuesSurviveGrowthReplacementAndRemoval) {
  check_move_only<xpp::HashMap<int, xpp::Box<int>>>();
  check_move_only<xpp::TreeMap<int, xpp::Box<int>>>();
  check_move_only<xpp::FlatMap<int, xpp::Box<int>>>();
}

struct Token {
  explicit Token(int id) : id(id) {}
  Token(Token &&) noexcept      = default;
  Token    &operator=(Token &&) = delete;
  const int id;
};

template <class Map> void check_immutable_member() {
  Map map;
  map.insert(2, Token(10));
  map.insert(1, Token(7));
  auto old = map.insert(2, Token(11));
  ASSERT_TRUE(old);
  EXPECT_EQ(old.unwrap().id, 10);
  ASSERT_TRUE(map.remove(1));
  ASSERT_TRUE(map.contains(2));
  EXPECT_EQ(map.find(2)->second.id, 11);
}

TEST(Map, ReplacingMoveOnlyValueRequiresNoAssignment) {
  check_immutable_member<xpp::HashMap<int, Token>>();
  check_immutable_member<xpp::TreeMap<int, Token>>();
  check_immutable_member<xpp::FlatMap<int, Token>>();
}

struct Counts {
  bool   failing     = false;
  size_t allocations = 0;
  size_t frees       = 0;
};

struct Limited {
  Counts *state;

  xpp::Result<xpp::Span<uint8_t>, xpp::AllocError> allocate(xpp::Layout layout) const {
    if (state->failing) return xpp::err(xpp::AllocError{});
    ++state->allocations;
    return xpp::GlobalAllocator{}.allocate(layout);
  }

  void deallocate(void *ptr, xpp::Layout layout) const {
    ++state->frees;
    xpp::GlobalAllocator{}.deallocate(ptr, layout);
  }
};

template <class Map> void check_allocation() {
  Counts source, dest;
  {
    Map map(Limited{&source});
    EXPECT_EQ(source.allocations, 0u);
    ASSERT_TRUE(map.try_insert(40, 3));
    source.failing = true;
    auto replaced  = map.try_insert(40, 4);
    ASSERT_TRUE(replaced);
    ASSERT_TRUE(*replaced);
    EXPECT_EQ(replaced->unwrap(), 3);
    int next = 0;
    while (next < 32 && map.try_insert(next, next * 2))
      ++next;
    ASSERT_LT(next, 32);
    EXPECT_EQ(map.len(), static_cast<size_t>(next + 1));
    EXPECT_FALSE(map.contains(next));
    source.failing = false;
    ASSERT_TRUE(map.try_insert(next, next * 2));
    Map target(Limited{&dest});
    target.insert(-1, -1);
    target = std::move(map);
    EXPECT_EQ(dest.allocations, dest.frees);
    EXPECT_EQ(target.allocator().state, &source);
    EXPECT_TRUE(map.empty());
    EXPECT_FALSE(target.contains(-1));
    EXPECT_EQ(target.entry(40).or_insert(-1), 4);
    for (int i = 0; i <= next; ++i) {
      auto value = target.get(i);
      ASSERT_TRUE(value);
      EXPECT_EQ(value.unwrap(), i * 2);
    }
  }
  EXPECT_EQ(source.allocations, source.frees);
}

TEST(Map, AllocationFailureAndRetryPreserveEntriesAndAllocatorOwnership) {
  check_allocation<xpp::HashMap<int, int, xpp::DefaultHash<int>, xpp::Equal<int>, Limited>>();
  check_allocation<xpp::TreeMap<int, int, xpp::Less<int>, Limited>>();
  check_allocation<xpp::FlatMap<int, int, xpp::Less<int>, Limited>>();
}

} // namespace
