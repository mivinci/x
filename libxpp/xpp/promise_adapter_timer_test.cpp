/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise_adapter_timer_test.cpp - Tests for TimerAdapter / Promise::after()
 */
#include <chrono>
#include <stdexcept>
#include <thread>

#include <gtest/gtest.h>
#include <xpp/promise.h>

namespace xpp {
namespace {

/* ───────────────────── after() tests ───────────────────── */

TEST(TimerAdapterTest, AfterBasic) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      start = std::chrono::steady_clock::now();
  after(50).await();
  auto ms =
    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
      .count();
  EXPECT_GE(ms, 40);
}

TEST(TimerAdapterTest, AfterZeroDelay) {
  EventLoop loop;
  WaitScope scope(loop);
  after(0).await();
  SUCCEED();
}

TEST(TimerAdapterTest, RejectsWhenNoLoopIsBound) {
  ASSERT_EQ(xEventLoopCurrent(), nullptr);
  EXPECT_THROW(after(0).await(), std::runtime_error);
}

TEST(TimerAdapterTest, UnboundWaitCanResumeAfterReenteringTheTimerLoop) {
  EventLoop     loop;
  Promise<void> timer;
  {
    WaitScope scope(loop);
    timer = after(0);
  }
  EXPECT_THROW(timer.await(), BlockingAwaitError);
  ASSERT_TRUE(timer);
  WaitScope scope(loop);
  timer.await();
}

TEST(TimerAdapterTest, LoopShutdownSettlesSurvivingPromise) {
  Promise<void> pending;
  {
    EventLoop loop;
    WaitScope scope(loop);
    pending = after(60000);
  }
  EXPECT_THROW(pending.await(), TaskCancelled);
}

TEST(TimerAdapterTest, RemoteDropBeforeFireOrDeferredStop) {
  EventLoop loop;
  WaitScope scope(loop);
  for (int delay : {0, 60000}) {
    auto        pending = after(delay);
    std::thread drop([&] { pending = {}; });
    drop.join();
    // Default runs due timers before posted stops. Either callback may
    // win, and only the winner should release the argument.
    loop.run();
    EXPECT_EQ(xEventLoopNextTimeout(loop.handle()), -1);
  }
}

TEST(TimerAdapterTest, AfterThenChain) {
  EventLoop loop;
  WaitScope scope(loop);
  int       val = 0;
  after(10).then([&val]() { val = 42; }).await();
  EXPECT_EQ(val, 42);
}

TEST(TimerAdapterTest, AfterCancelOnEarlyDestruction) {
  EventLoop loop;
  WaitScope scope(loop);
  {
    auto p = after(10000);
    (void)p;
  }
  after(10).await();
  SUCCEED();
}

TEST(TimerAdapterTest, AfterNestedAfter) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      t0 = std::chrono::steady_clock::now();
  after(10).then([]() { return after(20); }).await();
  auto ms =
    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
      .count();
  EXPECT_GE(ms, 25);
}

TEST(TimerAdapterTest, AfterSequentialWaits) {
  EventLoop loop;
  WaitScope scope(loop);
  after(10).await();
  after(10).await();
  SUCCEED();
}

TEST(TimerAdapterTest, AfterIndependentTimers) {
  EventLoop loop;
  WaitScope scope(loop);
  int       a = 0, b = 0;
  auto      pa = after(10).then([&]() { a = 42; });
  auto      pb = after(20).then([&]() { b = 99; });
  pa.await();
  pb.await();
  EXPECT_EQ(a, 42);
  EXPECT_EQ(b, 99);
}

} // namespace
} // namespace xpp
