/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

#include <xpp/test.h>

#include <x/base/event.h>
#include <x/base/task.h>

namespace {

struct WorkProbe {
  int             runs      = 0;
  int             done      = 0;
  int             cancelled = 0;
  void           *result    = nullptr;
  std::thread::id callback_thread;

  static void *run(void *arg) {
    ++static_cast<WorkProbe *>(arg)->runs;
    return arg;
  }

  static void finish(void *arg, void *result) {
    auto *probe = static_cast<WorkProbe *>(arg);
    ++probe->done;
    probe->result          = result;
    probe->callback_thread = std::this_thread::get_id();
  }

  static void cancel(void *arg, void *result) {
    auto *probe = static_cast<WorkProbe *>(arg);
    ++probe->cancelled;
    probe->result          = result;
    probe->callback_thread = std::this_thread::get_id();
  }
};

class EventWorkLifecycleTest : public xpp::test::Fixture {
protected:
  xEventLoop loop  = nullptr;
  xTaskGroup group = nullptr;
  WorkProbe  first;
  WorkProbe  second;

  void set_up() override {
    xTaskGroupConf conf = {1, 0};
    group               = xTaskGroupCreate(&conf);
    ASSERT_NE(group, nullptr);
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
  }

  void destroy_loop() {
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    loop = nullptr;
  }

  void destroy_group() {
    xTaskGroupDestroy(group);
    group = nullptr;
  }

  void tear_down() override {
    if (loop) destroy_loop();
    if (group) destroy_group();
  }

  xWork submit(WorkProbe &probe) {
    return xWorkSubmit(group, WorkProbe::run, WorkProbe::finish, WorkProbe::cancel, &probe);
  }
};

TEST_F(EventWorkLifecycleTest, DestroyCancelsUndispatchedWorkAndDiscardsPosts) {
  ASSERT_NE(submit(first), nullptr);
  bool posted = false;
  ASSERT_EQ(
    xEventLoopPost(loop, [](void *arg) { *static_cast<bool *>(arg) = true; }, &posted), xErrno_Ok);
  destroy_group(); // Reclaims the task before the loop can dispatch it.
  destroy_loop();

  EXPECT_FALSE(posted);
  EXPECT_EQ(first.runs, 1);
  EXPECT_EQ(first.done, 0);
  EXPECT_EQ(first.cancelled, 1);
  EXPECT_EQ(first.result, &first);
  EXPECT_EQ(first.callback_thread, std::this_thread::get_id());
}

TEST_F(EventWorkLifecycleTest, DispatchAndCancelAfterGroupReclaimsTasks) {
  ASSERT_NE(submit(first), nullptr);
  xWork work = submit(second);
  ASSERT_NE(work, nullptr);
  destroy_group();

  EXPECT_EQ(xWorkCancel(work), xErrno_Ok);
  EXPECT_EQ(xWorkCancel(work), xErrno_Ok);
  xEventLoopRun(loop, X_RUN_DEFAULT);
  destroy_loop();

  EXPECT_EQ(first.done, 1);
  EXPECT_EQ(first.cancelled, 0);
  EXPECT_EQ(first.result, &first);
  EXPECT_EQ(second.done, 0);
  EXPECT_EQ(second.cancelled, 1);
  EXPECT_EQ(second.result, &second);
}

TEST_F(EventWorkLifecycleTest, DestroyCleansQueuedCancellationWhileWorkerIsRunning) {
  struct State {
    WorkProbe          running;
    WorkProbe          queued;
    std::promise<void> started;
    std::promise<void> release;
  } state;

  // The only worker can finish once the destroy-time drain cleans up
  // the queued cancellation. Bound the wait in case cleanup regresses.
  auto run = [](void *arg) -> void * {
    auto *s = static_cast<State *>(arg);
    s->started.set_value();
    auto status = s->release.get_future().wait_for(std::chrono::seconds(5));
    return status == std::future_status::ready ? &s->running : nullptr;
  };
  auto done = [](void *, void *) { ADD_FAILURE() << "unexpected completion during destroy"; };
  auto cancel_running = [](void *arg, void *result) {
    WorkProbe::cancel(&static_cast<State *>(arg)->running, result);
  };
  auto cancel_queued = [](void *arg, void *result) {
    auto *s = static_cast<State *>(arg);
    WorkProbe::cancel(&s->queued, result);
    s->release.set_value();
  };

  xWork running = xWorkSubmit(group, run, done, cancel_running, &state);
  ASSERT_NE(running, nullptr);
  state.started.get_future().wait();
  xWork queued = xWorkSubmit(
    group, [](void *arg) { return WorkProbe::run(&static_cast<State *>(arg)->queued); }, done,
    cancel_queued, &state);
  EXPECT_NE(queued, nullptr);
  EXPECT_EQ(xWorkCancel(queued), xErrno_Ok);
  EXPECT_EQ(xWorkCancel(queued), xErrno_Ok);
  EXPECT_EQ(xWorkCancel(running), xErrno_Ok);
  EXPECT_EQ(state.queued.cancelled, 0);
  destroy_loop();

  EXPECT_EQ(state.queued.runs, 0);
  EXPECT_EQ(state.queued.cancelled, 1);
  EXPECT_EQ(state.queued.result, nullptr);
  EXPECT_EQ(state.running.cancelled, 1);
  EXPECT_EQ(state.running.result, &state.running);
  EXPECT_EQ(state.running.callback_thread, std::this_thread::get_id());
}

TEST_F(EventWorkLifecycleTest, ConcurrentPostsAndSubmitsReuseSlotsDuringDispatch) {
  constexpr int    producers  = 4;
  constexpr int    per_thread = 1024;
  std::vector<int> visits(producers * per_thread);

  // Seed the pool so that producers contend on the same free list
  // immediately, then keep recycling items while producers are active.
  for (int i = 0; i < 64; ++i)
    ASSERT_EQ(xEventLoopPost(loop, [](void *) {}, nullptr), xErrno_Ok);
  xEventLoopRun(loop, X_RUN_DEFAULT);

  std::atomic<int>         active{producers};
  std::promise<void>       start;
  auto                     ready = start.get_future().share();
  std::vector<std::thread> threads;
  for (int p = 0; p < producers; ++p) {
    threads.emplace_back([&, p] {
      xEventLoopEnter(loop);
      ready.wait();
      for (int i = 0; i < per_thread; ++i) {
        int *slot = &visits[p * per_thread + i];
        if (i % 4 == 0) {
          xWorkSubmit(
            group, [](void *arg) { return arg; },
            [](void *arg, void *result) {
              if (arg == result) ++*static_cast<int *>(arg);
            },
            nullptr, slot);
        } else {
          xEventLoopPost(loop, [](void *arg) { ++*static_cast<int *>(arg); }, slot);
        }
      }
      xEventLoopLeave();
      --active;
    });
  }
  start.set_value();
  while (active.load() > 0)
    xEventLoopRun(loop, X_RUN_NOWAIT);
  for (auto &thread : threads)
    thread.join();
  xEventLoopRun(loop, X_RUN_DEFAULT);
  for (size_t i = 0; i < visits.size(); ++i)
    ASSERT_EQ(visits[i], 1) << "item " << i;
}

} // namespace
