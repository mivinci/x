/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/runtime.h>
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

namespace xpp {
namespace {
using sync::Mutex;

static_assert(!std::is_copy_constructible<Mutex<int>::Guard>::value, "guards are move-only");

TEST(AsyncMutexTest, InPlaceConstructionSharedOwnershipAndGuardTransfer) {
  struct alignas(64) Value {
    Value(int first, int second) : n(first + second) {}
    Value(const Value &) = delete;
    Value *operator&()   = delete;
    int    n;
  };
  Mutex<Value> first(3, 4);
  Mutex<Value> alias(first);
  Mutex<Value> other(1, 2);
  auto         pending = first.lock();
  EXPECT_TRUE(alias.try_lock());
  {
    auto held = pending.await();
    EXPECT_EQ(reinterpret_cast<uintptr_t>(held.operator->()) % alignof(Value), 0u);
    EXPECT_EQ(held->n, 7);
    ++held->n;
    EXPECT_FALSE(alias.try_lock());
    held = other.lock().await();
    EXPECT_EQ(held->n, 3);
    EXPECT_FALSE(other.try_lock());
    EXPECT_EQ(alias.try_lock().unwrap()->n, 8);
  }
  EXPECT_TRUE(other.try_lock());
  auto orphan = Mutex<Value>(4, 5).lock();
  EXPECT_EQ(orphan.await()->n, 9);
}

TEST(AsyncMutexTest, CancellingQueuedAndGrantedWaitersPreservesFifo) {
  EventLoop  loop;
  WaitScope  scope(loop);
  Mutex<int> mutex(0);
  auto       held = mutex.try_lock();
  Vec<int>   order;
  auto       submit = [&](int id) {
    return Executor::current().spawn([&, id] {
      return mutex.lock().then([&, id](Mutex<int>::Guard guard) {
        order.push(id);
        return ++*guard;
      });
    });
  };
  auto first  = submit(1);
  auto second = submit(2);
  auto third  = submit(3);
  auto fourth = submit(4);
  loop.run(RunMode::NoWait);
  ASSERT_TRUE(order.empty());
  second.abort();
  EXPECT_THROW(second.join().await(), TaskCancelled);
  held = none;
  EXPECT_FALSE(mutex.try_lock());
  first.abort();
  EXPECT_THROW(first.join().await(), TaskCancelled);
  EXPECT_EQ(fourth.join().await(), 2);
  EXPECT_EQ(third.join().await(), 1);
  ASSERT_EQ(order.len(), 2u);
  EXPECT_EQ(order[0], 3);
  EXPECT_EQ(order[1], 4);
  EXPECT_EQ(*mutex.lock().await(), 2);
}

TEST(AsyncMutexTest, CrossExecutorUpdatesAndTimedOutWaitsReleaseTheSlot) {
  auto runtime = Runtime::builder().workers(4).build().expect("runtime setup");
  Mutex<int>                  count;
  Vec<task::JoinHandle<void>> jobs;
  auto                        held = count.try_lock();
  EXPECT_FALSE(timeout(0, count.lock()).await());
  for (int i = 0; i < 128; ++i) {
    jobs.push(runtime.spawn(
      [count] { return count.lock().then([](Mutex<int>::Guard guard) { ++*guard; }); }));
  }
  held = none;
  for (auto &job : jobs)
    job.join().await();
  EXPECT_EQ(*count.lock().await(), 128);
}

TEST(AsyncMutexTest, WithLockAppliesOneUpdatePerCall) {
  auto runtime = Runtime::builder().workers(4).build().expect("runtime setup");
  Mutex<int>                 count(0);
  Vec<task::JoinHandle<int>> jobs;
  for (int i = 0; i < 512; ++i)
    jobs.push(
      runtime.spawn([count] { return count.with_lock([](int &value) { return ++value; }); }));
  int sum = 0;
  for (auto &job : jobs)
    sum += job.join().await();
  EXPECT_EQ(sum, 512 * 513 / 2);
  EXPECT_EQ(*count.try_lock().unwrap(), 512);
}

#if XPP_HAS_COROUTINES
TEST(AsyncMutexTest, CoroutineKeepsGuardOverSuspension) {
  EventLoop  loop;
  WaitScope  scope(loop);
  Mutex<int> value(2);
  auto       update = [&]() -> Promise<void> {
    auto guard = co_await value.lock();
    co_await after(1);
    EXPECT_FALSE(value.try_lock());
    *guard *= 3;
  };
  update().await();
  EXPECT_EQ(*value.lock().await(), 6);
}
#endif

} // namespace
} // namespace xpp
