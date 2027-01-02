/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "event_timer_test_helpers.h"

#include <chrono>
#include <climits>
#include <cstdint>
#include <future>
#include <thread>

#include <xpp/test.h>

#include <x/base/event.h>
#include <x/base/memory.h>
#include <x/base/time.h>

namespace {

constexpr uint64_t kNsPerMs = 1000000;

class PausedLoopTest : public xpp::test::Fixture {
protected:
  xEventLoop loop     = nullptr;
  xTestClock clock    = nullptr;
  uint64_t   fired_at = UINT64_MAX;

  void set_up() override {
    loop = xEventLoopCreatePaused();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    clock = xEventLoopTestClock(loop);
    ASSERT_NE(clock, nullptr);
  }

  void close_loop() {
    if (!loop) return;
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    loop = nullptr;
  }

  void tear_down() override {
    close_loop();
  }

  static void record_time(void *arg) {
    *static_cast<uint64_t *>(arg) = xTestClockNowNs(xEventLoopTestClock(xEventLoopCurrent()));
  }

  xTimer start_timer(uint64_t delay_ms) {
    // A plain xTimerStart also queues a wake, which would mask an idle turn.
    return xTimerStartManaged(record_time, &fired_at, nullptr, delay_ms, 0);
  }
};

TEST_F(PausedLoopTest, NowaitFreezesTimeAndTimeoutRoundsUpRemainingNanoseconds) {
  EXPECT_EQ(xTestClockNowNs(clock), 0u);
  xTestClockAdvanceNs(clock, 17);
  ASSERT_NE(xTimerStart(record_time, &fired_at, nullptr, 2, 0), nullptr);
  xEventLoopRun(loop, X_RUN_NOWAIT); // Drain the registration wake.
  xTestClockAdvanceNs(clock, kNsPerMs - 1);
  EXPECT_EQ(xEventLoopNextTimeout(loop), 2);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 1);
  EXPECT_EQ(xTestClockNowNs(clock), kNsPerMs + 16);

  xTestClockAdvanceNs(clock, 1);
  EXPECT_EQ(xEventLoopNextTimeout(loop), 1);
  xTestClockAdvanceNs(clock, kNsPerMs - 1);
  EXPECT_EQ(xEventLoopNextTimeout(loop), 1);
  xTestClockAdvanceNs(clock, 1);
  EXPECT_EQ(xEventLoopNextTimeout(loop), 0);
  EXPECT_EQ(fired_at, UINT64_MAX);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 0);
  EXPECT_EQ(fired_at, 2 * kNsPerMs + 17);
  EXPECT_EQ(xEventLoopNextTimeout(loop), -1);
}

TEST_F(PausedLoopTest, PollTimeoutCapPreservesTheFullDeadline) {
  constexpr uint64_t delay_ms = static_cast<uint64_t>(INT_MAX) + 1;
  constexpr uint64_t deadline = delay_ms * kNsPerMs;
  ASSERT_NE(start_timer(delay_ms), nullptr);
  EXPECT_EQ(xEventLoopNextTimeout(loop), INT_MAX);
  xTestClockAdvanceNs(clock, deadline - kNsPerMs);
  ASSERT_EQ(xEventLoopNextTimeout(loop), 1);

  ASSERT_TRUE(xEventLoopStepUntil(loop, deadline - 1));
  EXPECT_EQ(xTestClockNowNs(clock), deadline - 1);
  EXPECT_FALSE(xEventLoopStepUntil(loop, deadline - 1));
  ASSERT_TRUE(xEventLoopStepUntil(loop, deadline + 1));
  EXPECT_EQ(xTestClockNowNs(clock), deadline);
  EXPECT_EQ(fired_at, UINT64_MAX);
  ASSERT_TRUE(xEventLoopStepUntil(loop, deadline));
  EXPECT_EQ(fired_at, deadline);
  EXPECT_FALSE(xEventLoopStepUntil(loop, deadline));
}

TEST_F(PausedLoopTest, AbsoluteTimersUseNanosecondsAndDispatchPastDeadlinesOnTheNextTurn) {
  xTestClockAdvanceNs(clock, 31);
  ASSERT_NE(xTimerStartManagedAt(record_time, &fired_at, nullptr, 30), nullptr);
  EXPECT_EQ(fired_at, UINT64_MAX);
  EXPECT_TRUE(xEventLoopStepUntil(loop, 31));
  EXPECT_EQ(fired_at, 31u);
  ASSERT_NE(xTimerStartManagedAt(record_time, &fired_at, nullptr, 32), nullptr);
  EXPECT_EQ(xEventLoopNextTimeout(loop), 1);
  EXPECT_TRUE(xEventLoopStepUntil(loop, 33));
  EXPECT_EQ(xTestClockNowNs(clock), 32u);
  EXPECT_TRUE(xEventLoopStepUntil(loop, 33));
  EXPECT_EQ(fired_at, 32u);
}

TEST_F(PausedLoopTest, PendingStopCannotSkipAnImmediatePoll) {
  ASSERT_NE(start_timer(1), nullptr);
  xEventLoopStop(loop);
  EXPECT_TRUE(xEventLoopStepUntil(loop, kNsPerMs));
  EXPECT_EQ(xTestClockNowNs(clock), 0u);
  EXPECT_EQ(fired_at, UINT64_MAX);
}

TEST_F(PausedLoopTest, FinalRepeatingTickAllowsNestedPollAndSelfStop) {
  struct State {
    xTimer id;
    int    ticks;
    int    cleanups;
  } state{};
  auto tick = [](void *arg) {
    auto *s = static_cast<State *>(arg);
    if (++s->ticks == 1) xEventLoopRun(xEventLoopCurrent(), X_RUN_NOWAIT);
    EXPECT_EQ(xTimerStop(s->id), xErrno_Ok);
  };
  auto cleanup = [](void *arg) { ++static_cast<State *>(arg)->cleanups; };
  state.id     = xTimerStartManaged(tick, &state, cleanup, UINT64_MAX, 1);
  ASSERT_NE(state.id, nullptr);
  xTestClockAdvanceNs(clock, UINT64_MAX);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 0);
  EXPECT_EQ(state.ticks, 1);
  EXPECT_EQ(state.cleanups, 1);
  EXPECT_EQ(xTimerStop(state.id), xErrno_InvalidState);
}

TEST_F(PausedLoopTest, IdleBlockingModesJumpToTheExactDeadline) {
  xTestClockAdvanceNs(clock, 37);
  for (int mode : {X_RUN_ONCE, X_RUN_WAIT, X_RUN_DEFAULT}) {
    SCOPED_TRACE(mode);
    const uint64_t deadline = xTestClockNowNs(clock) + 2 * kNsPerMs;
    ASSERT_NE(start_timer(2), nullptr);
    std::promise<void> done;
    auto               signal = done.get_future();
    std::thread        watchdog([&] {
      if (signal.wait_for(std::chrono::seconds(2)) == std::future_status::timeout) {
        ADD_FAILURE() << "Paused loop blocked in mode " << mode;
        xEventLoopStop(loop);
      }
    });
    const int          alive = xEventLoopRun(loop, mode);
    done.set_value();
    watchdog.join();
    ASSERT_EQ(alive, 0);
    EXPECT_EQ(fired_at, deadline);
    EXPECT_EQ(xTestClockNowNs(clock), deadline);
  }
}

TEST_F(PausedLoopTest, PostAndBareWakeEachTakePrecedenceOverTheTimer) {
  ASSERT_NE(start_timer(2), nullptr);
  uint64_t posted_at = UINT64_MAX;
  auto     post      = [](void *arg) {
    record_time(arg);
    // Consume the post's wake so the outer poll alone looks idle.
    xEventLoopRun(xEventLoopCurrent(), X_RUN_NOWAIT);
  };
  ASSERT_EQ(xEventLoopPost(loop, post, &posted_at), xErrno_Ok);
  EXPECT_EQ(xEventLoopNextTimeout(loop), 0);
  ASSERT_EQ(xEventLoopRun(loop, X_RUN_ONCE), 1);
  EXPECT_EQ(posted_at, 0u);
  EXPECT_EQ(xTestClockNowNs(clock), 0u);

  ASSERT_EQ(xEventLoopWake(loop), xErrno_Ok);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_WAIT), 1);
  EXPECT_EQ(xTestClockNowNs(clock), 0u);
  EXPECT_EQ(fired_at, UINT64_MAX);
}

#ifndef _WIN32
TEST_F(PausedLoopTest, ReadyPipeRunsBeforeTimeAdvances) {
  ASSERT_NE(start_timer(2), nullptr);
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);
  uint64_t read_at = UINT64_MAX;
  auto     on_read = [](int fd, xEventMask, void *arg) {
    drain_fd(fd);
    record_time(arg);
  };
  auto source = xEventAdd(fds[0], xEvent_Read, on_read, &read_at);
  EXPECT_NE(source, nullptr);
  EXPECT_EQ(write(fds[1], "x", 1), 1);
  xEventLoopRun(loop, X_RUN_ONCE);
  EXPECT_EQ(read_at, 0u);
  EXPECT_EQ(xTestClockNowNs(clock), 0u);
  EXPECT_EQ(fired_at, UINT64_MAX);
  if (source) xEventDel(source);
  close_fd(fds[0]);
  close_fd(fds[1]);
}
#endif

TEST_F(PausedLoopTest, RealLoopRejectsStepsWithoutDispatchingPosts) {
  xEventLoop real = xEventLoopCreate();
  ASSERT_NE(real, nullptr);
  EXPECT_EQ(xEventLoopTestClock(real), nullptr);
  int posts = 0;
  EXPECT_EQ(xEventLoopPost(real, [](void *arg) { ++*static_cast<int *>(arg); }, &posts), xErrno_Ok);
  EXPECT_FALSE(xEventLoopStepUntil(real, kNsPerMs));
  EXPECT_EQ(posts, 0);
  xEventLoopRun(real, X_RUN_NOWAIT);
  EXPECT_EQ(posts, 1);
  xEventLoopDestroy(real);

  const uint64_t before = xMonoNs();
  const uint64_t now    = xTestClockNowNs(nullptr);
  EXPECT_GE(now, before);
  EXPECT_LE(now, xMonoNs());
  EXPECT_EQ(xTestClockNowNs(clock), 0u);
}

TEST_F(PausedLoopTest, RetainedClockKeepsSaturatedTimeAcrossThreadsAfterDestroy) {
  xRetain(clock);
  xTestClockAdvanceNs(clock, UINT64_MAX - 1);
  xTestClockAdvanceNs(clock, 2);
  close_loop();
  uint64_t    observed = 0;
  std::thread reader([&] { observed = xTestClockNowNs(clock); });
  reader.join();
  EXPECT_EQ(observed, UINT64_MAX);
  xRelease(clock);
}

} // namespace
