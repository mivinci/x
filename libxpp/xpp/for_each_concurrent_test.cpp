/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/own.h>
#include <xpp/promise/combinators.h>
#include <xpp/sync/semaphore.h>
#include <xpp/task/spawn.h>
#include <xpp/vec.h>

#include <x/base/event.h>

namespace xpp {
namespace {

TEST(ForEachConcurrentTest, BorrowsRangeLazilyAndRejectsZeroLimit) {
  int            calls = 0;
  const Vec<int> empty;
  auto           visit = [&](int) {
    ++calls;
    return resolve();
  };
  EXPECT_THROW(for_each_concurrent(empty, 0, visit), std::invalid_argument);
  for_each_concurrent(empty, SIZE_MAX, visit).await();
  int  items[] = {1, 2, 3};
  auto batch   = for_each_concurrent(items, SIZE_MAX, visit);
  EXPECT_EQ(calls, 0);
  batch.await();
  EXPECT_EQ(calls, 3);
  EXPECT_THROW(for_each_concurrent(items, 1, [](int) { return Promise<void>(); }).await(),
               std::logic_error);
}

TEST(ForEachConcurrentTest, RefillsBehindASlowFirstItemAndReleasesBeforeReuse) {
  auto            first   = async<void>();
  int             items[] = {0, 1, 2, 3};
  int             next    = 0;
  sync::Semaphore slots(2);
  auto            visit = [&](int item) {
    EXPECT_EQ(next++, item);
    EXPECT_GT(slots.available_permits(), 0u);
    return slots.with_permit([&, item] {
      if (!item) return std::move(first.first);
      if (item == 3) first.second.resolve();
      return resolve();
    });
  };
  for_each_concurrent(items, items + 4, 2, visit).await();
  EXPECT_EQ(next, 4);
  EXPECT_EQ(slots.available_permits(), 2u);
}

TEST(ForEachConcurrentTest, DropReleasesAllChildrenWithoutPullingAnotherInput) {
  auto first   = async<void>();
  auto second  = async<void>();
  int  calls   = 0;
  int  items[] = {1, 2, 3};
  auto batch   = for_each_concurrent(items, 2, [&](int item) {
    ++calls;
    return item == 1 ? std::move(first.first) : std::move(second.first);
  });
  EXPECT_FALSE(timeout(0, std::move(batch)).await());
  EXPECT_EQ(calls, 2);
  EXPECT_FALSE(first.second.is_pending());
  EXPECT_FALSE(second.second.is_pending());
}

TEST(ForEachConcurrentTest, MoveOnlyErrorCancelsSiblingsBeforeContinuation) {
  using Outcome = Result<void, Own<int>>;
  auto first    = async<Outcome>();
  auto fail     = async<Outcome>();
  int  items[]  = {1, 2, 3};
  int  calls    = 0;
  auto batch    = for_each_concurrent(items, 2, [&](int item) {
    ++calls;
    return item == 1 ? std::move(first.first) : std::move(fail.first);
  });
  auto trigger  = lazy([&] {
    EXPECT_EQ(calls, 2);
    fail.second.resolve(Outcome(err, Own<int>(new int(42))));
  });
  auto done     = batch.then([&](Outcome result) {
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(*result.unwrap_err(), 42);
    EXPECT_FALSE(first.second.is_pending());
    EXPECT_EQ(calls, 2);
  });
  all(std::move(done), std::move(trigger)).await();
}

TEST(ForEachConcurrentTest, ImmediateFailureAndExceptionStopAdmission) {
  using Outcome     = Result<void, int>;
  const int items[] = {1, 2, 3, 4};
  int       calls   = 0;
  auto      result  = for_each_concurrent(items, 3, [&](int item) {
                  ++calls;
                  return resolve(item == 2 ? Outcome(err, item) : Outcome(ok));
                }).await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), 2);
  EXPECT_EQ(calls, 2);
  auto pending = async<void>();
  auto batch   = for_each_concurrent(items, 2, [&](int item) {
    if (item == 2) throw std::domain_error("step failed");
    return std::move(pending.first);
  });
  EXPECT_THROW(batch.await(), std::domain_error);
  EXPECT_FALSE(pending.second.is_pending());
}

TEST(ForEachConcurrentTest, AnErrorDropsTheOtherLoopsWaitBeforeContinuing) {
  using Outcome = Result<void, int>;
  EventLoop owner, local;
  WaitScope first(owner);
  int       items[] = {0, 1};
  for (bool delayed : {false, true}) {
    auto      foreign = after(60000).then([] { return Outcome(ok); });
    WaitScope second(local);
    auto      batch   = for_each_concurrent(items, 2, [&](int item) {
      if (!item) return std::move(foreign);
      if (delayed) return after(0).then([] { return Outcome(err, 7); });
      return resolve(Outcome(err, 7));
    });
    auto      handled = batch.then([](Outcome result) {
      EXPECT_TRUE(result.is_err());
      return after(0).then([] { return 42; });
    });
    EXPECT_EQ(handled.await(), 42);
  }
}

TEST(ForEachConcurrentTest, CanRetryWhenOnlyTheOtherLoopCanMakeProgress) {
  EventLoop owner, local;
  WaitScope first(owner);
  auto      foreign = after(0);
  int       items[] = {0, 1};
  int       calls   = 0;
  auto      batch   = for_each_concurrent(items, 2, [&](int item) {
    ++calls;
    if (!item) return std::move(foreign);
    return resolve();
  });
  {
    WaitScope second(local);
    EXPECT_THROW(batch.await(), BlockingAwaitError);
  }
  ASSERT_TRUE(batch);
  batch.await();
  EXPECT_EQ(calls, 2);
}

TEST(ForEachConcurrentTest, KeepsMoveOnlyCallableAliveAndSupportsALooplessWait) {
  struct Visitor {
    Own<int>                   count;
    Promise<Result<void, int>> operator()(int &value) {
      return lazy([this, &value] {
        value = ++*count;
        return Result<void, int>(ok);
      });
    }
  };
  int items[512] = {};
  ASSERT_TRUE(for_each_concurrent(items, 1, Visitor{Own<int>(new int(0))}).await());
  for (int i = 0; i < 512; ++i)
    EXPECT_EQ(items[i], i + 1);
}

TEST(ForEachConcurrentTest, DirectWaitDrivesLoopEvenWithContinuouslyReadyWork) {
  EventLoop loop;
  WaitScope scope(loop);
  int       items[512] = {};
  int       count      = 0;
  int       when_ran   = -1;
  auto      other      = spawn_local([&] { when_ran = count; }).join();
  for_each_concurrent(items, 8, [&](int) {
    ++count;
    return resolve();
  }).await();
  EXPECT_GT(when_ran, 0);
  EXPECT_LT(when_ran, count);
  other.await();
}

TEST(ForEachConcurrentTest, NeverStartsMoreThanTheLimitAcrossUnrelatedWakes) {
  EventLoop loop;
  WaitScope scope(loop);
  int       items[128] = {};
  int       active = 0, done = 0, peak = 0;
  auto      batch = for_each_concurrent(items, 7, [&](int &item) {
    EXPECT_EQ(item++, 0);
    ++active;
    if (active > peak) peak = active;
    return after(0).then([&] {
      --active;
      ++done;
    });
  });
  all(std::move(batch), after(0), after(0)).await();
  EXPECT_EQ(active, 0);
  EXPECT_EQ(peak, 7);
  EXPECT_EQ(done, 128);
}

TEST(ForEachConcurrentTest, WorkerCompletionsResumeTheOwnerWithoutLosingItems) {
  EventLoop loop;
  WaitScope scope(loop);
  int       items[512] = {};
  size_t    active     = 0;
  for_each_concurrent(items, 8, [&](int &item) {
    EXPECT_LT(active, 8u);
    ++active;
    return work([] { return 1; }).then([&](int value) {
      EXPECT_EQ(xEventLoopCurrent(), loop.handle());
      --active;
      item += value;
    });
  }).await();
  EXPECT_EQ(active, 0u);
  for (auto item : items)
    EXPECT_EQ(item, 1);
}

TEST(ForEachConcurrentTest, SpawnedBatchesGiveTheCompletionQueueTimeToDrain) {
  // Work can publish its result before the loop releases its captures.
  // Model that order without depending on worker timing.
  struct Queue {
    unsigned    outstanding = 0;
    unsigned    peak        = 0;
    static void release(void *arg) {
      --static_cast<Queue *>(arg)->outstanding;
    }
  } queue;
  EventLoop loop;
  WaitScope scope(loop);
  int       items[2048] = {};
  auto      batch       = [&] {
    return for_each_concurrent(items, 8, [&](int) {
      EXPECT_EQ(xEventLoopPost(loop.handle(), Queue::release, &queue), xErrno_Ok);
      ++queue.outstanding;
      if (queue.outstanding > queue.peak) queue.peak = queue.outstanding;
      return resolve();
    });
  };
  spawn_local([&] { return all(batch(), batch(), batch(), batch()); }).join().await();
  EXPECT_LE(queue.peak, 4u * 64);
  loop.run();
  EXPECT_EQ(queue.outstanding, 0u);
}

TEST(ForEachConcurrentTest, CancellationWhileRefillIsQueuedReleasesBorrowedInputs) {
  Promise<void> waiting;
  int           calls      = 0;
  int           items[256] = {};
  auto          visit      = [&](int) {
    ++calls;
    return resolve();
  };
  {
    EventLoop loop;
    WaitScope scope(loop);
    EXPECT_FALSE(timeout(0, for_each_concurrent(items, 8, visit)).await());
    const int dropped = calls;
    loop.run();
    EXPECT_EQ(calls, dropped);
    waiting = spawn_local([&] { return for_each_concurrent(items, 8, visit); }).join();
    loop.run(RunMode::Wait);
    EXPECT_GT(calls, dropped);
    EXPECT_LT(calls, dropped + 256);
  }
  EXPECT_THROW(waiting.await(), TaskCancelled);
}

#if XPP_HAS_COROUTINES
TEST(ForEachConcurrentTest, CoroutineBorrowsFactoryAcrossSuspension) {
  EventLoop loop;
  WaitScope scope(loop);
  int       items[] = {0, 1, 2};
  auto      batch   = for_each_concurrent(
    items, 2, [extra = Own<int>(new int(7))](int &item) -> Promise<Result<void, int>> {
      co_await after(0);
      item += *extra;
      co_return ok;
    });
  EXPECT_TRUE(batch.await());
  EXPECT_EQ(items[0], 7);
  EXPECT_EQ(items[1], 8);
  EXPECT_EQ(items[2], 9);
}
#endif

} // namespace
} // namespace xpp
