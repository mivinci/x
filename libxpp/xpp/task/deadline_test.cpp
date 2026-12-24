/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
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

#include <x/base/event.h>

namespace xpp {
namespace {

TEST(TaskTest, DeadlineCoversBodyAndDescendantsAndZeroSkipsFactory) {
  EventLoop loop;
  WaitScope wait(loop);
  bool      called = false;
  EXPECT_FALSE(task::scope_for(0, [&](task::Scope) { called = true; }).await());
  EXPECT_FALSE(called);
  EXPECT_EQ(task::scope_for(UINT64_MAX, [](task::Scope) { return 7; }).await().unwrap(), 7);
  EXPECT_TRUE(task::scope_for(10000, [](task::Scope) {}).await());
  auto never  = async<int>();
  auto result = task::scope_for(2, [&](task::Scope group) {
    group.spawn([&] { return std::move(never.first); });
    return 8;
  });
  EXPECT_FALSE(result.await());
  EXPECT_FALSE(never.second.is_pending());
  EXPECT_FALSE(task::scope_for(2, [](task::Scope) {
                 return task::scope_for(60000, [](task::Scope) { return after(60000); });
               }).await());
}

TEST(TaskTest, DeadlineAllowsCooperativeCleanupBeforeAbortingStragglers) {
  EventLoop loop;
  WaitScope wait(loop);
  bool      cleaned = false;
  auto      never   = async<void>();
  auto      result  = task::scope_for(
    2,
    [&](task::Scope group) {
      group.spawn([&] { return std::move(never.first); });
      return task::cancelled().then(
        [&] { return task::yield_now().then([&] { cleaned = true; }); });
    },
    50);
  EXPECT_FALSE(result.await());
  EXPECT_TRUE(cleaned);
  EXPECT_FALSE(never.second.is_pending());
}

TEST(TaskTest, FirstFaultIsPreservedWhenCleanupOutlastsTheDeadline) {
  EventLoop loop;
  WaitScope wait(loop);
  auto      result = task::scope_for(
    30,
    [](task::Scope group) {
      group.spawn([] { return task::cancelled().then([] { return after(60); }); });
      group.spawn([] { throw std::underflow_error("first"); });
    },
    1000);
  EXPECT_THROW(result.await(), std::underflow_error);
}

// The real loop owns the alarms. Move the tree's clock past their deadlines
// without first letting the timer backend run.
class TaskDeadlineTest : public ::testing::Test {
protected:
  EventLoop                    loop;
  WaitScope                    wait{loop};
  _::TaskOptions               options;
  static std::atomic<uint64_t> now;
  static constexpr uint64_t    deadline = 60000ULL * 1000000;

  TaskDeadlineTest() {
    now                = 0;
    options.scope      = true;
    options.timeout_ms = 60000;
    options.clock.now  = [] { return now.load(); };
  }

  template <class F>
  auto submit(F fn) -> decltype(_::submit(_::LoopState::get(loop.handle()), lazy(std::move(fn)),
                                          options)) {
    return _::submit(_::LoopState::get(loop.handle()), lazy(std::move(fn)), options);
  }
};

std::atomic<uint64_t> TaskDeadlineTest::now{0};

TEST_F(TaskDeadlineTest, LastAcknowledgementSelectsSuccessOrTimeoutAtTheExactBoundary) {
  for (int offset = -1; offset <= 1; ++offset) {
    now = 0;
    _::TaskCleanup cleanup;
    auto           job = submit([&] {
      cleanup.begin();
      return 41;
    });
    loop.run(RunMode::NoWait);
    now = deadline + offset;
    std::thread done([&] { cleanup.finish(); });
    done.join();
    now = deadline + 1000;
    if (offset < 0) {
      EXPECT_EQ(job.join().await(), 41);
    } else {
      EXPECT_THROW(job.join().await(), _::ScopeExpired);
    }
  }
}

TEST_F(TaskDeadlineTest, FaultBeforeDeadlineSurvivesSlowCleanupAndLateTimer) {
  for (int offset = -1; offset <= 1; ++offset) {
    now = 0;
    _::TaskCleanup cleanup;
    auto           job = submit([&] {
      cleanup.begin();
      now = deadline + offset;
      throw std::range_error("operation");
    });
    loop.run(RunMode::NoWait);
    now = deadline + 1000;
    cleanup.finish();
    if (offset < 0) {
      EXPECT_THROW(job.join().await(), std::range_error);
    } else {
      EXPECT_THROW(job.join().await(), _::ScopeExpired);
    }
  }
}

TEST_F(TaskDeadlineTest, QueuedDescendantCannotStartAfterInheritedDeadlineEvenWithGrace) {
  options.grace_ms = 60000;
  bool invoked     = false;
  auto job         = submit([&] {
    _::TaskOptions child;
    child.parent = _::TaskContext::current_task();
    _::submit_current(lazy([&] { invoked = true; }), child);
    now = deadline;
  });
  EXPECT_THROW(job.join().await(), _::ScopeExpired);
  EXPECT_FALSE(invoked);
}

TEST_F(TaskDeadlineTest, ActiveWorkGetsOnlyTheUnexpiredPartOfGrace) {
  options.grace_ms = 60000;
  for (int offset = -1; offset <= 1; ++offset) {
    now          = 0;
    bool cleaned = false;
    auto job     = submit([&] {
      now = 2 * deadline + offset;
      return task::yield_now().then([&] {
        EXPECT_TRUE(task::is_cancelled());
        cleaned = true;
      });
    });
    EXPECT_THROW(job.join().await(), _::ScopeExpired);
    EXPECT_EQ(cleaned, offset < 0);
  }
}

TEST_F(TaskDeadlineTest, RegistrationFailureRejectsTheScopeAndSkipsItsFactory) {
  options.clock.start = [](xTimerFunc, void *, xTimerFunc, uint64_t, uint64_t) -> xTimer {
    return nullptr;
  };
  bool invoked = false;
  auto job     = submit([&] { invoked = true; });
  EXPECT_THROW(job.join().await(), std::bad_alloc);
  EXPECT_FALSE(invoked);
  EXPECT_EQ(task::spawn([] { return 19; }).join().await(), 19);
}

} // namespace
} // namespace xpp
