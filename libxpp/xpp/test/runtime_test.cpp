/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <stdexcept>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/task/join_set.h>
#include <xpp/test/runtime.h>
#include <xpp/timer.h>

#include <x/base/event.h>

namespace xpp {
namespace {

TEST(TestRuntime, AwaitVisitsDeadlinesInTimeOrder) {
  test::Runtime rt;
  EXPECT_EQ(rt.now_ns(), 0u);
  auto later = after(9);
  after(3).await();
  EXPECT_EQ(rt.now_ms(), 3u);
  later.await();
  EXPECT_EQ(rt.now_ms(), 9u);
}

TEST(TestRuntime, BlockOnPrefersTheOperationAtTheTimeoutBoundary) {
  test::Runtime rt;
  // The timeout is armed before the operation registers its final timer.
  auto result = rt.block_on([] { return timeout(5, after(2).then([] { return after(3); })); });
  EXPECT_TRUE(result);
  EXPECT_EQ(rt.now_ms(), 5u);
  EXPECT_FALSE(timeout(2, after(3)).await());
  EXPECT_EQ(rt.now_ms(), 7u);
}

TEST(TestRuntime, AdvanceDrainsContinuationsAtIntermediateDeadlines) {
  test::Runtime rt;
  auto          job = rt.spawn(
    [&] { return after(2).then([] { return after(3); }).then([&] { return rt.now_ms(); }); });
  rt.advance(8);
  ASSERT_TRUE(job.is_finished());
  EXPECT_EQ(job.join().await(), 5u);
  EXPECT_EQ(rt.now_ms(), 8u);
}

TEST(TestRuntime, ElapseMovesOnlyTheClockEvenInsideACallback) {
  test::Runtime rt;
  rt.elapse_ns(1);
  bool  fired = false;
  Timer second(3, 0, [&] { fired = true; });
  Timer first(1, 0, [&] {
    rt.elapse(2);
    rt.elapse_ns(1);
    EXPECT_FALSE(fired);
  });
  rt.elapse_ns(999999);
  rt.run_until_idle();
  EXPECT_EQ(rt.now_ns(), 1000000u);
  rt.elapse_ns(1);
  EXPECT_TRUE(first.is_active());
  rt.run_until_idle();
  EXPECT_TRUE(fired);
  EXPECT_EQ(rt.now_ns(), 3000002u);
}

TEST(TestRuntime, RepeatingTimerStopsItselfDuringAdvance) {
  test::Runtime         rt;
  std::vector<uint64_t> ticks;
  Timer                 timer(2, 3, [&] {
    ticks.push_back(rt.now_ms());
    if (ticks.size() == 3) timer.stop();
  });
  rt.advance(20);
  EXPECT_EQ(ticks, (std::vector<uint64_t>{2, 5, 8}));
  EXPECT_FALSE(timer.is_active());
}

TEST(TestRuntime, SaturatingTimeRetiresTheFinalTickAndKeepsOneShotsUsable) {
  test::Runtime rt;
  int           ticks = 0;
  Timer         timer(1, [&] { ++ticks; });
  rt.elapse(UINT64_MAX);
  rt.run_until_idle(4);
  EXPECT_EQ(rt.now_ns(), UINT64_MAX);
  EXPECT_EQ(ticks, 1);
  EXPECT_FALSE(timer.is_active());
  after(1).await();
  EXPECT_EQ(rt.now_ns(), UINT64_MAX);
}

TEST(TestRuntime, TurnLimitAndReentrantDriveLeaveTheLoopUsable) {
  test::Runtime rt;
  int           ticks = 0;
  Timer         timer(1, [&] {
    ++ticks;
    EXPECT_THROW(rt.run_until_idle(), BlockingAwaitError);
    EXPECT_THROW(rt.advance(1), BlockingAwaitError);
    EXPECT_THROW(rt.shutdown(), BlockingAwaitError);
  });
  EXPECT_THROW(rt.advance(100, 5), std::runtime_error);
  EXPECT_GT(ticks, 0);
  EXPECT_LT(rt.now_ms(), 100u);
  timer.stop();
  rt.advance(100);
  EXPECT_GE(rt.now_ms(), 100u);
}

TEST(TestRuntime, TimersAreCancelledWhicheverOwnerDiesFirst) {
  Promise<void> pending;
  Own<Timer>    survivor;
  {
    test::Runtime rt;
    {
      auto  dropped = after(1);
      Timer timer(1, 0, [] { ADD_FAILURE(); });
    }
    rt.run_until_idle();
    EXPECT_EQ(xEventLoopNextTimeout(EventLoop::current()), -1);
    rt.advance(2);
    pending = after(5);
    survivor.reset(new Timer(5, 0, [] { ADD_FAILURE(); }));
    ASSERT_TRUE(survivor->is_active());
  }
  EXPECT_FALSE(survivor->is_active());
  EXPECT_THROW(pending.await(), TaskCancelled);
}

TEST(TestRuntime, NestedClocksAreIndependentAndRestoreEachLoop) {
  EventLoop loop;
  WaitScope wait(loop);
  {
    test::Runtime outer;
    auto          pending = after(4);
    {
      test::Runtime inner;
      EXPECT_TRUE(inner.executor().is_current());
      EXPECT_FALSE(outer.executor().is_current());
      EXPECT_THROW(outer.advance(1), std::logic_error);
      EXPECT_THROW(outer.block_on([] {}), std::logic_error);
      EXPECT_THROW(outer.shutdown(), std::logic_error);
      after(10).await();
      EXPECT_EQ(inner.now_ms(), 10u);
    }
    EXPECT_TRUE(outer.executor().is_current());
    EXPECT_EQ(outer.now_ms(), 0u);
    pending.await();
    EXPECT_EQ(outer.now_ms(), 4u);
  }
  EXPECT_EQ(EventLoop::current(), loop.handle());
}

TEST(TestRuntime, ScopedChildrenRequireTheSameClock) {
  auto          real = Runtime::builder().build().expect("runtime setup");
  test::Runtime outer;
  test::Runtime rt;
  auto          result = task::scope_for(2, [&](task::Scope group) {
    task::JoinSet<int> jobs(group);
    EXPECT_THROW(jobs.spawn_on(real.executor(), [] { return 1; }), std::logic_error);
    EXPECT_THROW(jobs.spawn_on(outer.executor(), [] { return 2; }), std::logic_error);
    EXPECT_TRUE(jobs.empty());
    return 3;
  });
  EXPECT_EQ(result.await().unwrap(), 3);
  EXPECT_EQ(rt.now_ns(), 0u);
}

TEST(TestRuntime, ShutdownUsesVirtualGraceAndRestoresThePreviousLoop) {
  EventLoop     loop;
  WaitScope     wait(loop);
  test::Runtime rt;
  auto          cooperative = rt.spawn(
    [] { return task::cancelled().then([] { return after(2); }).then([] { return 31; }); });
  auto stubborn = rt.spawn([] { return after(60000); });
  rt.run_until_idle();
  rt.shutdown(40);
  EXPECT_EQ(EventLoop::current(), loop.handle());
  EXPECT_EQ(rt.now_ms(), 40u);
  EXPECT_EQ(cooperative.join().await(), 31);
  EXPECT_THROW(stubborn.join().await(), TaskCancelled);
  EXPECT_THROW(rt.block_on([] {}), ExecutorClosed);
  EXPECT_THROW(rt.spawn([] {}).join().await(), ExecutorClosed);
  rt.shutdown();
  EXPECT_EQ(EventLoop::current(), loop.handle());
}

TEST(TestRuntime, FinalCleanupCanRunOnAnotherThreadAfterLoopDestruction) {
  _::TaskCleanup       cleanup;
  Promise<Option<int>> result;
  {
    test::Runtime rt;
    auto          job = rt.spawn([&] {
      return task::scope_for(4, [&](task::Scope) {
        cleanup.begin();
        return 41;
      });
    });
    rt.run_until_idle();
    ASSERT_FALSE(job.is_finished());
    result = job.join();
  }
  std::thread([&] { cleanup.finish(); }).join();
  EXPECT_THROW(result.await(), TaskCancelled);
}

TEST(TestRuntime, RemoteThreadCanSubmitButOnlyTheOwnerCanDrive) {
  test::Runtime rt;
  auto          executor = rt.executor();
  Promise<void> done;
  std::thread   sender([&] {
    EXPECT_THROW(rt.advance(1), std::logic_error);
    EXPECT_THROW(rt.run_until_idle(), std::logic_error);
    EXPECT_THROW(rt.block_on([] {}), std::logic_error);
    auto job = executor.spawn([&] {
      EXPECT_TRUE(executor.is_current());
      return after(4);
    });
    done     = job.join();
  });
  sender.join();
  done.await();
  EXPECT_EQ(rt.now_ms(), 4u);
}

TEST(TestRuntime, CallbackFailureStopsTheTimerAndLeavesTheLoopUsable) {
  test::Runtime rt;
  Timer         timer(2, [] { throw std::range_error("tick"); });
  EXPECT_THROW(rt.advance(2), std::range_error);
  EXPECT_FALSE(timer.is_active());
  after(1).await();
  EXPECT_EQ(rt.now_ms(), 3u);
}

#if XPP_HAS_COROUTINES
TEST(TestRuntime, CoroutineResumesOnTheSameClock) {
  test::Runtime rt;
  auto          run = [&]() -> Promise<uint64_t> {
    co_await after(2);
    co_await after(3);
    co_return rt.now_ms();
  };
  EXPECT_EQ(rt.block_on(run), 5u);
}
#endif

} // namespace
} // namespace xpp
