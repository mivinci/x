/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <type_traits>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/sync/wait_queue.h>

namespace xpp {
namespace {

struct Entry : sync::_::Waiter {
  explicit Entry(int id) : id(id) {}
  int id;
};
using Queue = sync::_::WaitQueue<Entry>;

static_assert(!std::is_copy_constructible<Entry>::value, "a linked node cannot be copied");
static_assert(!std::is_move_constructible<Entry>::value, "a linked node cannot be moved");
static_assert(!std::is_copy_constructible<Queue>::value, "nodes point back at their queue");

void count_wake(void *count) {
  ++*static_cast<int *>(count);
}

TEST(WaitQueueTest, UpdatesInPlaceAndTakesEachWaiterOnce) {
  EventLoop loop;
  WaitScope scope(loop);
  int       stale = 0, fresh = 0;
  auto      old_waker = PromiseWaker::create_with_wake_cb(count_wake, &stale);
  auto      new_waker = PromiseWaker::create_with_wake_cb(count_wake, &fresh);
  Queue     queue;
  Entry     first(1), second(2), third(3);
  EXPECT_TRUE(queue.empty());
  EXPECT_EQ(queue.front(), nullptr);
  EXPECT_FALSE(queue.take(first));

  EXPECT_FALSE(queue.register_or_update(first, old_waker));
  EXPECT_FALSE(queue.register_or_update(second, old_waker));
  EXPECT_FALSE(queue.register_or_update(third, old_waker));
  EXPECT_TRUE(queue.register_or_update(first, new_waker));
  ASSERT_EQ(queue.front(), &first); // A new waker keeps the position.

  EXPECT_TRUE(queue.take(second));
  EXPECT_FALSE(queue.take(second));
  auto waker = queue.take(first);
  ASSERT_TRUE(waker);
  waker.unwrap().wake();
  ASSERT_EQ(queue.front(), &third);

  EXPECT_FALSE(queue.register_or_update(first, new_waker)); // Rejoins at the tail.
  EXPECT_EQ(queue.front(), &third);
  EXPECT_TRUE(queue.take(third));
  EXPECT_TRUE(queue.take(first));
  EXPECT_TRUE(queue.empty());
  loop.run(RunMode::NoWait);
  EXPECT_EQ(stale, 0);
  EXPECT_EQ(fresh, 1);
}

} // namespace
} // namespace xpp
