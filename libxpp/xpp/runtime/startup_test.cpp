/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif

#include <atomic>

#include <gtest/gtest.h>

#include <x/base/error.h>
#include <x/base/event.h>
#include <x/base/scheduler.h>
#include <x/base/thread.h>

namespace {

// Each xpp test file is its own executable. Intercept just the startup
// calls in this translation unit, leaving the real workers and loops intact.
enum class Fault {
  None,
  Thread,
  Loop,
  Attach
};
Fault    fault    = Fault::None;
unsigned launches = 0;
unsigned joins    = 0;

int start_thread(xThread *thread, void *(*entry)(void *), void *arg) {
  ++launches;
  if (fault == Fault::Thread && launches == 2) return -1;
  return xThreadCreate(thread, entry, arg);
}

void join_thread(xThread thread) {
  xThreadJoin(thread);
  ++joins;
}

xEventLoop create_loop() {
  // The creator waits for each worker's startup result before launching
  // the next, so worker two always follows a successfully attached worker.
  if (fault == Fault::Loop && launches == 2) return nullptr;
  return xEventLoopCreate();
}

xErrno attach_worker(xScheduler scheduler, xEventLoop loop, xSchedulerWorker *worker) {
  if (fault == Fault::Attach && launches == 2) return xErrno_NoMemory;
  return xSchedulerAttach(scheduler, loop, worker);
}

} // namespace

#define xThreadCreate    start_thread
#define xThreadJoin      join_thread
#define xEventLoopCreate create_loop
#define xSchedulerAttach attach_worker
#include <xpp/runtime.h>
#undef xSchedulerAttach
#undef xEventLoopCreate
#undef xThreadJoin
#undef xThreadCreate

#include <xpp/tracing/subscriber.h>

namespace {

struct FlushCounter {
  std::atomic<unsigned> &flushes;
  void                   on_event(const xpp::tracing::Event &, const xpp::tracing::Context &) {}
  void                   flush() {
    ++flushes;
  }
};

TEST(RuntimeStartup, SecondWorkerFailureJoinsEveryStartedThreadAndLeavesSubscriberReusable) {
  using xpp::RuntimeError;
  const struct {
    Fault        fault;
    RuntimeError error;
    unsigned     started;
  } cases[] = {{Fault::Thread, RuntimeError::ThreadStartFailed, 1},
               {Fault::Loop, RuntimeError::EventLoopFailed, 2},
               {Fault::Attach, RuntimeError::OutOfMemory, 2}};
  for (const auto &item : cases) {
    SCOPED_TRACE(xpp::runtime_error_message(item.error));
    std::atomic<unsigned> flushes{0};
    auto                  subscriber = xpp::tracing::registry().with(FlushCounter{flushes}).build();
    ASSERT_TRUE(subscriber);
    auto builder = xpp::Runtime::builder().workers(3).subscriber(*subscriber);
    launches = joins = 0;
    fault            = item.fault;
    auto failed      = builder.build();
    fault            = Fault::None;
    ASSERT_TRUE(failed.is_err());
    EXPECT_EQ(failed.unwrap_err(), item.error);
    EXPECT_EQ(launches, 2u);
    EXPECT_EQ(joins, item.started);
    // A flush can require an allocation that already failed during startup.
    EXPECT_EQ(flushes.load(), 0u);

    auto retry = builder.build();
    ASSERT_TRUE(retry);
    EXPECT_EQ(retry->block_on([] { return xpp::tracing::current().id(); }), subscriber->id());
    retry->shutdown();
    EXPECT_EQ(joins, item.started + 3);
    EXPECT_EQ(flushes.load(), 1u);
  }
}

} // namespace
