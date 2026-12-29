/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/own.h>
#include <xpp/runtime.h>
#include <xpp/sync/semaphore.h>
#include <xpp/test/runtime.h>
#include <xpp/vec.h>

namespace xpp {
namespace {
using sync::Semaphore;

TEST(SemaphoreTest, CopiesShareCapacityAndPermitsTransferOwnership) {
  EXPECT_THROW(Semaphore(0), std::invalid_argument);
  Semaphore limit(2);
  auto      copy = limit;
  {
    auto first = limit.acquire();
    EXPECT_EQ(copy.available_permits(), 2u);
    auto held  = first.await();
    auto other = copy.try_acquire();
    ASSERT_TRUE(other);
    EXPECT_FALSE(limit.try_acquire());
    held = std::move(other).unwrap();
    EXPECT_EQ(copy.available_permits(), 1u);
  }
  EXPECT_EQ(limit.available_permits(), 2u);
}

TEST(SemaphoreTest, BoundedAcquireCountsAllWaitersAndExcludesHandoffs) {
  test::Runtime rt;
  Semaphore     slots(1);
  auto          permit = slots.acquire_bounded(0).await();
  ASSERT_TRUE(permit);
  EXPECT_FALSE(slots.acquire_bounded(0).await());
  auto head = slots.acquire().into_operation();
  EXPECT_FALSE(timeout(0, head.wait()).await());
  EXPECT_FALSE(slots.acquire_bounded(1).await());

  permit = none;
  // The head owns the grant before it polls again. One waiter can now
  // queue, and refreshing that wait keeps its original place.
  auto next = slots.acquire_bounded(1).into_operation();
  EXPECT_FALSE(timeout(0, next.wait()).await());
  EXPECT_FALSE(timeout(0, next.wait()).await());
  EXPECT_FALSE(slots.acquire_bounded(1).await());
  head.wait().await();
  EXPECT_TRUE(next.wait().await());
  EXPECT_EQ(slots.available_permits(), 1u);
}

TEST(SemaphoreTest, CancellationPassesReservationToOldestRemainingWaiter) {
  EventLoop loop;
  WaitScope scope(loop);
  Semaphore limit(1);
  auto      held = limit.try_acquire();
  Vec<int>  order;
  auto      executor = Executor::current();
  auto      enqueue  = [&](int id) {
    return executor.spawn([&, id] { return limit.with_permit([&, id] { order.push(id); }); });
  };
  auto first  = enqueue(1);
  auto second = enqueue(2);
  auto third  = enqueue(3);
  auto fourth = enqueue(4);
  loop.run(RunMode::NoWait);
  EXPECT_TRUE(order.empty());
  second.abort();
  EXPECT_THROW(second.join().await(), TaskCancelled);
  held = none;
  EXPECT_FALSE(limit.try_acquire());
  first.abort();
  EXPECT_THROW(first.join().await(), TaskCancelled);
  all(third.join(), fourth.join()).await();
  ASSERT_EQ(order.len(), 2u);
  EXPECT_EQ(order[0], 3);
  EXPECT_EQ(order[1], 4);
  EXPECT_EQ(limit.available_permits(), 1u);
}

TEST(SemaphoreTest, HoldsSlotThroughSuspensionAndReleasesBeforeThen) {
  EventLoop loop;
  WaitScope scope(loop);
  Semaphore limit(1);
  auto      signal    = async<int>();
  auto      operation = limit.with_permit([&] {
    EXPECT_EQ(limit.available_permits(), 0u);
    return std::move(signal.first);
  });
  auto      result    = spawn_local([&] {
                  return std::move(operation).then([&](int value) {
                    EXPECT_TRUE(limit.try_acquire());
                    return value;
                  });
                }).join();
  loop.run(RunMode::NoWait);
  EXPECT_FALSE(limit.try_acquire());
  signal.second.resolve(42);
  EXPECT_EQ(result.await(), 42);
}

TEST(SemaphoreTest, HandlesFailureTimeoutAndDrop) {
  Semaphore limit(1);
  EXPECT_THROW(limit.with_permit([] { throw std::runtime_error("test"); }).await(),
               std::runtime_error);
  auto blocked = async<void>();
  EXPECT_FALSE(timeout(0, limit.with_permit([&] { return std::move(blocked.first); })).await());
  EXPECT_FALSE(blocked.second.is_pending());
  auto held   = limit.try_acquire();
  bool called = false;
  EXPECT_FALSE(timeout(0, limit.with_permit([&] { called = true; })).await());
  EXPECT_FALSE(called);
  held = none;
  EXPECT_EQ(limit.available_permits(), 1u);
}

TEST(SemaphoreTest, MoveOnlyFactoryAndResult) {
  struct Job {
    Own<int>          value;
    Promise<Own<int>> operator()() {
      return resolve(std::move(value));
    }
  };
  auto op = Semaphore(1).with_permit(Job{Own<int>(new int(17))});
  EXPECT_EQ(*op.await(), 17);
}

TEST(SemaphoreTest, CapacityIsSharedAcrossWorkerLoops) {
  auto runtime = Runtime::builder().workers(4).build().expect("runtime setup");
  Semaphore                  limit(2);
  std::atomic<int>           running{0};
  Vec<task::JoinHandle<int>> jobs;
  for (int i = 0; i < 64; ++i) {
    jobs.push(runtime.spawn([limit, &running] {
      return limit.with_permit([&running] {
        int active = ++running;
        return after(1).then([&running, active] {
          --running;
          return active;
        });
      });
    }));
  }
  for (auto &job : jobs)
    EXPECT_LE(job.join().await(), 2);
  EXPECT_EQ(running.load(), 0);
  EXPECT_EQ(limit.available_permits(), 2u);
}

TEST(SemaphoreTest, CountsEveryPositiveCapacity) {
  const size_t max = std::numeric_limits<size_t>::max();
  for (size_t capacity : {size_t{2}, max / 2, max / 2 + 1, max - 1, max}) {
    Semaphore limit(capacity);
    EXPECT_EQ(limit.available_permits(), capacity);
    {
      auto first  = limit.acquire().await();
      auto second = limit.try_acquire();
      EXPECT_TRUE(second);
      EXPECT_EQ(limit.available_permits(), capacity - 2);
    }
    EXPECT_EQ(limit.available_permits(), capacity);
  }
}

TEST(SemaphoreTest, RaceBranchesKeepSeparatePlacesInTheQueue) {
  EventLoop loop;
  WaitScope scope(loop);
  for (bool cancel : {false, true}) {
    Semaphore limit(2);
    auto      a    = limit.try_acquire();
    auto      b    = limit.try_acquire();
    auto      both = Executor::current().spawn(
      [&] { return race(limit.with_permit([] {}), limit.with_permit([] {})); });
    auto single = spawn_local([&] { return limit.acquire(); }).join();
    loop.run(RunMode::NoWait);
    a = none;
    b = none; // Both permits go to the branches of one task.
    EXPECT_EQ(limit.available_permits(), 0u);
    EXPECT_FALSE(limit.try_acquire());
    if (cancel) both.abort();
    {
      auto permit = single.await();
      if (cancel)
        EXPECT_THROW(both.join().await(), TaskCancelled);
      else
        both.join().await();
      EXPECT_EQ(limit.available_permits(), 1u);
    }
    EXPECT_EQ(limit.available_permits(), 2u);
  }
}

TEST(SemaphoreTest, ContendedCancellationReturnsEveryPermit) {
  auto runtime = Runtime::builder().workers(4).build().expect("runtime setup");
  Semaphore                   limit(3);
  std::atomic<int>            running{0};
  Vec<task::JoinHandle<void>> jobs;
  for (int i = 0; i < 2048; ++i) {
    jobs.push(runtime.spawn([limit, i, &running]() -> Promise<void> {
      auto work = [&running] {
        EXPECT_LE(++running, 3);
        --running;
      };
      auto operation = limit.with_permit(work);
      if (i % 3 == 0) return timeout(0, std::move(operation)).then([](Option<Void>) {});
      if (i % 3 == 1) return race(std::move(operation), limit.with_permit(work));
      return operation;
    }));
  }
  for (auto &job : jobs)
    job.join().await();
  EXPECT_EQ(running.load(), 0);
  EXPECT_EQ(limit.available_permits(), 3u);
}

#if XPP_HAS_COROUTINES
TEST(SemaphoreTest, PermitLivesAcrossAwaitAndReleasesOnAbort) {
  EventLoop loop;
  WaitScope scope(loop);
  Semaphore limit(1);
  auto      task = Executor::current().spawn([&]() -> Promise<void> {
    auto permit = co_await limit.acquire();
    co_await after(60000);
  });
  loop.run(RunMode::NoWait);
  EXPECT_FALSE(limit.try_acquire());
  task.abort();
  EXPECT_THROW(task.join().await(), TaskCancelled);
  EXPECT_TRUE(limit.try_acquire());
}
#endif

} // namespace
} // namespace xpp
