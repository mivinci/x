/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/executor.h>
#include <xpp/own.h>
#include <xpp/sync/semaphore.h>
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
  auto      result    = spawn(std::move(operation).then([&](int value) {
    EXPECT_TRUE(limit.try_acquire());
    return value;
  }));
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
  Runtime              runtime(4);
  Semaphore            limit(2);
  std::atomic<int>     running{0};
  Vec<JoinHandle<int>> jobs;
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
