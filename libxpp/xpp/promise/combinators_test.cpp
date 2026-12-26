/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * combinators_test.cpp - Tests for xpp::all() and xpp::race()
 */
#include <chrono>
#include <stdexcept>
#include <string>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/own.h>
#include <xpp/promise/combinators.h>
#include <xpp/promise/test_helper.h>
#include <xpp/task/spawn.h>
#include <xpp/tuple.h>

#include <x/base/event.h>

namespace xpp {
namespace {

/* ───────────────────── all: immediate ───────────────────── */

TEST(AllTest, ImmediateHeterogeneous) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto t = xpp::all(xpp::resolve(42), xpp::resolve(std::string("hi"))).await();
  EXPECT_EQ(xpp::get<0>(t), 42);
  EXPECT_EQ(xpp::get<1>(t), "hi");
}

TEST(AllTest, ImmediateAllVoid) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::all(xpp::yield(), xpp::yield(), xpp::yield()).await();
  SUCCEED();
}

TEST(AllTest, ImmediateVoidAndValue) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto t = xpp::all(xpp::yield(), xpp::resolve(7)).await();
  EXPECT_EQ(xpp::get<1>(t), 7);
}

TEST(AllTest, ImmediateThreeTypes) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto t = xpp::all(xpp::resolve(1), xpp::resolve(2.5), xpp::resolve(std::string("three"))).await();
  EXPECT_EQ(xpp::get<0>(t), 1);
  EXPECT_DOUBLE_EQ(xpp::get<1>(t), 2.5);
  EXPECT_EQ(xpp::get<2>(t), "three");
}

/* ───────────────────── all: deferred ───────────────────── */

TEST(AllTest, DeferredHeterogeneous) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr1  = xpp::async<int>();
  auto p1   = std::move(pr1.first);
  auto r1   = std::move(pr1.second);
  auto pr2  = xpp::async<std::string>();
  auto p2   = std::move(pr2.first);
  auto r2   = std::move(pr2.second);

  auto t1 = schedule_resolve(r1, 99, 10);
  auto t2 = schedule_resolve(r2, std::string("deferred"), 30);

  auto t = xpp::all(std::move(p1), std::move(p2)).await();
  EXPECT_EQ(xpp::get<0>(t), 99);
  EXPECT_EQ(xpp::get<1>(t), "deferred");
}

TEST(AllTest, DeferredAllVoid) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr1  = xpp::async<void>();
  auto p1   = std::move(pr1.first);
  auto r1   = std::move(pr1.second);
  auto pr2  = xpp::async<void>();
  auto p2   = std::move(pr2.first);
  auto r2   = std::move(pr2.second);

  auto t1 = schedule_resolve(r1, 10);
  auto t2 = schedule_resolve(r2, 30);

  xpp::all(std::move(p1), std::move(p2)).await();
  SUCCEED();
}

TEST(AllTest, DeferredWithTimers) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto start = std::chrono::steady_clock::now();
  xpp::all(xpp::after(10), xpp::after(50)).await();
  auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_GE(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 40);
}

/* ───────────────────── all: chaining ───────────────────── */

TEST(AllTest, ThenChain) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int sum = xpp::all(xpp::resolve(10), xpp::resolve(20))
              .then([](xpp::Tuple<int, int> t) { return xpp::get<0>(t) + xpp::get<1>(t); })
              .await();
  EXPECT_EQ(sum, 30);
}

/* ───────────────────── race: immediate ───────────────────── */

TEST(RaceTest, ImmediateFirstWins) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int result = xpp::race(xpp::resolve(1), xpp::resolve(2)).await();
  EXPECT_EQ(result, 1);
}

TEST(RaceTest, ImmediateOneDeferred) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int result = xpp::race(xpp::resolve(42), xpp::after(100).then([] { return 99; })).await();
  EXPECT_EQ(result, 42);
}

/* ───────────────────── race: deferred ───────────────────── */

TEST(RaceTest, FasterTimerWins) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int result =
    xpp::race(xpp::after(50).then([] { return 1; }), xpp::after(10).then([] { return 2; })).await();
  EXPECT_EQ(result, 2);
}

TEST(RaceTest, DeferredViaResolver) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr1  = xpp::async<int>();
  auto p1   = std::move(pr1.first);
  auto r1   = std::move(pr1.second);
  auto pr2  = xpp::async<int>();
  auto p2   = std::move(pr2.first);
  auto r2   = std::move(pr2.second);

  auto t2 = schedule_resolve(r2, 77, 10); // r2 resolves first
  auto t1 = schedule_resolve(r1, 88, 50);

  int result = xpp::race(std::move(p1), std::move(p2)).await();
  EXPECT_EQ(result, 77);
}

/* ───────────────────── race: void ───────────────────── */

TEST(RaceTest, VoidRace) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::race(xpp::after(10), xpp::after(50)).await();
  SUCCEED();
}

TEST(RaceTest, VoidRaceImmediate) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::race(xpp::yield(), xpp::after(50)).await();
  SUCCEED();
}

/* ───────────────────── race: timeout pattern ───────────────────── */

TEST(RaceTest, TimeoutPattern) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  // Simulate: fetch takes 100ms, timeout is 10ms → timeout wins
  int result = xpp::race(xpp::after(100).then([] { return 200; }), // "fetch"
                         xpp::after(10).then([] { return -1; })    // timeout
                         )
                 .await();
  EXPECT_EQ(result, -1);
}

/* ───────────────────── race: destruction safety ───────────────────── */

TEST(RaceTest, TimerStoppedOnEarlyResolve) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  // When the immediate promise wins, the TimerPromiseNode must be
  // destroyed and its timer stopped. If the timer fires after the
  // node is destroyed, it would be a use-after-free.
  xpp::race(xpp::resolve(42), xpp::after(10000).then([] { return 0; })).await();

  // Run the loop briefly to ensure no crash from a stale timer
  xpp::after(50).await();
  SUCCEED();
}

/* ───────────────────── race: chaining ───────────────────── */

TEST(RaceTest, ThenChain) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int doubled = xpp::race(xpp::resolve(21), xpp::after(50).then([] { return 99; }))
                  .then([](int x) { return x * 2; })
                  .await();
  EXPECT_EQ(doubled, 42);
}

TEST(TimeoutTest, ReadyValuesNeedNoLoopAndKeepTheirType) {
  auto owned = timeout(1, resolve(Own<int>(new int(42)))).await();
  ASSERT_TRUE(owned);
  EXPECT_EQ(*owned.unwrap(), 42);
  int value                                          = 3;
  timeout(0, resolve<int &>(value)).await().unwrap() = 7;
  EXPECT_EQ(value, 7);
  EXPECT_TRUE(timeout(0, resolve()).await());
  auto empty = timeout(0, resolve(Option<int>(none))).await();
  ASSERT_TRUE(empty);
  EXPECT_FALSE(empty.unwrap());
  EXPECT_THROW(timeout(1, Promise<int>()), std::logic_error);
}

TEST(TimeoutTest, ZeroPollsOnceAndDropsPendingInputBeforeThen) {
  int  polls     = 0;
  auto pair      = async<void>();
  auto operation = lazy([&] {
    ++polls;
    return std::move(pair.first);
  });
  auto result    = timeout(0, std::move(operation));
  EXPECT_EQ(polls, 0);
  result
    .then([&](Option<Void> done) {
      EXPECT_FALSE(done);
      EXPECT_FALSE(pair.second.is_pending());
    })
    .await();
  EXPECT_EQ(polls, 1);
}

TEST(TimeoutTest, ALocalTimerCanWinAgainstAnUndrivenLoop) {
  EventLoop owner;
  EventLoop other;
  WaitScope outer(owner);
  auto      suspended = after(60000);
  auto      timed     = timeout(2, std::move(suspended));
  WaitScope inner(other);
  EXPECT_FALSE(timed.await());
}

TEST(TimeoutTest, DropsLoserAndPropagatesExceptions) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pair = async<int>();
  EXPECT_FALSE(timeout(1, std::move(pair.first)).await());
  EXPECT_FALSE(pair.second.is_pending());
  EXPECT_TRUE(timeout(60000, after(1)).await());
  auto failed = after(1).then([]() -> int { throw std::domain_error("failed"); });
  EXPECT_THROW(timeout(60000, std::move(failed)).await(), std::domain_error);
  // Default mode returns as soon as the last live timer is removed.
  loop.run();
}

#if XPP_HAS_COROUTINES
TEST(TimeoutTest, CoroutineCanRetryAfterExpiry) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      run = []() -> Promise<int> {
    auto expired = co_await timeout(1, after(60000));
    if (expired) co_return -1;
    auto result = co_await timeout(60000, after(1).then([] { return 42; }));
    co_return result.unwrap();
  };
  EXPECT_EQ(run().await(), 42);
}
#endif

TEST(RepeatWhileTest, ReadyStepsShareATurnAndYieldToOtherTasks) {
  EventLoop loop;
  WaitScope scope(loop);
  int       calls     = 0;
  auto      operation = repeat_while([&] { return resolve(++calls < 32769); });
  EXPECT_EQ(calls, 0);
  auto task  = spawn_local([&] { return std::move(operation); }).join();
  auto other = spawn_local([&] {
                 EXPECT_GT(calls, 0);
                 EXPECT_LT(calls, 32769);
               }).join();
  all(std::move(task), std::move(other)).await();
  EXPECT_EQ(calls, 32769);
}

TEST(RepeatWhileTest, KeepsPendingStepThroughSiblingWakesAndDropsItOnTimeout) {
  EventLoop loop;
  WaitScope scope(loop);
  int       calls     = 0;
  auto      step      = async<bool>();
  auto      operation = repeat_while([&] {
    ++calls;
    return std::move(step.first);
  });
  auto      result    = timeout(5, all(after(1), std::move(operation))).await();
  EXPECT_FALSE(result);
  EXPECT_EQ(calls, 1);
  EXPECT_FALSE(step.second.is_pending());
}

TEST(RepeatWhileTest, DirectWaitDispatchesAReadyTimerWithoutConsumingLoopStop) {
  EventLoop loop;
  WaitScope scope(loop);
  int       calls = 0;
  auto      steps = repeat_while([&] { return resolve(++calls < 4096); });
  loop.stop();
  race(after(0), std::move(steps)).await();
  EXPECT_GT(calls, 0);
  EXPECT_LT(calls, 4096);

  bool ran     = false;
  auto pending = spawn_local([&] { ran = true; }).join();
  loop.run(RunMode::NoWait);
  EXPECT_FALSE(ran);
  pending.await();
  EXPECT_TRUE(ran);
}

TEST(RepeatWhileTest, RetainsMoveOnlyStateAndReleasesEachStepBeforeTheNext) {
  struct Steps {
    Own<int> value;
    int     &live;

    Promise<bool> operator()() {
      EXPECT_EQ(live, 0);
      ++live;
      struct Step {
        explicit Step(int &live) : live(live) {}
        int &live;
        ~Step() {
          --live;
        }
      };
      auto guard = Arc<Step>::make(live);
      return resolve().then([this, guard] { return ++*value < 3; });
    }
  };
  int live = 0;
  repeat_while(Steps{Own<int>(new int(0)), live}).await();
  EXPECT_EQ(live, 0);
}

} // namespace
} // namespace xpp
