/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/sync/list.h>

namespace {

// Check the actual destinations of moves, including the queue's own storage.
template <size_t Alignment> struct alignas(Alignment) Message {
  int &live;
  int  value;

  Message(int &live, int value) : live(live), value(value) {
    ++live;
  }
  Message(Message &&other) : live(other.live), value(other.value) {
    EXPECT_EQ(reinterpret_cast<uintptr_t>(this) % Alignment, 0u);
    other.value = -1;
    ++live;
  }
  ~Message() {
    --live;
  }
};

template <size_t Alignment> void check_storage() {
  using Value = Message<Alignment>;
  int live    = 0;
  {
    auto  queue = xpp::sync::list::channel<Value>(2);
    Value first(live, 1), second(live, 2), third(live, 3);
    ASSERT_TRUE(queue.first.try_push(first));
    ASSERT_TRUE(queue.first.try_push(second));
    EXPECT_FALSE(queue.first.try_push(third));
    EXPECT_EQ(third.value, 3);
    auto rx   = std::move(queue.second);
    auto item = rx.try_pop();
    ASSERT_TRUE(item);
    EXPECT_EQ(item.unwrap().value, 1);
    ASSERT_TRUE(queue.first.try_push(third));
    // Both slots are occupied when the wrapped ring is destroyed.
  }
  EXPECT_EQ(live, 0);
  {
    auto queue = xpp::sync::list::unbounded_channel<Value>();
    for (int i = 0; i < 4; ++i)
      queue.first.push(Value(live, i));
    auto item = queue.second.try_pop();
    ASSERT_TRUE(item);
    EXPECT_EQ(item.unwrap().value, 0);
    EXPECT_EQ(live, 4);
  }
  EXPECT_EQ(live, 0);
}

TEST(ListStorageTest, OverAlignedMoveOnlyValues) {
  check_storage<64>();
  check_storage<128>();
}

TEST(ListStorageTest, RejectsOverflowBeforeAllocatingSlots) {
  using Value      = Message<128>;
  const size_t cap = std::numeric_limits<size_t>::max() / sizeof(Value) + 1;
  EXPECT_THROW(xpp::sync::list::channel<Value>(cap), std::bad_array_new_length);
}

TEST(ListStorageTest, ThrowingMoveReleasesUnlinkedNode) {
  struct Value {
    int  &live;
    bool &fail;
    Value(int &live, bool &fail) : live(live), fail(fail) {
      ++live;
    }
    Value(Value &&other) : live(other.live), fail(other.fail) {
      if (fail) throw std::runtime_error("move");
      ++live;
    }
    ~Value() {
      --live;
    }
  };
  int  live  = 0;
  bool fail  = false;
  auto queue = xpp::sync::list::unbounded_channel<Value>();
  queue.first.push(Value(live, fail));
  queue.first.push(Value(live, fail));
  fail = true;
  EXPECT_THROW(queue.second.try_pop(), std::runtime_error);
  EXPECT_EQ(live, 1);
  fail = false;
  EXPECT_TRUE(queue.second.try_pop());
  EXPECT_TRUE(queue.second.empty());
  EXPECT_EQ(live, 0);
}

} // namespace
