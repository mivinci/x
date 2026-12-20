/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_timer_handle_test.cpp - Timer handle invalidation and teardown.
 */

#include "event_private.h"

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include <gtest/gtest.h>

#include <x/base/event.h>
#include <x/base/test_helper.h>

TEST(BuiltinTimerHandle, StaleIdDoesNotStopReusedSlot) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  std::promise<void> inside_a;
  std::promise<void> stop_a;
  int                b_fired = 0;
  xTimer             b       = nullptr;

  struct State {
    std::promise<void> *inside;
    std::promise<void> *resume;
    xEventLoop          loop;
    xTimer             *b;
    int                *b_fired;
  } state{&inside_a, &stop_a, loop, &b, &b_fired};

  xTimer a = xTimerStart(
    [](void *arg) {
      auto *s = static_cast<State *>(arg);
      s->inside->set_value();
      s->resume->get_future().wait();
      *s->b = xTimerStart([](void *p) { ++*static_cast<State *>(p)->b_fired; }, s, nullptr, 50, 0);
    },
    &state, nullptr, 0, 0);
  ASSERT_NE(a, nullptr);

  std::promise<xErrno> result;
  xTimer               stale = a;
  std::thread          stopper([&] {
    inside_a.get_future().wait();
    result.set_value(xTimerStop(stale));
    stop_a.set_value();
  });

  xEventLoopRun(loop, X_RUN_ONCE);
  stopper.join();
  EXPECT_EQ(result.get_future().get(), xErrno_InvalidState);

  std::this_thread::sleep_for(std::chrono::milliseconds(70));
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(b_fired, 1) << "a stale stop must not cancel a reused timer slot";
  EXPECT_NE(b, nullptr);
  EXPECT_EQ(xTimerStop(b), xErrno_InvalidState);

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(BuiltinTimerDestroy, ReadySiblingsReceiveOnCancel) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  int  cancelled = 0;
  auto on_cancel = [](void *arg) { ++*static_cast<int *>(arg); };
  ASSERT_NE(xTimerStart([](void *) {}, &cancelled, on_cancel, 0, 0), nullptr);
  ASSERT_NE(xTimerStart([](void *) {}, &cancelled, on_cancel, 0, 0), nullptr);

  // In the previous timer implementation, a callback could stop dispatch
  // with siblings left in the ready list. Move both timers there and verify
  // the final destroy still invokes their cleanup exactly once.
  struct xEventLoop_ *impl = static_cast<struct xEventLoop_ *>(loop);
  while (xHeapSize(impl->timer_heap) > 0) {
    struct xTimer_ *timer = static_cast<struct xTimer_ *>(xHeapPop(impl->timer_heap));
    timer->heap_idx       = TIMER_INVALID_IDX;
    timer->ready          = 1;
    xListAddTail(&impl->ready_timers, &timer->ready_node);
  }
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  EXPECT_EQ(cancelled, 2);
}

TEST(BuiltinTimerHandle, DeferredStopRevalidatesBeforeReleasingArgument) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  int  cancelled = 0;
  auto cancel    = [](void *arg) { ++*static_cast<int *>(arg); };
  auto fire      = [](void *) { ADD_FAILURE() << "stopped timer fired"; };
  auto timer     = xTimerStartManaged(fire, &cancelled, cancel, 60000, 0);
  ASSERT_NE(timer, nullptr);
  std::thread remote([&] {
    xEventLoopEnter(loop);
    EXPECT_EQ(xTimerStop(timer), xErrno_Ok);
    xEventLoopLeave();
  });
  remote.join();
  EXPECT_EQ(cancelled, 0);
  EXPECT_EQ(xTimerStop(timer), xErrno_Ok);
  EXPECT_EQ(cancelled, 1);
  auto replacement = xTimerStartManaged(fire, &cancelled, cancel, 60000, 0);
  ASSERT_NE(replacement, nullptr);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(cancelled, 1);
  EXPECT_EQ(xTimerStop(replacement), xErrno_Ok);
  EXPECT_EQ(cancelled, 2);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  EXPECT_EQ(cancelled, 2);
}

TEST(BuiltinTimerHandle, StopFollowsTheThreadDrivingTheLoop) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  std::atomic<int> cancelled{0};
  auto             fire   = [](void *) { ADD_FAILURE() << "cancelled timer fired"; };
  auto             cancel = [](void *arg) { ++*static_cast<std::atomic<int> *>(arg); };
  auto             local  = xTimerStartManaged(fire, &cancelled, cancel, 60000, 0);
  auto             remote = xTimerStartManaged(fire, &cancelled, cancel, 60000, 0);
  ASSERT_NE(local, nullptr);
  ASSERT_NE(remote, nullptr);
  xEventLoopLeave();

  struct State {
    xTimer             local;
    std::atomic<int>  &cancelled;
    std::promise<void> entered;
    std::promise<void> resume;
  } state{local, cancelled, {}, {}};
  ASSERT_EQ(xEventLoopPost(
              loop,
              [](void *arg) {
                auto &state = *static_cast<State *>(arg);
                EXPECT_EQ(xTimerStop(state.local), xErrno_Ok);
                EXPECT_EQ(state.cancelled, 1);
                state.entered.set_value();
                state.resume.get_future().wait();
                EXPECT_EQ(state.cancelled, 1);
              },
              &state),
            xErrno_Ok);
  std::thread driver([&] {
    xEventLoopEnter(loop);
    xEventLoopRun(loop, X_RUN_NOWAIT);
    xEventLoopLeave();
  });
  state.entered.get_future().wait();
  EXPECT_EQ(xTimerStop(remote), xErrno_Ok);
  state.resume.set_value();
  driver.join();
  EXPECT_EQ(cancelled, 2);
  xEventLoopDestroy(loop);
}
