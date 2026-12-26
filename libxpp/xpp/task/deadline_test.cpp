/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/task/budget.h>
#include <xpp/task/scope.h>
#include <xpp/task/spawn.h>
#include <xpp/task/state.h>
#include <xpp/test/runtime.h>

#include <x/base/event.h>

namespace xpp {
namespace {

TEST(TaskTest, SystemClockSupportsZeroImmediateAndExpiringScopes) {
  EventLoop loop;
  WaitScope wait(loop);
  bool      called = false;
  EXPECT_FALSE(task::scope_for(0, [&](task::Scope) { called = true; }).await());
  EXPECT_FALSE(called);
  EXPECT_EQ(task::scope_for(UINT64_MAX, [](task::Scope) { return 7; }).await().unwrap(), 7);
  EXPECT_TRUE(task::scope_for(10000, [](task::Scope) {}).await());
  EXPECT_FALSE(task::scope_for(1, [](task::Scope) { return after(100); }).await());
}

TEST(TaskDeadlineTest, QueuedDescendantCannotStartAfterInheritedDeadlineEvenWithGrace) {
  test::Runtime rt;
  auto          never   = async<int>();
  bool          invoked = false;
  auto          result  = task::scope_for(
    2,
    [&](task::Scope group) {
      group.spawn([&] {
        invoked = true;
        return std::move(never.first);
      });
      rt.elapse(2);
      return 8;
    },
    50);
  EXPECT_FALSE(result.await());
  EXPECT_EQ(rt.now_ms(), 2u);
  EXPECT_FALSE(invoked);
  EXPECT_TRUE(never.first);
  EXPECT_TRUE(never.second.is_pending());
  never.first = Promise<int>();
  EXPECT_FALSE(never.second.is_pending());
}

TEST(TaskDeadlineTest, SuspendedDescendantReleasesItsPromiseAtTheDeadline) {
  test::Runtime rt;
  auto          never   = async<int>();
  bool          invoked = false;
  auto          job     = rt.spawn([&] {
    return task::scope_for(2, [&](task::Scope group) {
      group.spawn([&] {
        invoked = true;
        return std::move(never.first);
      });
      return 8;
    });
  });
  rt.run_until_idle();
  ASSERT_TRUE(invoked);
  ASSERT_FALSE(never.first);
  ASSERT_TRUE(never.second.is_pending());
  rt.advance(1);
  EXPECT_FALSE(job.is_finished());
  EXPECT_TRUE(never.second.is_pending());
  rt.advance(1);
  EXPECT_EQ(rt.now_ms(), 2u);
  ASSERT_TRUE(job.is_finished());
  EXPECT_FALSE(never.second.is_pending());
  EXPECT_FALSE(job.join().await());
}

TEST(TaskDeadlineTest, OuterDeadlineStopsANestedScope) {
  test::Runtime rt;
  bool          entered = false;
  auto          result  = task::scope_for(2, [&](task::Scope) {
    return task::scope_for(60000, [&](task::Scope) {
      entered = true;
      return after(60000);
    });
  });
  EXPECT_FALSE(result.await());
  EXPECT_TRUE(entered);
  EXPECT_EQ(rt.now_ms(), 2u);
}

TEST(TaskTest, DeadlineAllowsCooperativeCleanupBeforeAbortingStragglers) {
  test::Runtime rt;
  bool          cleaned = false;
  auto          never   = async<void>();
  auto          job     = rt.spawn([&] {
    return task::scope_for(
      2,
      [&](task::Scope group) {
        group.spawn([&] { return std::move(never.first); });
        return task::cancelled().then(
          [&] { return task::yield_now().then([&] { cleaned = true; }); });
      },
      50);
  });
  rt.advance(2);
  EXPECT_TRUE(cleaned);
  EXPECT_TRUE(never.second.is_pending());
  EXPECT_FALSE(job.is_finished());
  EXPECT_FALSE(job.join().await());
  EXPECT_EQ(rt.now_ms(), 52u);
  EXPECT_FALSE(never.second.is_pending());
}

TEST(TaskTest, FirstFaultIsPreservedWhenCleanupOutlastsTheDeadline) {
  test::Runtime rt;
  auto          result = task::scope_for(
    30,
    [](task::Scope group) {
      group.spawn([] { return task::cancelled().then([] { return after(60); }); });
      group.spawn([] { throw std::underflow_error("first"); });
    },
    1000);
  EXPECT_THROW(result.await(), std::underflow_error);
  EXPECT_EQ(rt.now_ms(), 60u);
}

constexpr int kDeadlineMs = 2;
constexpr int kDeadlineNs = kDeadlineMs * 1000000;

TEST(TaskDeadlineTest, LastAcknowledgementSelectsSuccessOrTimeoutAtTheExactBoundary) {
  for (int offset = -1; offset <= 1; ++offset) {
    SCOPED_TRACE(offset);
    test::Runtime  rt;
    _::TaskCleanup cleanup;
    auto           job = rt.spawn([&] {
      return task::scope_for(kDeadlineMs, [&](task::Scope) {
        cleanup.begin();
        return 41;
      });
    });
    rt.run_until_idle();
    ASSERT_FALSE(job.is_finished());
    rt.elapse_ns(kDeadlineNs + offset);
    std::thread([&] { cleanup.finish(); }).join();
    // The loop observes the result after the deadline in all three cases.
    rt.elapse_ns(2);
    auto result = job.join().await();
    if (offset < 0) {
      ASSERT_TRUE(result);
      EXPECT_EQ(result.unwrap(), 41);
    } else {
      EXPECT_FALSE(result);
    }
  }
}

TEST(TaskDeadlineTest, FaultBeforeDeadlineSurvivesSlowCleanupAndLateTimer) {
  for (int offset = -1; offset <= 1; ++offset) {
    SCOPED_TRACE(offset);
    test::Runtime  rt;
    _::TaskCleanup cleanup;
    auto           job = rt.spawn([&] {
      return task::scope_for(kDeadlineMs, [&](task::Scope) {
        cleanup.begin();
        rt.elapse_ns(kDeadlineNs + offset);
        throw std::range_error("operation");
      });
    });
    rt.run_until_idle();
    rt.elapse_ns(2);
    rt.run_until_idle();
    EXPECT_FALSE(job.is_finished());
    cleanup.finish();
    if (offset < 0) {
      EXPECT_THROW(job.join().await(), std::range_error);
    } else {
      EXPECT_FALSE(job.join().await());
    }
  }
}

TEST(TaskDeadlineTest, ActiveWorkGetsOnlyTheUnexpiredPartOfGrace) {
  for (int offset = -1; offset <= 1; ++offset) {
    SCOPED_TRACE(offset);
    test::Runtime rt;
    bool          cleaned = false;
    auto          result  = task::scope_for(
      kDeadlineMs,
      [&](task::Scope) {
        rt.elapse_ns(2 * kDeadlineNs + offset);
        return task::yield_now().then([&] {
          EXPECT_TRUE(task::is_cancelled());
          cleaned = true;
        });
      },
      kDeadlineMs);
    EXPECT_FALSE(result.await());
    EXPECT_EQ(cleaned, offset < 0);
  }
}

TEST(TaskDeadlineTest, LateTimerDoesNotRoundTheEndOfGraceUpToAnotherMillisecond) {
  test::Runtime rt;
  auto          never = async<void>();
  auto          job   = rt.spawn([&] {
    return task::scope_for(
      kDeadlineMs,
      [&](task::Scope) {
        rt.elapse_ns(kDeadlineNs + 1);
        return std::move(never.first);
      },
      kDeadlineMs);
  });
  rt.run_until_idle();
  rt.elapse_ns(kDeadlineNs - 2);
  rt.run_until_idle();
  EXPECT_TRUE(never.second.is_pending());
  rt.elapse_ns(1);
  rt.run_until_idle();
  ASSERT_TRUE(job.is_finished());
  EXPECT_FALSE(never.second.is_pending());
  EXPECT_FALSE(job.join().await());
  EXPECT_EQ(rt.now_ns(), 2u * kDeadlineNs);
}

TEST(TaskDeadlineTest, FiniteDeadlineStillExpiresWhenTheClockSaturates) {
  test::Runtime rt;
  rt.elapse_ns(UINT64_MAX - 1);
  auto never = async<void>();
  auto job   = rt.spawn(
    [&] { return task::scope_for(1, [&](task::Scope) { return std::move(never.first); }); });
  rt.advance(1);
  ASSERT_TRUE(job.is_finished());
  EXPECT_FALSE(never.second.is_pending());
  EXPECT_FALSE(job.join().await());
  EXPECT_EQ(rt.now_ns(), UINT64_MAX);
}

TEST(TaskDeadlineTest, RegistrationFailureRejectsTheScopeAndSkipsItsFactory) {
  EventLoop      loop;
  WaitScope      wait(loop);
  _::TaskOptions options;
  options.scope       = true;
  options.timeout_ms  = 60000;
  options.start_timer = [](xTimerFunc, void *, xTimerFunc, uint64_t) -> xTimer { return nullptr; };
  bool invoked        = false;
  auto job            = _::submit_current([&] { invoked = true; }, options);
  EXPECT_THROW(job.join().await(), std::bad_alloc);
  EXPECT_FALSE(invoked);
  EXPECT_EQ(task::spawn([] { return 19; }).join().await(), 19);
}

} // namespace
} // namespace xpp
