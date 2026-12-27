/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef _WIN32
#include <poll.h>
#endif

#include "event_private.h"
#include "scheduler_queue.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <x/base/scheduler.h>

namespace {

const std::chrono::seconds timeout(5);

struct Latch {
  explicit Latch(int count = 1) : remaining(count) {}

  void arrive() {
    if (--remaining == 0) signal.set_value();
  }

  bool wait() const {
    return ready.wait_for(timeout) == std::future_status::ready;
  }

  std::atomic<int>         remaining;
  std::promise<void>       signal;
  std::shared_future<void> ready = signal.get_future().share();
};

struct Worker {
  xEventLoop       loop   = xEventLoopCreate();
  xSchedulerWorker handle = nullptr;

  explicit Worker(xScheduler scheduler, const xEventLoopScheduler *hook = nullptr) {
    xEventLoopEnter(loop);
    if (hook) *xEventLoopGetScheduler(loop) = *hook;
    EXPECT_EQ(xSchedulerAttach(scheduler, loop, &handle), xErrno_Ok);
  }

  ~Worker() {
    xEventLoopLeave();
    xEventLoopDestroy(loop);
  }
};

struct Task {
  xRunnable                            handle = nullptr;
  std::atomic<int>                     polls{0}, active{0}, finishes{0};
  std::atomic<bool>                    aborted{false};
  std::function<xPoll(xRunnable, int)> on_poll;
  std::function<void()>                on_finish;

  ~Task() {
    if (handle) xRunnableRelease(handle);
  }

  static xPoll poll(void *body, xRunnable self) {
    auto &task = *static_cast<Task *>(body);
    EXPECT_EQ(++task.active, 1);
    int   count  = ++task.polls;
    xPoll result = task.on_poll ? task.on_poll(self, count) : xPoll_Ready;
    --task.active;
    return result;
  }

  static void finish(void *body, bool aborted) {
    auto &task = *static_cast<Task *>(body);
    EXPECT_EQ(task.active.load(), 0);
    EXPECT_EQ(++task.finishes, 1);
    task.aborted = aborted;
    if (task.on_finish) task.on_finish();
  }

  xErrno submit(xScheduler scheduler) {
    return xSchedulerSubmit(scheduler, poll, finish, this, &handle);
  }

  void check(int expected_polls, bool cancelled = false) const {
    EXPECT_EQ(polls.load(), expected_polls);
    EXPECT_EQ(finishes.load(), 1);
    EXPECT_EQ(aborted.load(), cancelled);
  }
};

class SchedulerTest : public ::testing::Test {
protected:
  xScheduler scheduler = xSchedulerCreate();

  ~SchedulerTest() override {
    xSchedulerRelease(scheduler);
  }
};

TEST_F(SchedulerTest, StandardHookPreservesExternalPollingAndDetachesCleanly) {
  Task             task;
  Worker           owner(scheduler);
  auto            *hook      = xEventLoopGetScheduler(owner.loop);
  const int        fd        = xEventLoopFd(owner.loop);
  xSchedulerWorker duplicate = nullptr;
  EXPECT_EQ(xSchedulerAttach(scheduler, owner.loop, &duplicate), xErrno_Busy);
  ASSERT_EQ(xSchedulerInstall(owner.handle), xErrno_Ok);
  EXPECT_EQ(xSchedulerInstall(owner.handle), xErrno_Busy);
  EXPECT_EQ(hook->external_poll, fd >= 0);
  ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
  EXPECT_EQ(xEventLoopNextTimeout(owner.loop), 0);
#ifndef _WIN32
  if (fd >= 0) {
    pollfd backend = {fd, POLLIN, 0};
    EXPECT_EQ(poll(&backend, 1, 0), 1);
    EXPECT_NE(backend.revents & POLLIN, 0);
  }
#endif
  xEventLoopRun(owner.loop, X_RUN_NOWAIT);
  task.check(1);
  EXPECT_EQ(xEventLoopNextTimeout(owner.loop), -1);
  ASSERT_EQ(xSchedulerDetach(owner.handle), xErrno_Ok);
  EXPECT_EQ(hook->context, nullptr);
  EXPECT_EQ(hook->ready, nullptr);
  EXPECT_EQ(hook->run, nullptr);
  EXPECT_EQ(hook->external_poll, fd >= 0);
}

TEST_F(SchedulerTest, PinnedQueueStaysOnItsLoopAndReturnsUndeliveredEntries) {
  struct Entry : xPinnedTask {
    explicit Entry(xEventLoop owner) : loop(owner) {
      dispatch = [](xPinnedTask *task, bool closing) {
        auto *entry = static_cast<Entry *>(task);
        EXPECT_EQ(xEventLoopCurrent(), entry->loop);
        EXPECT_EQ(closing, entry->destroyed);
        ++entry->calls;
        if (entry->calls == 1) {
          EXPECT_EQ(xSchedulerPostPinned(entry->loop, entry), xErrno_Ok);
          xEventLoopRun(entry->loop, X_RUN_NOWAIT);
          EXPECT_EQ(entry->calls, 2);
        }
      };
    }
    xEventLoop loop;
    int        calls     = 0;
    bool       destroyed = false;
  };
  auto loop = xEventLoopCreate();
  xEventLoopEnter(loop);
  Entry entry(loop);
  auto  destroy = [](void *context) { static_cast<Entry *>(context)->destroyed = true; };
  EXPECT_EQ(xSchedulerPostPinned(loop, &entry), xErrno_InvalidState);
  ASSERT_EQ(xSchedulerInstallPinned(loop, &entry, destroy), xErrno_Ok);
  EXPECT_EQ(xSchedulerPinnedContext(loop, destroy), &entry);
  EXPECT_EQ(xSchedulerPinnedContext(loop, [](void *) {}), nullptr);
  xSchedulerWorker worker = nullptr;
  ASSERT_EQ(xSchedulerAttach(scheduler, loop, &worker), xErrno_Ok);
  EXPECT_EQ(xSchedulerInstall(worker), xErrno_Busy);
  std::thread producer([&] { EXPECT_EQ(xSchedulerPostPinned(loop, &entry), xErrno_Ok); });
  producer.join();
  {
    Worker peer(scheduler);
    EXPECT_FALSE(xSchedulerReady(peer.handle));
    EXPECT_EQ(xSchedulerRunOne(peer.handle, 1), 0);
  }
  EXPECT_EQ(xEventLoopNextTimeout(loop), 0);
  ASSERT_EQ(xSchedulerDetach(worker), xErrno_Ok);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(entry.calls, 2);
  EXPECT_EQ(xSchedulerPostPinned(loop, &entry), xErrno_Ok);
  xSchedulerClosePinned(loop);
  Entry rejected(loop);
  EXPECT_EQ(xSchedulerPostPinned(loop, &rejected), xErrno_InvalidState);
  // Closing the pinned FIFO must not strand work from an attached pool.
  ASSERT_EQ(xSchedulerAttach(scheduler, loop, &worker), xErrno_Ok);
  Task shared;
  ASSERT_EQ(shared.submit(scheduler), xErrno_Ok);
  EXPECT_EQ(xEventLoopNextTimeout(loop), 0);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  shared.check(1);
  EXPECT_EQ(entry.calls, 2);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  EXPECT_TRUE(entry.destroyed);
  EXPECT_EQ(entry.calls, 3);
  EXPECT_EQ(rejected.calls, 0);
}

TEST_F(SchedulerTest, PinnedDriverStopsOnCloseAndLeavesTheWorkerAttached) {
  Task   first, next;
  Worker owner(scheduler);
  EXPECT_EQ(xSchedulerRunPinned(nullptr), xErrno_InvalidArg);
  EXPECT_EQ(xSchedulerRunPinned(owner.loop), xErrno_InvalidState);
  ASSERT_EQ(xSchedulerInstallPinned(owner.loop, &owner, [](void *) {}), xErrno_Ok);
  std::thread([&] { EXPECT_EQ(xSchedulerRunPinned(owner.loop), xErrno_InvalidContext); }).join();
  first.on_poll = [&](xRunnable, int) {
    EXPECT_EQ(xSchedulerRunPinned(owner.loop), xErrno_Busy);
    xSchedulerClosePinned(owner.loop);
    return xPoll_Ready;
  };
  ASSERT_EQ(first.submit(scheduler), xErrno_Ok);
  EXPECT_EQ(xSchedulerRunPinned(owner.loop), xErrno_Ok);
  first.check(1);
  ASSERT_EQ(next.submit(scheduler), xErrno_Ok);
  EXPECT_EQ(xSchedulerRunPinned(owner.loop), xErrno_Ok);
  EXPECT_EQ(next.polls.load(), 0);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  next.check(1);
}

#ifndef _WIN32
TEST_F(SchedulerTest, ExternalPollerDrainsAnEmptyWakeAfterAPeerClaimsTheLastTask) {
  Worker observer(scheduler);
  ASSERT_EQ(xSchedulerInstall(observer.handle), xErrno_Ok);
  int fd = xEventLoopFd(observer.loop);
  if (fd < 0) GTEST_SKIP() << "Backend has no pollable descriptor";
  pollfd backend = {fd, POLLIN, 0};
  for (int mode : {X_RUN_ONCE, X_RUN_NOWAIT}) {
    SCOPED_TRACE(mode);
    Task first, next;
    {
      Worker active(scheduler);
      ASSERT_EQ(first.submit(scheduler), xErrno_Ok);
      ASSERT_EQ(poll(&backend, 1, 0), 1);
      ASSERT_EQ(xSchedulerRunOne(active.handle, 1), 1);
      first.check(1);
    }
    // An empty notification must leave the fd ready for a new edge.
    EXPECT_EQ(xEventLoopRun(observer.loop, mode), 0);
    EXPECT_EQ(poll(&backend, 1, 0), 0);
    ASSERT_EQ(next.submit(scheduler), xErrno_Ok);
    ASSERT_EQ(poll(&backend, 1, 0), 1);
    xEventLoopRun(observer.loop, mode);
    next.check(1);

    xEventLoopStop(observer.loop);
    EXPECT_EQ(xEventLoopRun(observer.loop, mode), 0);
    EXPECT_EQ(xEventLoopRun(observer.loop, mode), 0);
    EXPECT_EQ(poll(&backend, 1, 0), 0);
  }
}

TEST_F(SchedulerTest, ClaimRelaysOutstandingWorkToAnExternalPollerBeforeDispatch) {
  Task   first, second;
  Worker observer(scheduler);
  ASSERT_EQ(xSchedulerInstall(observer.handle), xErrno_Ok);
  {
    Worker active(scheduler);
    ASSERT_EQ(first.submit(scheduler), xErrno_Ok);
    ASSERT_EQ(second.submit(scheduler), xErrno_Ok);
    // Arm the external poller after the initial publications so only a
    // relay can wake it while the first task is running.
    int fd        = xEventLoopFd(observer.loop);
    first.on_poll = [fd](xRunnable, int) {
      if (fd >= 0) {
        pollfd backend = {fd, POLLIN, 0};
        EXPECT_EQ(poll(&backend, 1, 0), 1);
        EXPECT_NE(backend.revents & POLLIN, 0);
      }
      return xPoll_Ready;
    };
    EXPECT_EQ(xSchedulerRunOne(active.handle, 1), 1);
    first.check(1);
  }
  xEventLoopRun(observer.loop, X_RUN_NOWAIT);
  second.check(1);
}
#endif

TEST_F(SchedulerTest, ExistingHookCanDriveSharedWorkAndKeepsItsDestroyCallback) {
  struct Context {
    xSchedulerWorker worker;
    int              destroyed;
  } context                  = {};
  xEventLoopScheduler legacy = {};
  legacy.context             = &context;
  legacy.ready = [](void *arg) { return xSchedulerReady(static_cast<Context *>(arg)->worker); };
  legacy.run   = [](void *arg, int budget) {
    auto worker = static_cast<Context *>(arg)->worker;
    xSchedulerRelay(worker);
    return xSchedulerRunOne(worker, budget);
  };
  legacy.destroy = [](void *arg) {
    EXPECT_EQ(xEventLoopGetScheduler(xEventLoopCurrent()), nullptr);
    ++static_cast<Context *>(arg)->destroyed;
  };
  Task task;
  {
    Worker owner(scheduler, &legacy);
    context.worker = owner.handle;
    auto *hook     = xEventLoopGetScheduler(owner.loop);
    EXPECT_EQ(xSchedulerInstall(owner.handle), xErrno_Busy);
    ASSERT_EQ(hook->context, &context);
    EXPECT_EQ(hook->ready, legacy.ready);
    EXPECT_EQ(hook->run, legacy.run);
    ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
    xEventLoopRun(owner.loop, X_RUN_NOWAIT);
    task.check(1);
    ASSERT_EQ(xSchedulerDetach(owner.handle), xErrno_Ok);
    EXPECT_EQ(hook->context, &context);
    EXPECT_EQ(hook->destroy, legacy.destroy);
  }
  EXPECT_EQ(context.destroyed, 1);
}

TEST_F(SchedulerTest, LastWorkerStaysUntilStopCleansSuspendedAndQueuedTasks) {
  Task suspended, queued, rejected;
  EXPECT_EQ(rejected.submit(scheduler), xErrno_InvalidState);
  Worker owner(scheduler);
  suspended.on_poll = [](xRunnable, int) { return xPoll_Pending; };
  ASSERT_EQ(suspended.submit(scheduler), xErrno_Ok);
  ASSERT_EQ(xSchedulerDetach(owner.handle), xErrno_Busy);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  EXPECT_FALSE(xSchedulerReady(owner.handle));
  ASSERT_EQ(xSchedulerDetach(owner.handle), xErrno_Busy);
  ASSERT_EQ(queued.submit(scheduler), xErrno_Ok);
  xSchedulerStop(scheduler);
  xSchedulerStop(scheduler);
  EXPECT_EQ(rejected.submit(scheduler), xErrno_InvalidState);
  EXPECT_EQ(rejected.finishes.load(), 0);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 8), 1);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 8), 1);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 8), 0);
  suspended.check(1, true);
  queued.check(0, true);
  EXPECT_EQ(xSchedulerDrain(scheduler), xErrno_Busy);
  EXPECT_EQ(xSchedulerDetach(owner.handle), xErrno_Ok);
}

TEST(SchedulerLifecycle, StopDuringFirstPollAbortsOnlyUnfinishedWork) {
  for (auto outcome : {xPoll_Pending, xPoll_Yield, xPoll_Ready}) {
    SCOPED_TRACE(outcome);
    auto scheduler = xSchedulerCreate();
    ASSERT_NE(scheduler, nullptr);
    Task task;
    task.on_poll = [&](xRunnable, int count) {
      EXPECT_EQ(count, 1);
      xSchedulerStop(scheduler);
      return outcome;
    };
    {
      Worker owner(scheduler);
      ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
      EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
      task.check(1, outcome != xPoll_Ready);
      EXPECT_FALSE(xSchedulerReady(owner.handle));
      EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 0);
    }
    EXPECT_EQ(xSchedulerDrain(scheduler), xErrno_Ok);
    xSchedulerRelease(scheduler);
    xRunnableWake(task.handle);
    xRunnableAbort(task.handle);
    task.check(1, outcome != xPoll_Ready);
  }
}

TEST(SchedulerLifecycle, RetainedWakeSurvivesLastLoopAndBody) {
  xRunnable wake = nullptr;
  {
    auto scheduler = xSchedulerCreate();
    Task task;
    task.on_poll = [&](xRunnable self, int) {
      xRunnableRetain(self);
      wake = self;
      return xPoll_Pending;
    };
    task.on_finish = [&] {
      EXPECT_EQ(xEventLoopGetScheduler(xEventLoopCurrent()), nullptr);
      xRunnableWake(wake);
    };
    {
      Worker owner(scheduler);
      ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
      xRunnableRelease(task.handle);
      task.handle = nullptr;
      ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
    }
    task.check(1, true);
    xSchedulerRelease(scheduler);
  }
  ASSERT_NE(wake, nullptr);
  xRunnableWake(wake);
  xRunnableAbort(wake);
  xRunnableRelease(wake);
}

TEST(SchedulerBatch, LearnsFromConsumedStepsAndChecksIoMoreOften) {
  struct xEventLoop_ loop {};
  loop.ready_batch = 16;
  loop_sample_ready_batch(&loop, 0, 1000000);
  EXPECT_EQ(loop.ready_batch, 16);
  loop_sample_ready_batch(&loop, 4, 200000);
  EXPECT_EQ(loop.ready_batch, 4);
  // The same cost per step leaves room for only one step with a registered fd.
  loop.sources.len = 1;
  loop_sample_ready_batch(&loop, 4, 200000);
  EXPECT_EQ(loop.ready_batch, 1);

  // A lone cheap callback between expensive ones must not expand the batch.
  loop_sample_ready_batch(&loop, 1, 2500);
  EXPECT_EQ(loop.ready_batch, 1);
  loop_sample_ready_batch(&loop, 1, 50000);
  for (int expected : {1, 2, 4, 8, 16, 16}) {
    loop_sample_ready_batch(&loop, loop.ready_batch, 0);
    EXPECT_EQ(loop.ready_batch, expected);
  }
}

TEST(SchedulerBatch, AvoidsOscillationNearTheBoundary) {
  struct xEventLoop_ loop {};
  loop.ready_batch = 4;
  // A 52 us step can keep the current batch of four, but cannot grow to four.
  loop_sample_ready_batch(&loop, 4, 208000);
  EXPECT_EQ(loop.ready_batch, 4);
  loop_sample_ready_batch(&loop, 4, 240000);
  EXPECT_EQ(loop.ready_batch, 3);
  loop_sample_ready_batch(&loop, 3, 156000);
  EXPECT_EQ(loop.ready_batch, 3);
  loop_sample_ready_batch(&loop, 3, 150000);
  EXPECT_EQ(loop.ready_batch, 3);
  loop_sample_ready_batch(&loop, 3, 150000);
  EXPECT_EQ(loop.ready_batch, 4);
}

TEST(SchedulerBatch, ExternalHookExcludesNestedWaitFromTheSample) {
  struct Hook {
    xEventLoop       nested;
    std::vector<int> budgets;
  };
  auto loop  = xEventLoopCreate();
  auto other = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  ASSERT_NE(other, nullptr);
  xEventLoopEnter(loop);
  Hook  state{loop, {}};
  auto *hook    = xEventLoopGetScheduler(loop);
  hook->context = &state;
  hook->ready   = [](void *) { return true; };
  hook->run     = [](void *arg, int budget) {
    auto &s = *static_cast<Hook *>(arg);
    s.budgets.push_back(budget);
    if (s.budgets.size() == 1 || s.budgets.size() == 3) {
      xEventLoopEnter(s.nested);
      xEventLoopRun(s.nested, X_RUN_WAIT);
      xEventLoopLeave();
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return 1;
  };
  *xEventLoopGetScheduler(other) = *hook;
  xEventLoopRun(loop, X_RUN_NOWAIT);
  state.nested = other;
  xEventLoopRun(loop, X_RUN_NOWAIT);
  xEventLoopRun(loop, X_RUN_ONCE); // One slow step outside a nested wait.
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(state.budgets, (std::vector<int>{16, 1, 16, 1, 16, 1}));
  xEventLoopLeave();
  xEventLoopDestroy(other);
  xEventLoopDestroy(loop);
}

TEST_F(SchedulerTest, WaitAndBatchChargeEveryContinuation) {
  const int total       = 16 + 3 + 8 + 16 + 1;
  bool      timer_fired = false;
  Task      task;
  Worker    owner(scheduler);
  ASSERT_EQ(xSchedulerInstall(owner.handle), xErrno_Ok);
  task.on_poll = [](xRunnable self, int count) {
    if (count >= total) return xPoll_Ready;
    xRunnableWake(self);
    xRunnableWake(self);
    return xPoll_Pending;
  };
  ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 0), 0);
  auto fire = [](void *arg) { *static_cast<bool *>(arg) = true; };
  ASSERT_NE(xTimerStartManaged(fire, &timer_fired, nullptr, 0, 0), nullptr);
  for (int step = 1; step <= 16; ++step) {
    ASSERT_TRUE(xSchedulerReady(owner.handle));
    xEventLoopRun(owner.loop, X_RUN_WAIT);
    ASSERT_EQ(task.polls.load(), step);
  }
  EXPECT_TRUE(timer_fired); // A slow step can bring the poll forward.
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 3), 3);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 32), 8);
  xEventLoopRun(owner.loop, X_RUN_NOWAIT);
  EXPECT_EQ(task.polls.load(), total - 1);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  task.check(total);
  EXPECT_FALSE(xSchedulerReady(owner.handle));
}

TEST_F(SchedulerTest, SlowWaitStepServicesTimersBeforeReturning) {
  Task   task;
  Worker owner(scheduler);
  ASSERT_EQ(xSchedulerInstall(owner.handle), xErrno_Ok);
  task.on_poll = [](xRunnable, int) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return xPoll_Ready;
  };
  ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
  bool fired = false;
  auto fire  = [](void *arg) { *static_cast<bool *>(arg) = true; };
  ASSERT_NE(xTimerStartManaged(fire, &fired, nullptr, 0, 0), nullptr);
  xEventLoopRun(owner.loop, X_RUN_WAIT);
  task.check(1);
  EXPECT_TRUE(fired);
}

TEST_F(SchedulerTest, DueTimerShortensOnlyTheCurrentBatch) {
  Task   task;
  bool   fired = false;
  Worker owner(scheduler);
  ASSERT_EQ(xSchedulerInstall(owner.handle), xErrno_Ok);
  task.on_poll = [](xRunnable, int count) { return count == 20 ? xPoll_Ready : xPoll_Yield; };
  ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
  auto fire = [](void *arg) { *static_cast<bool *>(arg) = true; };
  ASSERT_NE(xTimerStartManaged(fire, &fired, nullptr, 0, 0), nullptr);

  xEventLoopRun(owner.loop, X_RUN_NOWAIT);
  EXPECT_TRUE(fired);
  EXPECT_EQ(task.polls.load(), 4);
  // The timer cap is gone. Use the measured budget even on a slow runner.
  int learned = static_cast<struct xEventLoop_ *>(owner.loop)->ready_batch;
  xEventLoopRun(owner.loop, X_RUN_NOWAIT);
  EXPECT_EQ(task.polls.load(), 4 + learned);
  xEventLoopRun(owner.loop, X_RUN_DEFAULT);
  task.check(20);
  EXPECT_FALSE(xSchedulerReady(owner.handle));
}

TEST_F(SchedulerTest, DueTimerWithPeerHonorsTheSmallerAdaptiveLimit) {
  Task   task;
  Worker peer(scheduler);
  Worker owner(scheduler);
  ASSERT_EQ(xSchedulerInstall(owner.handle), xErrno_Ok);
  task.on_poll = [](xRunnable, int count) {
    if (count == 1) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return count == 4 ? xPoll_Ready : xPoll_Yield;
  };
  ASSERT_EQ(task.submit(scheduler), xErrno_Ok);

  auto fire = [](void *arg) { *static_cast<bool *>(arg) = true; };
  for (int expected : {2, 3}) {
    bool fired = false;
    ASSERT_NE(xTimerStartManaged(fire, &fired, nullptr, 0, 0), nullptr);
    xEventLoopRun(owner.loop, X_RUN_NOWAIT);
    EXPECT_TRUE(fired);
    EXPECT_EQ(task.polls.load(), expected);
  }
  xEventLoopRun(owner.loop, X_RUN_DEFAULT);
  task.check(4);
}

TEST_F(SchedulerTest, RecentSlowBatchLimitsSharedWorkNearATimer) {
  Task   task;
  Worker peer(scheduler), owner(scheduler);
  ASSERT_EQ(xSchedulerInstall(owner.handle), xErrno_Ok);
  auto *loop = static_cast<xEventLoop_ *>(owner.loop);
  loop_sample_ready_batch(loop, 16, 100000);
  ASSERT_EQ(loop->ready_batch, 16);
  task.on_poll = [](xRunnable, int count) { return count == 1 ? xPoll_Yield : xPoll_Ready; };
  ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
  bool fired = false;
  auto fire  = [](void *arg) { *static_cast<bool *>(arg) = true; };
  ASSERT_NE(xTimerStartManaged(fire, &fired, nullptr, 0, 0), nullptr);
  xEventLoopRun(owner.loop, X_RUN_NOWAIT);
  EXPECT_TRUE(fired);
  EXPECT_EQ(task.polls.load(), 1);
  xEventLoopRun(owner.loop, X_RUN_NOWAIT);
  task.check(2);
}

TEST_F(SchedulerTest, NestedWaitRotatesBeforePollAndCannotReenterTheRunningTask) {
  Task   outer, local, global;
  Worker owner(scheduler);
  ASSERT_EQ(xSchedulerInstall(owner.handle), xErrno_Ok);
  global.on_poll = [](xRunnable, int) {
    EXPECT_EQ(xEventLoopRunDepth(), 2u);
    return xPoll_Ready;
  };
  outer.on_poll = [&](xRunnable self, int count) {
    if (count > 1) return xPoll_Ready;
    xRunnableWake(self);
    EXPECT_TRUE(xSchedulerReady(owner.handle));
    EXPECT_EQ(xEventLoopNextTimeout(owner.loop), 0);
    xEventLoopRun(owner.loop, X_RUN_WAIT);
    global.check(1);
    EXPECT_EQ(local.polls.load(), 0);
    return xPoll_Pending;
  };
  ASSERT_EQ(outer.submit(scheduler), xErrno_Ok);
  ASSERT_EQ(local.submit(scheduler), xErrno_Ok);
  std::thread([&] { EXPECT_EQ(global.submit(scheduler), xErrno_Ok); }).join();
  ASSERT_EQ(xEventLoopWake(owner.loop), xErrno_Ok);
  xEventLoopRun(owner.loop, X_RUN_WAIT);
  EXPECT_EQ(outer.polls.load(), 1);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  local.check(1);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  outer.check(2);
}

TEST_F(SchedulerTest, CompetitionAndYieldReturnTheTaskToTheTail) {
  Task   task, peer;
  Worker owner(scheduler);
  task.on_poll = [](xRunnable self, int count) {
    if (count == 1) {
      xRunnableWake(self);
      return xPoll_Pending;
    }
    return count == 2 ? xPoll_Yield : xPoll_Ready;
  };
  ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
  ASSERT_EQ(peer.submit(scheduler), xErrno_Ok);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 8), 1);
  EXPECT_EQ(task.polls.load(), 1);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 8), 1);
  peer.check(1);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 8), 1);
  EXPECT_EQ(task.polls.load(), 2);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 8), 1);
  task.check(3);
}

TEST_F(SchedulerTest, OnlyPollOwnerCanCommitWakeAbortOrReady) {
  enum Outcome {
    Wake,
    AbortPending,
    AbortReady
  };
  for (auto outcome : {Wake, AbortPending, AbortReady}) {
    SCOPED_TRACE(outcome);
    Latch  entered, resume;
    Task   task;
    Worker owner(scheduler);
    task.on_poll = [&](xRunnable, int count) {
      if (count == 1) {
        EXPECT_NE(xEventLoopCurrent(), owner.loop);
        entered.arrive();
        EXPECT_TRUE(resume.wait());
        return outcome == AbortReady ? xPoll_Ready : xPoll_Pending;
      }
      EXPECT_EQ(xEventLoopCurrent(), owner.loop);
      return count == 2 ? xPoll_Pending : xPoll_Ready;
    };
    ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
    std::thread thief([&] {
      Worker peer(scheduler);
      EXPECT_EQ(xSchedulerRunOne(peer.handle, 1), 1);
      EXPECT_EQ(xSchedulerDetach(peer.handle), xErrno_Ok);
    });
    EXPECT_TRUE(entered.wait());
    for (int i = 0; i < 8; ++i) {
      xRunnableWake(task.handle);
      if (outcome != Wake) xRunnableAbort(task.handle);
    }
    EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 0);
    EXPECT_EQ(task.finishes.load(), 0);
    resume.arrive();
    thief.join();
    if (outcome == Wake) {
      // The thief detached with a requeued task. Suspend it again, then wake from outside.
      ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
      EXPECT_FALSE(xSchedulerReady(owner.handle));
      std::thread([&] {
        xRunnableWake(task.handle);
        xRunnableWake(task.handle);
      }).join();
      ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
    }
    task.check(outcome == Wake ? 3 : 1, outcome == AbortPending);
    EXPECT_FALSE(xSchedulerReady(owner.handle));
  }
}

TEST_F(SchedulerTest, ThiefStartsWithOldestChildOfAnActiveProducerAcrossWraparound) {
  Worker owner(scheduler);
  // Start the next batch near the end of the ring, with room for only
  // seven children before the head wraps.
  for (int i = 0; i < 248; ++i) {
    Task task;
    ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
    ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  }
  Task producer, children[32];
  producer.on_poll = [&](xRunnable, int) {
    for (auto &child : children)
      EXPECT_EQ(child.submit(scheduler), xErrno_Ok);
    std::thread([&] {
      Worker peer(scheduler);
      for (int i = 0; i < 16; ++i) {
        EXPECT_EQ(xSchedulerRunOne(peer.handle, 1), 1);
        children[i].check(1);
      }
    }).join();
    return xPoll_Ready;
  };
  ASSERT_EQ(producer.submit(scheduler), xErrno_Ok);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  for (int i = 16; i < 32; ++i) {
    ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
    children[i].check(1);
  }
  EXPECT_FALSE(xSchedulerReady(owner.handle));
}

TEST(SchedulerQueueTest, PrefetchWaitsUntilTheLastStolenSlotIsReleased) {
  SchedulerQueue   queue{};
  xRunnableStorage storage{};
  xRunnable        task = &storage;
  // Pause the thief just after reserving the last item across wraparound.
  queue.state = QUEUE_MASK;
  ASSERT_TRUE(queue_push(&queue, &task, 1));
  EXPECT_FALSE(queue_idle(&queue));
  queue.state = queue_drop_front(queue.state, 1) | QUEUE_TRANSFERRING;
  EXPECT_EQ(queue_count(queue.state), 0u);
  EXPECT_FALSE(queue_idle(&queue));
  EXPECT_FALSE(queue_push(&queue, &task, 1));
  queue.state &= ~QUEUE_TRANSFERRING;
  EXPECT_TRUE(queue_idle(&queue));
  ASSERT_TRUE(queue_push(&queue, &task, 1));
  EXPECT_EQ(queue_pop(&queue), task);
  EXPECT_TRUE(queue_idle(&queue));
}

TEST_F(SchedulerTest, OnlyProducersSeeingBothFastAndRepeatedSlowBatchesGetShortPolls) {
  enum Case {
    Mixed,
    SingleWorker,
    Uniform,
    OneSlow,
    OneCheapStep,
    Stale,
    NoChildren
  };
  for (Case mode : {Mixed, SingleWorker, Uniform, OneSlow, OneCheapStep, Stale, NoChildren}) {
    SCOPED_TRACE(mode);
    std::unique_ptr<Worker> peer;
    if (mode != SingleWorker) peer.reset(new Worker(scheduler));
    Worker owner(scheduler);
    auto  *loop = static_cast<xEventLoop_ *>(owner.loop);
    if (mode != Uniform) loop_sample_ready_batch(loop, mode == OneCheapStep ? 1 : 16, 1000);
    loop_sample_ready_batch(loop, 16, 100000);
    if (mode != OneSlow) loop_sample_ready_batch(loop, 16, 100000);
    if (mode == Stale) {
      for (int i = 0; i < 8; ++i)
        loop_sample_ready_batch(loop, 16, 1000);
    }

    Task producer, children[4];
    producer.on_poll = [&](xRunnable self, int poll) {
      EXPECT_EQ(xRunnablePrefersShortPoll(self), mode == Mixed && poll == 2);
      if (poll == 1 && mode != NoChildren) {
        for (auto &child : children)
          EXPECT_EQ(child.submit(scheduler), xErrno_Ok);
      }
      return poll == 3 ? xPoll_Ready : xPoll_Yield;
    };
    ASSERT_EQ(producer.submit(scheduler), xErrno_Ok);
    ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
    // The hint travels with the producer. Its children retain FIFO order.
    if (mode != NoChildren) {
      for (auto &child : children) {
        ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
        child.check(1);
      }
    }
    ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
    ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
    producer.check(3);
    EXPECT_FALSE(xSchedulerReady(owner.handle));
  }
}

TEST_F(SchedulerTest, ASubmissionBelongsToItsPollEvenAcrossNestedDispatchAndRetry) {
  Worker peer(scheduler);
  Worker owner(scheduler);
  auto  *loop = static_cast<xEventLoop_ *>(owner.loop);
  loop_sample_ready_batch(loop, 16, 1000);
  loop_sample_ready_batch(loop, 16, 100000);
  loop_sample_ready_batch(loop, 16, 100000);

  Task outer, inner, child;
  inner.on_poll = [&](xRunnable, int) {
    EXPECT_EQ(child.submit(scheduler), xErrno_Ok);
    return xPoll_Ready;
  };
  outer.on_poll = [&](xRunnable self, int poll) {
    EXPECT_FALSE(xRunnablePrefersShortPoll(self));
    if (poll == 2) return xPoll_Ready;
    EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
    return xPoll_Yield;
  };
  ASSERT_EQ(outer.submit(scheduler), xErrno_Ok);
  ASSERT_EQ(inner.submit(scheduler), xErrno_Ok);
  for (int i = 0; i < 3; ++i)
    ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  inner.check(1);
  child.check(1);
  outer.check(2);

  Task producer, work;
  producer.on_poll = [&](xRunnable self, int poll) {
    if (poll == 1) {
      EXPECT_EQ(work.submit(scheduler), xErrno_Ok);
      EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
      xRunnableWake(self);
      return xPoll_Pending;
    }
    if (poll == 2) {
      EXPECT_TRUE(xRunnableIsRepoll(self));
      return xPoll_Yield;
    }
    EXPECT_FALSE(xRunnablePrefersShortPoll(self));
    return xPoll_Ready;
  };
  ASSERT_EQ(producer.submit(scheduler), xErrno_Ok);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 2), 2);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  work.check(1);
  producer.check(3);
}

TEST_F(SchedulerTest, StolenBatchIsAvailableToPeersBeforeItsFirstPollReturns) {
  Latch      claimed, resume;
  Task       local[64], external[64];
  xEventLoop posted_on = nullptr;
  Worker     owner(scheduler);
  // The first thief takes the newest 16 and starts with the oldest of those.
  local[48].on_poll = [&](xRunnable, int) {
    claimed.arrive();
    EXPECT_TRUE(resume.wait());
    return xPoll_Ready;
  };
  for (auto &task : local)
    ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
  std::thread thief([&] {
    Worker peer(scheduler);
    EXPECT_EQ(xSchedulerRunOne(peer.handle, 1), 1);
  });
  EXPECT_TRUE(claimed.wait());
  xRunnableWake(local[48].handle);
  xRunnableWake(local[49].handle);
  xRunnableAbort(local[63].handle);
  xRunnableAbort(local[63].handle);
  std::thread([&] {
    auto post = [](void *arg) { *static_cast<xEventLoop *>(arg) = xEventLoopCurrent(); };
    EXPECT_EQ(xEventLoopPost(owner.loop, post, &posted_on), xErrno_Ok);
    for (auto &task : external)
      ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
    Worker peer(scheduler);
    for (int i = 0; i < 127; ++i)
      ASSERT_EQ(xSchedulerRunOne(peer.handle, 1), 1);
    EXPECT_FALSE(xSchedulerReady(peer.handle));
  }).join();
  EXPECT_EQ(posted_on, nullptr);
  EXPECT_EQ(local[48].finishes.load(), 0);
  for (int i = 0; i < 63; ++i) {
    if (i != 48) local[i].check(1);
  }
  local[63].check(0, true);
  for (auto &task : external)
    task.check(1);
  resume.arrive();
  thief.join();
  local[48].check(1);
  xEventLoopRun(owner.loop, X_RUN_NOWAIT);
  EXPECT_EQ(posted_on, owner.loop);
}

TEST_F(SchedulerTest, OverflowAppendsNewerHalfAndTriggerBehindGlobalWork) {
  Task   prefix, tasks[257];
  Worker owner(scheduler);
  std::thread([&] { EXPECT_EQ(prefix.submit(scheduler), xErrno_Ok); }).join();
  for (int i = 0; i < 257; ++i) {
    ASSERT_EQ(tasks[i].submit(scheduler), xErrno_Ok);
    if (i == 128) xRunnableAbort(tasks[i].handle);
  }
  for (auto &task : tasks)
    xRunnableWake(task.handle);
  auto take = [&](Task &task) {
    EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
    EXPECT_EQ(task.finishes.load(), 1);
  };
  // Local [0,128) alternates with global [prefix,128,...,256].
  take(tasks[0]);
  take(prefix);
  for (int i = 1; i < 128; ++i) {
    take(tasks[i]);
    take(tasks[127 + i]);
  }
  take(tasks[255]);
  take(tasks[256]);
  tasks[128].check(0, true);
  EXPECT_FALSE(xSchedulerReady(owner.handle));
}

TEST_F(SchedulerTest, ConcurrentExternalWakesPreserveEachProducersOrder) {
  const int         producers       = 4;
  const int         per_thread      = 256;
  int               next[producers] = {};
  std::vector<Task> tasks(producers * per_thread);
  Worker            owner(scheduler);
  for (int p = 0; p < producers; ++p) {
    for (int i = 0; i < per_thread; ++i) {
      Task &task   = tasks[p * per_thread + i];
      task.on_poll = [&, p, i](xRunnable, int poll) {
        if (poll == 1) return xPoll_Pending;
        EXPECT_EQ(next[p]++, i);
        return xPoll_Ready;
      };
      ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
      ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
    }
  }

  Latch            start(producers + 1);
  std::atomic<int> remaining{producers};
  std::thread      threads[producers];
  for (int p = 0; p < producers; ++p) {
    threads[p] = std::thread([&, p] {
      start.arrive();
      EXPECT_TRUE(start.wait());
      for (int i = 0; i < per_thread; ++i)
        xRunnableWake(tasks[p * per_thread + i].handle);
      --remaining;
    });
  }
  start.arrive();
  EXPECT_TRUE(start.wait());
  while (remaining.load()) {
    if (!xSchedulerRunOne(owner.handle, 1)) std::this_thread::yield();
  }
  for (auto &thread : threads)
    thread.join();
  while (xSchedulerRunOne(owner.handle, 1)) {}
  EXPECT_FALSE(xSchedulerReady(owner.handle));
  for (auto &task : tasks)
    task.check(2);
}

TEST_F(SchedulerTest, FourWorkersClaimEachSharedTaskExactlyOncePerWake) {
  const int         count = 4096;
  std::vector<Task> tasks(count);
  Worker            owner(scheduler);
  for (auto &task : tasks) {
    task.on_poll = [](xRunnable self, int poll) {
      if (poll > 1) return xPoll_Ready;
      xRunnableWake(self);
      xRunnableWake(self);
      return xPoll_Pending;
    };
    ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
    xRunnableRelease(task.handle);
    task.handle = nullptr;
  }

  Latch start(4);
  auto  consume = [&](xSchedulerWorker worker) {
    start.arrive();
    ASSERT_TRUE(start.wait());
    for (int i = 0; i < 2 * count; ++i) {
      if (!xSchedulerRunOne(worker, 1)) break;
    }
  };
  std::thread peers[3];
  for (auto &peer : peers) {
    peer = std::thread([&] {
      Worker worker(scheduler);
      consume(worker.handle);
    });
  }
  consume(owner.handle);
  for (auto &peer : peers)
    peer.join();
  EXPECT_FALSE(xSchedulerReady(owner.handle));
  for (auto &task : tasks)
    task.check(2);
}

// Hold peers between their final ready check and returning from the backend.
struct HeldPoll : xEventBackend_ {
  mutable Latch entered;
  Latch         resume;

  HeldPoll(xEventLoop loop, int peers)
      : xEventBackend_(*static_cast<xEventLoop_ *>(loop)->backend), entered(peers) {
    poll = [](xEventLoop_ *loop, xPollEvent_ *, int, int timeout_ms) {
      EXPECT_NE(timeout_ms, 0);
      auto *self = static_cast<const HeldPoll *>(loop->backend);
      self->entered.arrive();
      EXPECT_TRUE(self->resume.wait());
      return 0;
    };
  }

  void consume(xScheduler scheduler, int expected) {
    Worker worker(scheduler);
    auto  *impl   = static_cast<xEventLoop_ *>(worker.loop);
    auto  *system = impl->backend;
    impl->backend = this;
    xEventLoopRun(worker.loop, X_RUN_WAIT);
    impl->backend = system;
    EXPECT_EQ(xSchedulerRunOne(worker.handle, 1), expected);
  }
};

TEST_F(SchedulerTest, SharedProducerCanRunItsChildWhilePeerIsWaking) {
  Task        producer, child;
  Worker      owner(scheduler);
  HeldPoll    held(owner.loop, 1);
  std::thread peer;
  producer.on_poll = [&](xRunnable, int) {
    peer = std::thread([&] { held.consume(scheduler, 0); });
    EXPECT_TRUE(held.entered.wait());
    EXPECT_EQ(child.submit(scheduler), xErrno_Ok);
    return xPoll_Ready;
  };
  ASSERT_EQ(producer.submit(scheduler), xErrno_Ok);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  child.check(1);
  held.resume.arrive();
  peer.join();
}

#ifndef X_BUILD_SHARED // The scheduler wait helpers have hidden visibility.
TEST_F(SchedulerTest, DedicatedWorkerClaimsASingleInjectionWithoutWakingAPeer) {
  Task   task;
  Worker peer(scheduler), owner(scheduler);
  ASSERT_EQ(xSchedulerInstallPinned(owner.loop, &owner, [](void *) {}), xErrno_Ok);
  ASSERT_TRUE(scheduler_prepare_wait(peer.handle, false));
  auto    *loop   = static_cast<xEventLoop_ *>(owner.loop);
  auto    *system = loop->backend;
  HeldPoll held(owner.loop, 1);
  loop->backend = &held;
  task.on_poll  = [&](xRunnable, int) {
    loop->backend = system;
    EXPECT_EQ(static_cast<xEventLoop_ *>(peer.loop)->wake_pending, 0);
    xSchedulerClosePinned(owner.loop);
    return xPoll_Ready;
  };
  std::thread submitter([&] {
    EXPECT_TRUE(held.entered.wait());
    auto rc = task.submit(scheduler);
    EXPECT_EQ(rc, xErrno_Ok);
    if (rc != xErrno_Ok) xSchedulerClosePinned(owner.loop);
    held.resume.arrive();
  });
  EXPECT_EQ(xSchedulerRunPinned(owner.loop), xErrno_Ok);
  submitter.join();
  loop->backend = system;
  scheduler_end_wait(peer.handle);
  task.check(1);
}

TEST_F(SchedulerTest, StandaloneWaitRelaysEvenASingleExternalTask) {
  Task   task;
  Worker peer(scheduler), owner(scheduler);
  ASSERT_TRUE(scheduler_prepare_wait(peer.handle, false));
  ASSERT_TRUE(scheduler_prepare_wait(owner.handle, false));
  std::thread([&] { EXPECT_EQ(task.submit(scheduler), xErrno_Ok); }).join();
  // The last sleeper receives the wake, then its host pauses between steps.
  EXPECT_NE(static_cast<xEventLoop_ *>(owner.loop)->wake_pending, 0);
  EXPECT_EQ(static_cast<xEventLoop_ *>(peer.loop)->wake_pending, 0);
  scheduler_end_wait(owner.handle);
  EXPECT_NE(static_cast<xEventLoop_ *>(peer.loop)->wake_pending, 0);
  scheduler_end_wait(peer.handle);
  xEventLoopEnter(peer.loop);
  EXPECT_EQ(xSchedulerRunOne(peer.handle, 1), 1);
  xEventLoopLeave();
  task.check(1);
}

TEST_F(SchedulerTest, ReturningFromWaitRelaysEvenIfTheOwnerAlreadyClaimedAChild) {
  for (bool claim_first : {false, true}) {
    SCOPED_TRACE(claim_first);
    Task   producer, first, second;
    Worker peer(scheduler), other(scheduler), owner(scheduler);
    producer.on_poll = [&](xRunnable, int) {
      EXPECT_TRUE(scheduler_prepare_wait(peer.handle, false));
      EXPECT_TRUE(scheduler_prepare_wait(other.handle, false));
      EXPECT_EQ(first.submit(scheduler), xErrno_Ok);
      EXPECT_EQ(second.submit(scheduler), xErrno_Ok);
      return xPoll_Ready;
    };
    ASSERT_EQ(producer.submit(scheduler), xErrno_Ok);
    ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);

    // X_RUN_WAIT can return to its caller after clearing the only notice.
    auto woke = [](const Worker &worker) {
      return static_cast<xEventLoop_ *>(worker.loop)->wake_pending != 0;
    };
    Worker &paused = woke(peer) ? peer : other;
    Worker &waiter = woke(peer) ? other : peer;
    EXPECT_TRUE(woke(paused));
    if (!claim_first) scheduler_end_wait(paused.handle);
    first.on_poll = [&](xRunnable, int) {
      if (claim_first) scheduler_end_wait(paused.handle);
      EXPECT_TRUE(woke(waiter));
      return xPoll_Ready;
    };
    EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
    first.check(1);

    scheduler_end_wait(waiter.handle);
    xEventLoopEnter(waiter.loop);
    EXPECT_EQ(xSchedulerRunOne(waiter.handle, 1), 1);
    xEventLoopLeave();
    second.check(1);
  }
}

TEST_F(SchedulerTest, RelayingAnExternalBurstLeavesTheFirstItemStealable) {
  for (bool driving : {false, true}) {
    SCOPED_TRACE(driving);
    Task   first, second;
    Worker peer(scheduler), owner(scheduler);
    ASSERT_TRUE(scheduler_prepare_wait(peer.handle, false));
    ASSERT_TRUE(scheduler_prepare_wait(owner.handle, false));
    std::thread([&] {
      EXPECT_EQ(first.submit(scheduler), xErrno_Ok);
      EXPECT_EQ(second.submit(scheduler), xErrno_Ok);
    }).join();
    auto woke = [](const Worker &worker) {
      return static_cast<xEventLoop_ *>(worker.loop)->wake_pending != 0;
    };
    Worker &paused = woke(peer) ? peer : owner;
    Worker &active = woke(peer) ? owner : peer;
    EXPECT_TRUE(woke(paused));
    // Model the backend return at the outermost wait of each driver.
    auto *loop           = static_cast<xEventLoop_ *>(paused.loop);
    loop->pinned.driving = driving;
    loop->run_depth      = 1;
    scheduler_end_wait(paused.handle);
    loop->run_depth      = 0;
    loop->pinned.driving = false;
    EXPECT_TRUE(woke(active));
    scheduler_end_wait(active.handle);
    xEventLoopEnter(active.loop);
    // The active worker claims the remaining global job and steals the
    // prefetched job from the worker paused just outside its wait step.
    EXPECT_EQ(xSchedulerRunOne(active.handle, 1), 1);
    second.check(1);
    EXPECT_EQ(xSchedulerRunOne(active.handle, 1), 1);
    first.check(1);
    EXPECT_FALSE(xSchedulerReady(active.handle));
    xEventLoopLeave();
  }
}
#endif

TEST_F(SchedulerTest, PinnedProducerHandsOneChildToEachSleeperBeforeStop) {
  // The first notice is still in flight at the second submit.
  Task        child, sibling, next;
  Worker      owner(scheduler);
  HeldPoll    held(owner.loop, 2);
  auto        consume = [&] { held.consume(scheduler, 1); };
  std::thread first(consume), second(consume);
  EXPECT_TRUE(held.entered.wait());
  EXPECT_EQ(child.submit(scheduler), xErrno_Ok);
  EXPECT_EQ(sibling.submit(scheduler), xErrno_Ok);
  EXPECT_EQ(next.submit(scheduler), xErrno_Ok);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  next.check(1);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 0);
  xRunnableWake(child.handle);
  xSchedulerStop(scheduler);
  held.resume.arrive();
  first.join();
  second.join();
  child.check(0, true);
  sibling.check(0, true);
  EXPECT_FALSE(xSchedulerReady(owner.handle));
}

TEST_F(SchedulerTest, IdleWorkersRelayBeforeTheFirstPollCanReturn) {
  const int         count = 4;
  Latch             waiting(count), polling(count), resume;
  std::atomic<bool> done{false};
  Task              tasks[count];
  std::thread       workers[count];
  for (auto &thread : workers) {
    thread = std::thread([&] {
      bool   expired = false;
      Worker worker(scheduler);
      ASSERT_EQ(xSchedulerInstall(worker.handle), xErrno_Ok);
      auto expire = [](void *arg) { *static_cast<bool *>(arg) = true; };
      ASSERT_NE(xTimerStartManaged(expire, &expired, nullptr, 5000, 0), nullptr);
      auto entering = [](void *arg) { static_cast<Latch *>(arg)->arrive(); };
      ASSERT_EQ(xEventLoopPost(worker.loop, entering, &waiting), xErrno_Ok);
      while (!done && !expired)
        xEventLoopRun(worker.loop, X_RUN_WAIT);
      EXPECT_FALSE(expired);
    });
  }
  EXPECT_TRUE(waiting.wait());
  for (auto &task : tasks) {
    task.on_poll = [&](xRunnable, int) {
      polling.arrive();
      EXPECT_TRUE(resume.wait());
      return xPoll_Ready;
    };
    EXPECT_EQ(task.submit(scheduler), xErrno_Ok);
  }
  // All four workers must make progress without a completed poll or a directed post.
  EXPECT_TRUE(polling.wait());
  done = true;
  resume.arrive();
  for (auto &thread : workers)
    thread.join();
  for (auto &task : tasks)
    task.check(1);
}

TEST_F(SchedulerTest, RepeatedBurstsDrainWithUnboundedWorkerWaits) {
  constexpr int     waves = 128, width = 64;
  Latch             started(4), finished;
  std::atomic<bool> stop{false};
  std::atomic<int>  remaining{0};
  Task              producer;
  std::vector<Task> children(waves * width);
  for (auto &child : children) {
    child.on_finish = [&] {
      if (--remaining == 0) xRunnableWake(producer.handle);
    };
  }
  producer.on_poll = [&](xRunnable, int poll) {
    if (poll > waves) return xPoll_Ready;
    remaining = width;
    for (int i = (poll - 1) * width; i < poll * width; ++i)
      EXPECT_EQ(children[i].submit(scheduler), xErrno_Ok);
    return xPoll_Pending;
  };
  producer.on_finish = [&] { finished.arrive(); };
  std::thread workers[4];
  for (auto &thread : workers) {
    thread = std::thread([&] {
      Worker worker(scheduler);
      EXPECT_EQ(xSchedulerInstall(worker.handle), xErrno_Ok);
      started.arrive();
      // A timer on the loop would force the non-spinning wait path.
      while (!stop)
        xEventLoopRun(worker.loop, X_RUN_WAIT);
    });
  }
  EXPECT_TRUE(started.wait());
  EXPECT_EQ(producer.submit(scheduler), xErrno_Ok);
  EXPECT_TRUE(finished.wait());
  stop = true;
  xSchedulerStop(scheduler);
  for (auto &thread : workers)
    thread.join();
  producer.check(waves + 1);
  for (auto &child : children)
    child.check(1);
}

// Own the scheduler and both promises so a lost notification has a bounded test failure.
void drain_scheduler(xScheduler scheduler, std::promise<void> start, std::promise<xErrno> finish) {
  start.set_value();
  xErrno status = xSchedulerDrain(scheduler);
  xSchedulerRelease(scheduler);
  finish.set_value(status);
}

TEST_F(SchedulerTest, ExternalDrainIncludesTheFinishCallback) {
  std::promise<void>   started;
  std::promise<xErrno> result;
  auto                 draining = started.get_future();
  auto                 drained  = result.get_future();
  Task                 task;
  Worker               owner(scheduler);
  task.on_finish = [&] {
    EXPECT_EQ(draining.wait_for(timeout), std::future_status::ready);
    std::thread([&] {
      xRunnableWake(task.handle);
      xRunnableAbort(task.handle);
    }).join();
    EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 0);
    EXPECT_EQ(drained.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  };
  ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
  xSchedulerStop(scheduler);
  xSchedulerRetain(scheduler);
  std::thread waiter(drain_scheduler, scheduler, std::move(started), std::move(result));
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  if (drained.wait_for(timeout) != std::future_status::ready) {
    waiter.detach();
    FAIL() << "Drain blocked after the last finish returned";
  }
  waiter.join();
  EXPECT_EQ(drained.get(), xErrno_Ok);
  task.check(0, true);
}

TEST_F(SchedulerTest, OpenDrainSurvivesBusyLastDetachAndAnotherChildOnTheSameShard) {
  Task   producer, child, sibling, later;
  Worker owner(scheduler);
  producer.on_poll = [&](xRunnable, int) {
    EXPECT_EQ(child.submit(scheduler), xErrno_Ok);
    return xPoll_Ready;
  };
  child.on_poll = [&](xRunnable, int) {
    EXPECT_EQ(sibling.submit(scheduler), xErrno_Ok);
    EXPECT_EQ(child.handle->shard, sibling.handle->shard);
    return xPoll_Ready;
  };
  ASSERT_EQ(producer.submit(scheduler), xErrno_Ok);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);

  std::promise<void>   started;
  std::promise<xErrno> result;
  auto                 draining = started.get_future();
  auto                 drained  = result.get_future();
  xSchedulerRetain(scheduler);
  std::thread waiter(drain_scheduler, scheduler, std::move(started), std::move(result));
  EXPECT_EQ(draining.wait_for(timeout), std::future_status::ready);
  EXPECT_EQ(xSchedulerDetach(owner.handle), xErrno_Busy);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  child.check(1);
  EXPECT_EQ(drained.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  sibling.check(1);
  if (drained.wait_for(timeout) != std::future_status::ready) {
    waiter.detach();
    FAIL() << "Open drain missed the last child";
  }
  waiter.join();
  EXPECT_EQ(drained.get(), xErrno_Ok);
  ASSERT_EQ(later.submit(scheduler), xErrno_Ok);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  later.check(1);
}

TEST_F(SchedulerTest, InPlaceStorageBelongsToTheCallerUntilAcceptedAndAfterLastRelease) {
  struct Node : xRunnableStorage {
    int reclaimed = 0;
  } node;
  auto reclaim = [](xRunnable task) { ++static_cast<Node *>(task)->reclaimed; };
  Task first, second;
  auto submit = [&](Task &task) {
    return xSchedulerSubmitInPlace(scheduler, &node, Task::poll, Task::finish, &task, reclaim);
  };
  EXPECT_EQ(submit(first), xErrno_InvalidState);
  EXPECT_EQ(node.reclaimed, 0);
  {
    Worker owner(scheduler);
    first.on_poll = [&](xRunnable self, int poll) {
      EXPECT_EQ(self, &node);
      EXPECT_EQ(xRunnableIsRepoll(self), poll == 2);
      if (poll == 2) return xPoll_Ready;
      xRunnableWake(self);
      return xPoll_Pending;
    };
    first.on_finish = [&] { EXPECT_EQ(node.reclaimed, 0); };
    ASSERT_EQ(submit(first), xErrno_Ok);
    xRunnableRelease(&node);
    EXPECT_EQ(xSchedulerRunOne(owner.handle, 2), 2);
    first.check(2);
    EXPECT_EQ(node.reclaimed, 1);

    ASSERT_EQ(submit(second), xErrno_Ok);
    xRunnableRetain(&node);
    xRunnableAbort(&node);
    EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
    second.check(0, true);
    xRunnableRelease(&node);
    EXPECT_EQ(node.reclaimed, 1);
  }
  xRunnableWake(&node);
  xRunnableAbort(&node);
  xRunnableRelease(&node);
  EXPECT_EQ(node.reclaimed, 2);
}

TEST_F(SchedulerTest, CloseWaitsForFinishAcrossShardsAndAllowsWakeAfterClose) {
  Worker owner(scheduler);
  Task   first, sleeping, rejected;
  int    calls       = 0;
  auto   drained     = [](void *context) { ++*static_cast<int *>(context); };
  sleeping.on_poll   = [](xRunnable, int poll) { return poll == 1 ? xPoll_Pending : xPoll_Ready; };
  sleeping.on_finish = [&] { EXPECT_EQ(calls, 0); };
  ASSERT_EQ(first.submit(scheduler), xErrno_Ok);
  ASSERT_EQ(sleeping.submit(scheduler), xErrno_Ok);
  ASSERT_EQ(xSchedulerClose(scheduler, drained, &calls), xErrno_Ok);
  EXPECT_EQ(xSchedulerClose(scheduler, drained, &calls), xErrno_Busy);
  EXPECT_EQ(rejected.submit(scheduler), xErrno_InvalidState);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  EXPECT_EQ(calls, 0);
  xRunnableWake(sleeping.handle);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  first.check(1);
  sleeping.check(2);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(xSchedulerDetach(owner.handle), xErrno_Ok);
  EXPECT_EQ(xSchedulerAttach(scheduler, owner.loop, &owner.handle), xErrno_InvalidState);
  EXPECT_EQ(xSchedulerClose(scheduler, drained, &calls), xErrno_Busy);
  EXPECT_EQ(calls, 1);
}

TEST_F(SchedulerTest, CloseFromFinishAfterStopRunsCallbackOutsideLocks) {
  Worker owner(scheduler);
  Task   task;
  struct State {
    xScheduler scheduler;
    int        calls;
  } state{scheduler, 0};
  auto drained = [](void *arg) {
    auto *state = static_cast<State *>(arg);
    ++state->calls;
    xSchedulerStop(state->scheduler);
  };
  task.on_finish = [&] {
    EXPECT_EQ(xSchedulerClose(scheduler, drained, &state), xErrno_Ok);
    EXPECT_EQ(state.calls, 0);
  };
  ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
  xSchedulerStop(scheduler);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  task.check(0, true);
  EXPECT_EQ(state.calls, 1);
}

TEST_F(SchedulerTest, MultipleExternalDrainsWaitForTheLastStolenTaskToFinish) {
  const int           waiters = 4;
  std::future<xErrno> outcomes[waiters];
  auto                entered = std::make_shared<Latch>(waiters);
  std::thread         drains[waiters];
  Task                first, last;
  Worker              owner(scheduler);
  xScheduler          shared = scheduler;

  last.on_finish = [&] {
    for (auto &outcome : outcomes)
      EXPECT_EQ(outcome.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  };
  // Consecutive submissions by one owner land in different shards.
  ASSERT_EQ(first.submit(scheduler), xErrno_Ok);
  ASSERT_EQ(last.submit(scheduler), xErrno_Ok);

  auto drain = [shared, entered](std::promise<xErrno> result) {
    entered->arrive();
    xErrno status = xSchedulerDrain(shared);
    xSchedulerRelease(shared);
    result.set_value(status);
  };
  for (int i = 0; i < waiters; ++i) {
    std::promise<xErrno> result;
    outcomes[i] = result.get_future();
    xSchedulerRetain(scheduler);
    drains[i] = std::thread(drain, std::move(result));
  }
  EXPECT_TRUE(entered->wait());
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  first.check(1);

  int         calls = 0;
  std::thread peer([shared, &calls] {
    Worker worker(shared);
    EXPECT_EQ(
      xSchedulerClose(shared, [](void *arg) { ++*static_cast<int *>(arg); }, &calls), xErrno_Ok);
    EXPECT_EQ(xSchedulerRunOne(worker.handle, 1), 1);
  });
  peer.join();
  EXPECT_EQ(calls, 1);

  auto deadline = std::chrono::steady_clock::now() + timeout;
  for (int i = 0; i < waiters; ++i) {
    if (outcomes[i].wait_until(deadline) != std::future_status::ready) {
      drains[i].detach();
      ADD_FAILURE() << "Drain did not wake";
      continue;
    }
    drains[i].join();
    EXPECT_EQ(outcomes[i].get(), xErrno_Ok);
  }

  EXPECT_FALSE(xSchedulerReady(owner.handle));
  last.check(1);
}

TEST_F(SchedulerTest, ConcurrentProducerStopReclaimsAcceptedTasksOnce) {
  const int         producers = 4;
  const int         racing    = 64;
  const int         total     = producers * racing;
  Task              suspended, queued, rejected;
  std::vector<Task> tasks(total);

  {
    Worker owner(scheduler);
    suspended.on_poll = [](xRunnable, int) { return xPoll_Pending; };
    ASSERT_EQ(suspended.submit(scheduler), xErrno_Ok);
    ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
    ASSERT_EQ(queued.submit(scheduler), xErrno_Ok);

    Latch       start(producers + 1);
    std::thread threads[producers];
    for (int p = 0; p < producers; ++p) {
      threads[p] = std::thread([&, p] {
        EXPECT_EQ(tasks[p * racing].submit(scheduler), xErrno_Ok);
        start.arrive();
        ASSERT_TRUE(start.wait());
        for (int i = 1; i < racing; ++i) {
          xErrno status = tasks[p * racing + i].submit(scheduler);
          EXPECT_TRUE(status == xErrno_Ok || status == xErrno_InvalidState);
        }
      });
    }

    start.arrive();
    EXPECT_TRUE(start.wait());
    xSchedulerStop(scheduler);
    for (auto &thread : threads)
      thread.join();
    for (int i = 0; i < total + 2; ++i)
      if (!xSchedulerRunOne(owner.handle, 1)) break;
    EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 0);
    EXPECT_FALSE(xSchedulerReady(owner.handle));
    EXPECT_EQ(xSchedulerDetach(owner.handle), xErrno_Ok);
  }

  EXPECT_EQ(rejected.submit(scheduler), xErrno_InvalidState);
  EXPECT_EQ(rejected.finishes.load(), 0);
  suspended.check(1, true);
  queued.check(0, true);
  for (int i = 0; i < total; ++i) {
    if (tasks[i].handle) {
      tasks[i].check(0, true);
    } else {
      EXPECT_EQ(tasks[i].polls.load(), 0);
      EXPECT_EQ(tasks[i].finishes.load(), 0);
    }
  }
  EXPECT_EQ(xSchedulerDrain(scheduler), xErrno_Ok);
}

TEST_F(SchedulerTest, PrefetchedGlobalTaskStaysStealableWhileFirstPollPauses) {
  const int         total = 16;
  std::vector<Task> tasks(total);
  Latch             attached, entered, release;
  Worker            owner(scheduler);
  tasks[0].on_poll = [&](xRunnable, int) {
    entered.arrive();
    EXPECT_TRUE(release.wait());
    return xPoll_Ready;
  };
  std::thread([&] {
    for (auto &task : tasks)
      ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
  }).join();
  std::thread peer([&] {
    Worker worker(scheduler);
    attached.arrive();
    EXPECT_TRUE(entered.wait());
    for (int i = 1; i < total; ++i)
      EXPECT_EQ(xSchedulerRunOne(worker.handle, 1), 1);
    EXPECT_EQ(xSchedulerRunOne(worker.handle, 1), 0);
    release.arrive();
  });
  EXPECT_TRUE(attached.wait());
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  peer.join();
  for (auto &task : tasks)
    task.check(1);
}

TEST_F(SchedulerTest, PrefetchedGlobalTaskTransfersOnOwnerDetach) {
  const int         total = 16;
  std::vector<Task> tasks(total);
  Latch             attached, start;
  Worker            owner(scheduler);
  tasks[0].on_poll = [](xRunnable, int poll) { return poll == 1 ? xPoll_Yield : xPoll_Ready; };
  std::thread peer([&] {
    Worker worker(scheduler);
    attached.arrive();
    EXPECT_TRUE(start.wait());
    for (int i = 0; i < total; ++i)
      EXPECT_EQ(xSchedulerRunOne(worker.handle, 1), 1);
    EXPECT_EQ(xSchedulerRunOne(worker.handle, 1), 0);
  });
  EXPECT_TRUE(attached.wait());
  std::thread([&] {
    for (auto &task : tasks)
      ASSERT_EQ(task.submit(scheduler), xErrno_Ok);
  }).join();
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  EXPECT_EQ(xSchedulerDetach(owner.handle), xErrno_Ok);
  start.arrive();
  peer.join();
  tasks[0].check(2);
  for (int i = 1; i < total; ++i)
    tasks[i].check(1);
}

} // namespace
