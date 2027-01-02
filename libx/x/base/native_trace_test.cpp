/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * native_trace_test.cpp - Scheduler and offload tracing lifecycle checks.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include <xpp/test.h>

#include <x/base/event.h>
#include <x/base/event_private.h>
#include <x/base/scheduler.h>
#include <x/base/task.h>
#include <x/base/trace.h>

#if X_TRACING

#include <x/base/trace_private.h>

namespace {

struct NativeTraceCapture {
  mutable std::mutex        mutex;
  std::vector<xTraceRecord> records;
  std::atomic<int>          retains{0};
  std::atomic<int>          releases{0};

  std::vector<xTraceRecord> snapshot() const {
    std::lock_guard<std::mutex> lock(mutex);
    return records;
  }

  int count_kind(xTraceKind kind) const {
    std::lock_guard<std::mutex> lock(mutex);
    int                         count = 0;
    for (const xTraceRecord &record : records)
      if (record.kind == kind) ++count;
    return count;
  }
};

struct NativeTraceSink {
  struct xTraceSink_  vtable = {};
  NativeTraceCapture *capture;
};

void native_sink_retain(xTraceSink sink) {
  NativeTraceSink *self = reinterpret_cast<NativeTraceSink *>(sink);
  self->capture->retains.fetch_add(1, std::memory_order_relaxed);
}

void native_sink_release(xTraceSink sink) {
  NativeTraceSink *self = reinterpret_cast<NativeTraceSink *>(sink);
  self->capture->releases.fetch_add(1, std::memory_order_release);
}

void native_sink_record(xTraceSink sink, const xTraceRecord *record) {
  NativeTraceSink            *self    = reinterpret_cast<NativeTraceSink *>(sink);
  NativeTraceCapture         *capture = self->capture;
  std::lock_guard<std::mutex> lock(capture->mutex);
  capture->records.push_back(*record);
}

void init_sink(NativeTraceSink &sink, NativeTraceCapture &capture) {
  sink.vtable.retain  = native_sink_retain;
  sink.vtable.release = native_sink_release;
  sink.vtable.record  = native_sink_record;
  sink.capture        = &capture;
}

xTraceContext make_context(NativeTraceSink &sink, uint64_t trace_id, uint64_t span_id,
                           uint64_t task_id) {
  xTraceContext context = {};
  context.sink          = reinterpret_cast<xTraceSink>(&sink.vtable);
  context.trace_id      = trace_id;
  context.span_id       = span_id;
  context.task_id       = task_id;
  return context;
}

struct NativeContextScope {
  explicit NativeContextScope(xTraceContext next) : previous(xTraceSwap(next)) {}
  ~NativeContextScope() {
    xTraceSwap(previous);
  }
  xTraceContext previous;
};

bool wait_for_releases(NativeTraceCapture &capture, int target, int timeout_ms = 5000) {
  std::chrono::steady_clock::time_point deadline =
    std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (capture.releases.load(std::memory_order_acquire) < target &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return capture.releases.load(std::memory_order_acquire) >= target;
}

bool drive_loop_until_releases(xEventLoop loop, NativeTraceCapture &capture, int target,
                               int timeout_ms = 5000) {
  std::chrono::steady_clock::time_point deadline =
    std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (capture.releases.load(std::memory_order_acquire) < target &&
         std::chrono::steady_clock::now() < deadline) {
    xEventLoopRun(loop, X_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return capture.releases.load(std::memory_order_acquire) >= target;
}

bool wait_for_flag(const std::atomic<bool> &flag, int timeout_ms = 5000) {
  std::chrono::steady_clock::time_point deadline =
    std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!flag.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return flag.load(std::memory_order_acquire);
}

struct SchedulerWorker {
  xEventLoop       loop   = nullptr;
  xSchedulerWorker handle = nullptr;

  explicit SchedulerWorker(xScheduler scheduler) {
    loop = xEventLoopCreate();
    xEventLoopEnter(loop);
    EXPECT_EQ(xSchedulerAttach(scheduler, loop, &handle), xErrno_Ok);
  }

  ~SchedulerWorker() {
    if (handle) EXPECT_EQ(xSchedulerDetach(handle), xErrno_Ok);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
  }
};

struct BoundaryBody {
  int           polls        = 0;
  xTraceContext poll_seen[3] = {};
  xTraceContext finish_seen  = {};
  bool          aborted      = false;
  bool          finished     = false;
};

struct OwnedRunnable {
  xRunnable handle = nullptr;
  ~OwnedRunnable() {
    if (handle) xRunnableRelease(handle);
  }
};

struct AbortingRunnable {
  xRunnable handle = nullptr;
  ~AbortingRunnable() {
    if (!handle) return;
    xRunnableAbort(handle);
    xRunnableRelease(handle);
  }
};

xPoll boundary_poll(void *arg, xRunnable self) {
  BoundaryBody *body             = static_cast<BoundaryBody *>(arg);
  body->poll_seen[body->polls++] = xTraceCurrent();
  if (body->polls == 1) {
    xRunnableWake(self);
    return xPoll_Pending;
  }
  if (body->polls == 2) return xPoll_Yield;
  return xPoll_Ready;
}

void boundary_finish(void *arg, bool aborted) {
  BoundaryBody *body = static_cast<BoundaryBody *>(arg);
  body->finished     = true;
  body->aborted      = aborted;
  body->finish_seen  = xTraceCurrent();
}

xPoll idle_then_ready_poll(void *arg, xRunnable self) {
  BoundaryBody *body             = static_cast<BoundaryBody *>(arg);
  body->poll_seen[body->polls++] = xTraceCurrent();
  (void)self;
  return body->polls == 1 ? xPoll_Pending : xPoll_Ready;
}

TEST(NativeSchedulerTraceTest, ExactBoundariesAndContextRestoration) {
  NativeTraceCapture capture;
  NativeTraceSink    sink;
  init_sink(sink, capture);
  xTraceContext      binding = make_context(sink, 101, 202, 0);
  NativeContextScope scope(binding);

  xScheduler      scheduler = xSchedulerCreate();
  SchedulerWorker owner(scheduler);
  BoundaryBody    body;
  xRunnable       runnable = nullptr;
  ASSERT_EQ(xSchedulerSubmit(scheduler, boundary_poll, boundary_finish, &body, &runnable),
            xErrno_Ok);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  EXPECT_EQ(xSchedulerRunOne(owner.handle, 1), 0);
  EXPECT_EQ(capture.releases.load(std::memory_order_acquire), 0);
  xRunnableRelease(runnable);
  EXPECT_EQ(capture.retains.load(std::memory_order_acquire), 1);
  EXPECT_EQ(capture.releases.load(std::memory_order_acquire), 1);
  EXPECT_TRUE(body.finished);
  EXPECT_FALSE(body.aborted);

  xTraceContext outer = xTraceCurrent();
  EXPECT_EQ(outer.sink, binding.sink);
  EXPECT_EQ(outer.trace_id, binding.trace_id);
  EXPECT_EQ(outer.span_id, binding.span_id);
  EXPECT_EQ(outer.task_id, uint64_t(0));

  std::vector<xTraceRecord> records = capture.snapshot();
  ASSERT_EQ(records.size(), 13u);
  const xTraceKind expected[] = {
    xTraceKind_TaskSubmit,    xTraceKind_TaskEnqueue,   xTraceKind_TaskPollBegin,
    xTraceKind_TaskWake,      xTraceKind_TaskPollEnd,   xTraceKind_TaskEnqueue,
    xTraceKind_TaskPollBegin, xTraceKind_TaskPollEnd,   xTraceKind_TaskYield,
    xTraceKind_TaskEnqueue,   xTraceKind_TaskPollBegin, xTraceKind_TaskPollEnd,
    xTraceKind_TaskFinish,
  };
  for (size_t i = 0; i < records.size(); ++i) {
    EXPECT_EQ(records[i].kind, expected[i]) << "index=" << i;
    EXPECT_EQ(records[i].trace_id, uint64_t(101));
    EXPECT_EQ(records[i].span_id, uint64_t(202));
    EXPECT_NE(records[i].task_id, uint64_t(0));
    EXPECT_EQ(records[i].subject, records[i].task_id);
  }
  EXPECT_EQ(records[4].value, uint64_t(xPoll_Pending));
  EXPECT_EQ(records[7].value, uint64_t(xPoll_Yield));
  EXPECT_EQ(records[11].value, uint64_t(xPoll_Ready));
  EXPECT_EQ(records[12].value, uint64_t(0));

  const uint64_t task_id = records[0].task_id;
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(body.poll_seen[i].task_id, task_id);
    EXPECT_EQ(body.poll_seen[i].trace_id, uint64_t(101));
    EXPECT_EQ(body.poll_seen[i].span_id, uint64_t(202));
  }
  EXPECT_EQ(body.finish_seen.task_id, task_id);
  EXPECT_EQ(body.finish_seen.trace_id, uint64_t(101));
  EXPECT_EQ(body.finish_seen.span_id, uint64_t(202));
  xSchedulerRelease(scheduler);
}

TEST(NativeSchedulerTraceTest, WakeFromIdleAndCancelQueuedTask) {
  NativeTraceCapture capture;
  NativeTraceSink    sink;
  init_sink(sink, capture);
  xTraceContext      binding = make_context(sink, 211, 222, 0);
  NativeContextScope scope(binding);

  xScheduler       scheduler = xSchedulerCreate();
  BoundaryBody     waiting;
  BoundaryBody     cancelled_body;
  AbortingRunnable wake_task;
  AbortingRunnable cancelled;
  SchedulerWorker  owner(scheduler);
  ASSERT_EQ(
    xSchedulerSubmit(scheduler, idle_then_ready_poll, boundary_finish, &waiting, &wake_task.handle),
    xErrno_Ok);
  // The first poll returns Pending without notifying: the task becomes Idle.
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  ASSERT_EQ(capture.count_kind(xTraceKind_TaskWake), 0);
  xRunnableWake(wake_task.handle);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  xRunnableRelease(wake_task.handle);
  wake_task.handle = nullptr;

  std::vector<xTraceRecord> records = capture.snapshot();
  ASSERT_EQ(records.size(), 9u);
  const xTraceKind expected[] = {
    xTraceKind_TaskSubmit,    xTraceKind_TaskEnqueue, xTraceKind_TaskPollBegin,
    xTraceKind_TaskPollEnd,   xTraceKind_TaskWake,    xTraceKind_TaskEnqueue,
    xTraceKind_TaskPollBegin, xTraceKind_TaskPollEnd, xTraceKind_TaskFinish,
  };
  for (size_t i = 0; i < records.size(); ++i)
    EXPECT_EQ(records[i].kind, expected[i]);
  EXPECT_EQ(records[0].task_id, records[8].task_id);

  ASSERT_EQ(
    xSchedulerSubmit(scheduler, boundary_poll, boundary_finish, &cancelled_body, &cancelled.handle),
    xErrno_Ok);
  xRunnableAbort(cancelled.handle);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  xRunnableRelease(cancelled.handle);
  cancelled.handle = nullptr;
  EXPECT_TRUE(cancelled_body.aborted);
  EXPECT_EQ(cancelled_body.polls, 0);

  records = capture.snapshot();
  ASSERT_EQ(records.size(), 13u);
  EXPECT_EQ(records[9].kind, xTraceKind_TaskSubmit);
  EXPECT_EQ(records[10].kind, xTraceKind_TaskEnqueue);
  EXPECT_EQ(records[11].kind, xTraceKind_TaskCancel);
  EXPECT_EQ(records[12].kind, xTraceKind_TaskFinish);
  EXPECT_EQ(records[12].value, uint64_t(1));
  EXPECT_NE(records[12].task_id, records[0].task_id);
  EXPECT_EQ(capture.retains.load(std::memory_order_acquire), 2);
  EXPECT_EQ(capture.releases.load(std::memory_order_acquire), 2);
  xSchedulerRelease(scheduler);
}

struct StealBody {
  int           polls       = 0;
  bool          finished    = false;
  xTraceContext poll_seen   = {};
  xTraceContext finish_seen = {};
};

xPoll steal_poll(void *arg, xRunnable) {
  StealBody *body = static_cast<StealBody *>(arg);
  ++body->polls;
  body->poll_seen = xTraceCurrent();
  return xPoll_Ready;
}

void steal_finish(void *arg, bool) {
  StealBody *body   = static_cast<StealBody *>(arg);
  body->finished    = true;
  body->finish_seen = xTraceCurrent();
}

TEST(NativeSchedulerTraceTest, CrossThreadStealCarriesSnapshotAndRestoresPeer) {
  NativeTraceCapture capture;
  NativeTraceSink    sink;
  init_sink(sink, capture);
  xTraceContext      binding = make_context(sink, 301, 302, 0);
  NativeContextScope scope(binding);

  xScheduler      scheduler = xSchedulerCreate();
  SchedulerWorker owner(scheduler);
  const int       count = 4;
  StealBody       bodies[count];
  xRunnable       runnables[count] = {};
  for (int i = 0; i < count; ++i) {
    ASSERT_EQ(xSchedulerSubmit(scheduler, steal_poll, steal_finish, &bodies[i], &runnables[i]),
              xErrno_Ok);
  }

  std::atomic<uint64_t> peer_thread{0};
  std::thread           peer([&] {
    xEventLoop loop = xEventLoopCreate();
    xEventLoopEnter(loop);
    xSchedulerWorker worker = nullptr;
    ASSERT_EQ(xSchedulerAttach(scheduler, loop, &worker), xErrno_Ok);
    peer_thread.store(xTraceThreadId(), std::memory_order_release);
    xTraceContext before = xTraceCurrent();
    EXPECT_EQ(before.sink, nullptr);
    int used_total = 0;
    while (used_total < count) {
      int used = xSchedulerRunOne(worker, 1);
      if (!used) break;
      used_total += used;
    }
    EXPECT_EQ(used_total, count);
    xTraceContext after = xTraceCurrent();
    EXPECT_EQ(after.sink, nullptr);
    EXPECT_EQ(after.trace_id, uint64_t(0));
    EXPECT_EQ(xSchedulerDetach(worker), xErrno_Ok);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
  });
  peer.join();
  for (int i = 0; i < count; ++i)
    xRunnableRelease(runnables[i]);

  EXPECT_EQ(capture.retains.load(std::memory_order_acquire), count);
  EXPECT_EQ(capture.releases.load(std::memory_order_acquire), count);
  std::vector<xTraceRecord> records = capture.snapshot();
  std::map<uint64_t, int>   steal_ids;
  std::set<uint64_t>        poll_ids;
  std::set<uint64_t>        finish_ids;
  for (const xTraceRecord &record : records) {
    EXPECT_EQ(record.trace_id, uint64_t(301));
    EXPECT_EQ(record.span_id, uint64_t(302));
    EXPECT_NE(record.task_id, uint64_t(0));
    EXPECT_EQ(record.subject, record.task_id);
    if (record.kind == xTraceKind_TaskSteal) {
      ++steal_ids[record.task_id];
      EXPECT_LE(record.value, uint64_t(count));
    }
    if (record.kind == xTraceKind_TaskPollBegin) {
      EXPECT_EQ(record.thread_id, peer_thread.load(std::memory_order_acquire));
      poll_ids.insert(record.task_id);
    }
    if (record.kind == xTraceKind_TaskFinish) finish_ids.insert(record.task_id);
  }
  std::vector<std::vector<xTraceRecord>> batches;
  for (size_t i = 0; i < records.size(); ++i) {
    if (records[i].kind != xTraceKind_TaskSteal) continue;
    batches.emplace_back();
    batches.back().push_back(records[i]);
    while (i + 1 < records.size() && records[i + 1].kind == xTraceKind_TaskSteal) {
      batches.back().push_back(records[++i]);
    }
  }
  size_t stolen_tasks = 0;
  for (const std::vector<xTraceRecord> &batch : batches) {
    ASSERT_EQ(batch.size(), batch.front().value);
    stolen_tasks += batch.size();
  }
  EXPECT_EQ(stolen_tasks, static_cast<size_t>(count));
  EXPECT_EQ(steal_ids.size(), stolen_tasks);
  for (const auto &entry : steal_ids)
    EXPECT_EQ(entry.second, 1);
  EXPECT_EQ(poll_ids.size(), static_cast<size_t>(count));
  EXPECT_EQ(finish_ids, poll_ids);
  for (int i = 0; i < count; ++i) {
    EXPECT_TRUE(bodies[i].finished);
    EXPECT_EQ(bodies[i].polls, 1);
    EXPECT_EQ(poll_ids.count(bodies[i].poll_seen.task_id), 1u);
    EXPECT_EQ(bodies[i].finish_seen.task_id, bodies[i].poll_seen.task_id);
  }
  EXPECT_EQ(xTraceCurrent().task_id, uint64_t(0));
  xSchedulerRelease(scheduler);
}

struct ChildBody {
  xTraceContext poll_seen   = {};
  xTraceContext finish_seen = {};
  bool          finished    = false;
};

xPoll child_poll(void *arg, xRunnable) {
  ChildBody *body = static_cast<ChildBody *>(arg);
  body->poll_seen = xTraceCurrent();
  return xPoll_Ready;
}

void child_finish(void *arg, bool) {
  ChildBody *body   = static_cast<ChildBody *>(arg);
  body->finished    = true;
  body->finish_seen = xTraceCurrent();
}

struct ParentBody {
  xScheduler    scheduler;
  uint64_t      explicit_id;
  ChildBody    *children;
  xRunnable     child_handles[2] = {};
  xTraceContext parent_seen      = {};
  xTraceContext explicit_restore = {};
};

xPoll parent_poll(void *arg, xRunnable) {
  ParentBody *body  = static_cast<ParentBody *>(arg);
  body->parent_seen = xTraceCurrent();
  EXPECT_NE(body->parent_seen.task_id, uint64_t(0));
  EXPECT_NE(body->parent_seen.task_id, body->explicit_id);

  // Direct C submission from the parent poll must allocate a new child ID.
  EXPECT_EQ(xSchedulerSubmit(body->scheduler, child_poll, child_finish, &body->children[0],
                             &body->child_handles[0]),
            xErrno_Ok);

  // Explicitly binding a different task ID, as C++ tracing does, must be kept.
  xTraceContext explicit_context = body->parent_seen;
  explicit_context.task_id       = body->explicit_id;
  xTraceContext previous         = xTraceSwap(explicit_context);
  EXPECT_EQ(xSchedulerSubmit(body->scheduler, child_poll, child_finish, &body->children[1],
                             &body->child_handles[1]),
            xErrno_Ok);
  xTraceContext returned = xTraceSwap(previous);
  EXPECT_EQ(returned.task_id, body->explicit_id);
  body->explicit_restore = xTraceCurrent();
  EXPECT_EQ(body->explicit_restore.task_id, body->parent_seen.task_id);
  return xPoll_Ready;
}

void parent_finish(void *arg, bool) {
  ParentBody *body = static_cast<ParentBody *>(arg);
  EXPECT_EQ(xTraceCurrent().task_id, body->parent_seen.task_id);
}

TEST(NativeSchedulerTraceTest, NestedDirectAndExplicitChildIdsStayDistinct) {
  NativeTraceCapture capture;
  NativeTraceSink    sink;
  init_sink(sink, capture);
  xTraceContext      binding = make_context(sink, 401, 402, 0);
  NativeContextScope scope(binding);
  xScheduler         scheduler = xSchedulerCreate();
  SchedulerWorker    owner(scheduler);
  ChildBody          children[2];
  ParentBody         parent = {};
  parent.scheduler          = scheduler;
  parent.children           = children;
  parent.explicit_id        = xTraceNextId();
  xRunnable handle          = nullptr;
  ASSERT_EQ(xSchedulerSubmit(scheduler, parent_poll, parent_finish, &parent, &handle), xErrno_Ok);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  xRunnableRelease(handle);
  xRunnableRelease(parent.child_handles[0]);
  xRunnableRelease(parent.child_handles[1]);

  EXPECT_TRUE(children[0].finished);
  EXPECT_TRUE(children[1].finished);
  std::vector<xTraceRecord> submits;
  for (const xTraceRecord &record : capture.snapshot())
    if (record.kind == xTraceKind_TaskSubmit) submits.push_back(record);
  ASSERT_EQ(submits.size(), 3u);
  const uint64_t parent_id   = submits[0].task_id;
  EXPECT_EQ(submits[0].value, 0u);
  EXPECT_EQ(submits[1].value, parent_id);
  EXPECT_EQ(submits[2].value, parent_id);
  const uint64_t direct_id   = submits[1].task_id;
  const uint64_t explicit_id = submits[2].task_id;
  EXPECT_EQ(parent_id, parent.parent_seen.task_id);
  EXPECT_NE(direct_id, uint64_t(0));
  EXPECT_NE(direct_id, parent_id);
  EXPECT_EQ(direct_id, children[0].poll_seen.task_id);
  EXPECT_EQ(explicit_id, parent.explicit_id);
  EXPECT_NE(explicit_id, parent_id);
  EXPECT_EQ(explicit_id, children[1].poll_seen.task_id);
  for (int i = 0; i < 2; ++i) {
    EXPECT_EQ(children[i].poll_seen.trace_id, uint64_t(401));
    EXPECT_EQ(children[i].poll_seen.span_id, uint64_t(402));
    EXPECT_EQ(children[i].finish_seen.task_id, children[i].poll_seen.task_id);
  }
  EXPECT_EQ(xTraceCurrent().task_id, uint64_t(0));
  EXPECT_EQ(capture.retains.load(std::memory_order_acquire), 3);
  EXPECT_EQ(capture.releases.load(std::memory_order_acquire), 3);
  xSchedulerRelease(scheduler);
}

TEST(NativeSchedulerTraceTest, UnboundSchedulerTaskConsumesNoId) {
  NativeContextScope scope(xTraceContext{});
  xTraceNextId(); // Establish a baseline after any unrelated test activity.
  uint64_t before = xTraceNextId();

  xScheduler      scheduler = xSchedulerCreate();
  SchedulerWorker owner(scheduler);
  StealBody       body;
  xRunnable       runnable = nullptr;
  ASSERT_EQ(xSchedulerSubmit(scheduler, steal_poll, steal_finish, &body, &runnable), xErrno_Ok);
  ASSERT_EQ(xSchedulerRunOne(owner.handle, 1), 1);
  xRunnableRelease(runnable);
  uint64_t after = xTraceNextId();
  EXPECT_EQ(after, before + 1);
  xSchedulerRelease(scheduler);
}

TEST(NativeSchedulerTraceTest, FlightDetailsPairWaitAndBackendPoll) {
  NativeTraceCapture capture;
  NativeTraceSink    sink;
  init_sink(sink, capture);
  sink.vtable.details = true;
  NativeContextScope scope(make_context(sink, 0, 0, 0));
  xScheduler         scheduler = xSchedulerCreate();
  SchedulerWorker    owner(scheduler);
  ASSERT_EQ(xSchedulerInstall(owner.handle), xErrno_Ok);

  // A pending wake returns the backend immediately, even without a timer.
  xEventLoopWake(owner.loop);
  xEventLoopRun(owner.loop, X_RUN_WAIT);
  auto records = capture.snapshot();
  ASSERT_EQ(records.size(), 4u);
  EXPECT_EQ(records[0].kind, xTraceKind_WorkerPark);
  EXPECT_EQ(records[1].kind, xTraceKind_IoPollBegin);
  EXPECT_EQ(records[2].kind, xTraceKind_IoPollEnd);
  EXPECT_EQ(records[3].kind, xTraceKind_WorkerUnpark);
  for (const auto &record : records)
    EXPECT_EQ(record.subject, xTraceThreadId());
  xSchedulerRelease(scheduler);
}

TEST(NativeSchedulerTraceTest, FlightDetailsIdentifyBothSidesOfSteal) {
  NativeTraceCapture capture;
  NativeTraceSink    sink;
  init_sink(sink, capture);
  sink.vtable.details        = true;
  const auto         binding = make_context(sink, 0, 0, 0);
  NativeContextScope scope(binding);
  xScheduler         scheduler = xSchedulerCreate();
  SchedulerWorker    owner(scheduler);
  StealBody          body;
  OwnedRunnable      task;
  ASSERT_EQ(xSchedulerSubmit(scheduler, steal_poll, steal_finish, &body, &task.handle), xErrno_Ok);
  uint64_t thief = 0;
  std::thread([&] {
    NativeContextScope peer_scope(binding);
    SchedulerWorker    peer(scheduler);
    thief = xTraceThreadId();
    EXPECT_EQ(xSchedulerRunOne(peer.handle, 1), 1);
  }).join();
  EXPECT_TRUE(body.finished);
  EXPECT_EQ(capture.count_kind(xTraceKind_WorkerSteal), 1);
  EXPECT_GE(capture.count_kind(xTraceKind_WorkerQueue), 1);
  for (const auto &record : capture.snapshot()) {
    if (record.kind == xTraceKind_WorkerSteal) {
      EXPECT_EQ(record.subject, xTraceThreadId());
      EXPECT_EQ(record.thread_id, thief);
      EXPECT_EQ(record.value, 1u);
    }
    if (record.kind == xTraceKind_WorkerQueue && record.thread_id == xTraceThreadId())
      EXPECT_EQ(record.value, 1u);
  }
  xSchedulerRelease(scheduler);
}

class NativeWorkTraceTest : public xpp::test::Fixture {
protected:
  xEventLoop loop  = nullptr;
  xTaskGroup group = nullptr;

  void set_up() override {
    xEventLoopEnter(loop = xEventLoopCreate());
    ASSERT_NE(loop, nullptr);
    xTaskGroupConf conf = {1, 0};
    group               = xTaskGroupCreate(&conf);
    ASSERT_NE(group, nullptr);
  }

  void tear_down() override {
    if (group) {
      xTaskGroupDestroy(group);
      group = nullptr;
    }
    if (loop) {
      xEventLoopLeave();
      xEventLoopDestroy(loop);
      loop = nullptr;
    }
  }
};

struct WorkBody {
  std::atomic<bool> done{false};
  std::atomic<bool> finished{false};
  std::atomic<bool> cancelled{false};
  xTraceContext     worker_seen = {};
  xTraceContext     loop_seen   = {};
  void             *result      = nullptr;
};

void *work_success(void *arg) {
  WorkBody *body    = static_cast<WorkBody *>(arg);
  body->worker_seen = xTraceCurrent();
  return arg;
}

void work_done(void *arg, void *result) {
  WorkBody *body  = static_cast<WorkBody *>(arg);
  body->loop_seen = xTraceCurrent();
  body->result    = result;
  body->done.store(true, std::memory_order_release);
}

void work_cancel(void *arg, void *result) {
  WorkBody *body  = static_cast<WorkBody *>(arg);
  body->loop_seen = xTraceCurrent();
  body->result    = result;
  body->cancelled.store(true, std::memory_order_release);
}

TEST_F(NativeWorkTraceTest, SubmitBeginEndPublishAndCallbacksKeepSnapshot) {
  NativeTraceCapture capture;
  NativeTraceSink    sink;
  init_sink(sink, capture);
  xTraceContext      binding = make_context(sink, 501, 502, 503);
  NativeContextScope scope(binding);
  WorkBody           body;
  xWork              work = xWorkSubmit(group, work_success, work_done, work_cancel, &body);
  ASSERT_NE(work, nullptr);
  ASSERT_TRUE(drive_loop_until_releases(loop, capture, 1));
  ASSERT_TRUE(body.done.load(std::memory_order_acquire));
  EXPECT_FALSE(body.cancelled.load(std::memory_order_acquire));
  EXPECT_EQ(body.result, &body);

  for (const xTraceContext *seen : {&body.worker_seen, &body.loop_seen}) {
    EXPECT_EQ(seen->sink, binding.sink);
    EXPECT_EQ(seen->trace_id, binding.trace_id);
    EXPECT_EQ(seen->span_id, binding.span_id);
    EXPECT_EQ(seen->task_id, binding.task_id);
  }
  xTraceContext outer = xTraceCurrent();
  EXPECT_EQ(outer.trace_id, binding.trace_id);
  EXPECT_EQ(outer.task_id, binding.task_id);
  EXPECT_EQ(capture.retains.load(std::memory_order_acquire), 1);
  EXPECT_EQ(capture.releases.load(std::memory_order_acquire), 1);

  std::vector<xTraceRecord> records = capture.snapshot();
  ASSERT_EQ(records.size(), 4u);
  EXPECT_EQ(records[0].kind, xTraceKind_WorkSubmit);
  EXPECT_EQ(records[1].kind, xTraceKind_WorkBegin);
  EXPECT_EQ(records[2].kind, xTraceKind_WorkEnd);
  EXPECT_EQ(records[3].kind, xTraceKind_WorkPublish);
  const uint64_t subject = records[0].subject;
  EXPECT_NE(subject, uint64_t(0));
  for (const xTraceRecord &record : records) {
    EXPECT_EQ(record.kind == xTraceKind_WorkSubmit || record.kind == xTraceKind_WorkBegin ||
                record.kind == xTraceKind_WorkEnd || record.kind == xTraceKind_WorkPublish,
              true);
    EXPECT_EQ(record.subject, subject);
    EXPECT_EQ(record.trace_id, binding.trace_id);
    EXPECT_EQ(record.span_id, binding.span_id);
    EXPECT_EQ(record.task_id, binding.task_id);
    EXPECT_EQ(record.value, uint64_t(0));
  }
}

TEST_F(NativeWorkTraceTest, FireAndForgetWorkIsStillTracedAndReleasedOnce) {
  NativeTraceCapture capture;
  NativeTraceSink    sink;
  init_sink(sink, capture);
  xTraceContext      binding = make_context(sink, 511, 512, 513);
  NativeContextScope scope(binding);
  WorkBody           body;
  xWork              work = xWorkSubmit(group, work_success, nullptr, nullptr, &body);
  ASSERT_NE(work, nullptr);
  ASSERT_TRUE(drive_loop_until_releases(loop, capture, 1));
  EXPECT_TRUE(body.worker_seen.sink);
  EXPECT_EQ(body.worker_seen.task_id, binding.task_id);
  EXPECT_EQ(body.worker_seen.trace_id, binding.trace_id);
  EXPECT_EQ(body.worker_seen.span_id, binding.span_id);
  EXPECT_EQ(capture.retains.load(std::memory_order_acquire), 1);
  EXPECT_EQ(capture.releases.load(std::memory_order_acquire), 1);

  std::vector<xTraceRecord> records = capture.snapshot();
  ASSERT_EQ(records.size(), 4u);
  EXPECT_EQ(records[0].kind, xTraceKind_WorkSubmit);
  EXPECT_EQ(records[1].kind, xTraceKind_WorkBegin);
  EXPECT_EQ(records[2].kind, xTraceKind_WorkEnd);
  EXPECT_EQ(records[3].kind, xTraceKind_WorkPublish);
  const uint64_t subject = records[0].subject;
  EXPECT_NE(subject, uint64_t(0));
  for (const xTraceRecord &record : records)
    EXPECT_EQ(record.subject, subject);
}

TEST_F(NativeWorkTraceTest, RejectedSubmissionPublishesFailureAndReleasesExactlyOnce) {
  NativeTraceCapture capture;
  NativeTraceSink    sink;
  init_sink(sink, capture);
  xTraceContext      binding = make_context(sink, 521, 522, 523);
  NativeContextScope scope(binding);

  struct Blocker {
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
  } blocker;
  xTaskGroupConf conf  = {1, 1};
  xTaskGroup     small = xTaskGroupCreate(&conf);
  ASSERT_NE(small, nullptr);
  struct RejectedCleanup {
    xTaskGroup          group;
    xEventLoop          loop;
    NativeTraceCapture *capture;
    Blocker            *blocker;
    ~RejectedCleanup() {
      blocker->release.store(true, std::memory_order_release);
      drive_loop_until_releases(loop, *capture, 3);
      xTaskGroupDestroy(group);
    }
  } cleanup{small, loop, &capture, &blocker};
  auto block = [](void *arg) -> void * {
    Blocker *b = static_cast<Blocker *>(arg);
    b->started.store(true, std::memory_order_release);
    while (!b->release.load(std::memory_order_acquire))
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return nullptr;
  };
  auto noop = [](void *) -> void * { return nullptr; };
  ASSERT_NE(xWorkSubmit(small, block, nullptr, nullptr, &blocker), nullptr);
  ASSERT_TRUE(wait_for_flag(blocker.started));
  ASSERT_NE(xWorkSubmit(small, noop, nullptr, nullptr, nullptr), nullptr);

  uint64_t       before           = xTraceNextId();
  const uint64_t rejected_subject = before + 1;
  xWork          rejected         = xWorkSubmit(small, noop, nullptr, nullptr, nullptr);
  uint64_t       after            = xTraceNextId();
  EXPECT_EQ(rejected, nullptr);
  EXPECT_EQ(after, before + 2);
  EXPECT_EQ(capture.count_kind(xTraceKind_WorkSubmit), 3);
  EXPECT_EQ(capture.retains.load(std::memory_order_acquire), 3);
  EXPECT_EQ(capture.releases.load(std::memory_order_acquire), 1);

  std::vector<xTraceRecord> rejected_records = capture.snapshot();
  int                       submit_pos       = -1;
  int                       publish_pos      = -1;
  int                       failure_events   = 0;
  for (size_t i = 0; i < rejected_records.size(); ++i) {
    const xTraceRecord &record = rejected_records[i];
    if (record.subject != rejected_subject) continue;
    if (record.kind == xTraceKind_WorkSubmit) {
      EXPECT_EQ(submit_pos, -1);
      submit_pos = static_cast<int>(i);
      EXPECT_EQ(record.value, uint64_t(0));
    } else if (record.kind == xTraceKind_WorkPublish) {
      ++failure_events;
      publish_pos = static_cast<int>(i);
      EXPECT_NE(record.value, uint64_t(0));
    } else {
      FAIL() << "unexpected rejected-work trace kind=" << record.kind;
    }
  }
  ASSERT_GE(submit_pos, 0);
  EXPECT_GT(publish_pos, submit_pos);
  EXPECT_EQ(failure_events, 1);

  EXPECT_EQ(capture.retains.load(std::memory_order_acquire), 3);
  EXPECT_EQ(capture.releases.load(std::memory_order_acquire), 1);
  blocker.release.store(true, std::memory_order_release);
  ASSERT_TRUE(drive_loop_until_releases(loop, capture, 3));
  EXPECT_EQ(capture.releases.load(std::memory_order_acquire), 3);
}

TEST_F(NativeWorkTraceTest, QueuedCancelPublishesAndRunsCleanupUnderSnapshot) {
  NativeTraceCapture capture;
  NativeTraceSink    sink;
  init_sink(sink, capture);
  xTraceContext      binding = make_context(sink, 601, 602, 603);
  NativeContextScope scope(binding);

  struct Blocker {
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
  } blocker;
  auto block = [](void *arg) -> void * {
    Blocker *b = static_cast<Blocker *>(arg);
    b->started.store(true, std::memory_order_release);
    while (!b->release.load(std::memory_order_acquire))
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return nullptr;
  };
  xWork running = xWorkSubmit(group, block, nullptr, nullptr, &blocker);
  ASSERT_NE(running, nullptr);
  ASSERT_TRUE(wait_for_flag(blocker.started));

  WorkBody queued;
  xWork    work = xWorkSubmit(group, work_success, work_done, work_cancel, &queued);
  ASSERT_NE(work, nullptr);
  std::vector<xTraceRecord> before_cancel = capture.snapshot();
  ASSERT_FALSE(before_cancel.empty());
  const uint64_t queued_id = before_cancel.back().subject;
  EXPECT_EQ(before_cancel.back().kind, xTraceKind_WorkSubmit);
  EXPECT_EQ(xWorkCancel(work), xErrno_Ok);
  ASSERT_TRUE(drive_loop_until_releases(loop, capture, 1));
  EXPECT_TRUE(queued.cancelled.load(std::memory_order_acquire));
  EXPECT_FALSE(queued.done.load(std::memory_order_acquire));
  EXPECT_EQ(queued.result, nullptr);
  EXPECT_EQ(queued.loop_seen.sink, binding.sink);
  EXPECT_EQ(queued.loop_seen.trace_id, binding.trace_id);
  EXPECT_EQ(queued.loop_seen.span_id, binding.span_id);
  EXPECT_EQ(queued.loop_seen.task_id, binding.task_id);
  xTraceContext outer = xTraceCurrent();
  EXPECT_EQ(outer.trace_id, binding.trace_id);
  EXPECT_EQ(outer.task_id, binding.task_id);

  std::vector<xTraceRecord> after_cancel     = capture.snapshot();
  int                       queued_begins    = 0;
  int                       queued_ends      = 0;
  int                       queued_publishes = 0;
  int                       queued_submits   = 0;
  for (const xTraceRecord &record : after_cancel) {
    if (record.subject != queued_id) continue;
    if (record.kind == xTraceKind_WorkSubmit) ++queued_submits;
    if (record.kind == xTraceKind_WorkBegin) ++queued_begins;
    if (record.kind == xTraceKind_WorkEnd) ++queued_ends;
    if (record.kind == xTraceKind_WorkPublish) ++queued_publishes;
  }
  EXPECT_EQ(queued_submits, 1);
  EXPECT_EQ(queued_begins, 0);
  EXPECT_EQ(queued_ends, 0);
  EXPECT_EQ(queued_publishes, 1);
  int submit_pos  = -1;
  int publish_pos = -1;
  for (size_t i = 0; i < after_cancel.size(); ++i) {
    if (after_cancel[i].subject != queued_id) continue;
    if (after_cancel[i].kind == xTraceKind_WorkSubmit) submit_pos = static_cast<int>(i);
    if (after_cancel[i].kind == xTraceKind_WorkPublish) publish_pos = static_cast<int>(i);
  }
  EXPECT_GE(submit_pos, 0);
  EXPECT_GT(publish_pos, submit_pos);

  blocker.release.store(true, std::memory_order_release);
  ASSERT_TRUE(drive_loop_until_releases(loop, capture, 2));
  EXPECT_EQ(capture.retains.load(std::memory_order_acquire), 2);
  EXPECT_EQ(capture.releases.load(std::memory_order_acquire), 2);
}

TEST_F(NativeWorkTraceTest, LoopCleanupRunsCancelCallbackUnderSnapshotOnce) {
  NativeTraceCapture capture;
  NativeTraceSink    sink;
  init_sink(sink, capture);
  xTraceContext      binding = make_context(sink, 701, 702, 703);
  NativeContextScope scope(binding);
  WorkBody           body;
  xWork              work = xWorkSubmit(group, work_success, work_done, work_cancel, &body);
  ASSERT_NE(work, nullptr);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  loop = nullptr;

  EXPECT_TRUE(body.cancelled.load(std::memory_order_acquire));
  EXPECT_FALSE(body.done.load(std::memory_order_acquire));
  EXPECT_EQ(body.loop_seen.sink, binding.sink);
  EXPECT_EQ(body.loop_seen.trace_id, binding.trace_id);
  EXPECT_EQ(body.loop_seen.span_id, binding.span_id);
  EXPECT_EQ(body.loop_seen.task_id, binding.task_id);
  EXPECT_EQ(xTraceCurrent().trace_id, binding.trace_id);
  EXPECT_EQ(capture.retains.load(std::memory_order_acquire), 1);
  EXPECT_EQ(capture.releases.load(std::memory_order_acquire), 1);
  std::vector<xTraceRecord> records = capture.snapshot();
  int                       submits = 0, publishes = 0;
  for (const xTraceRecord &record : records) {
    if (record.kind == xTraceKind_WorkSubmit) ++submits;
    if (record.kind == xTraceKind_WorkPublish) ++publishes;
  }
  EXPECT_EQ(submits, 1);
  EXPECT_EQ(publishes, 1);
}

} // namespace

#endif // X_TRACING

TEST(NativeTraceStorageTest, WorkSlotHasTraceFieldsOnlyWhenEnabled) {
  const size_t base_size = offsetof(struct xWork_, next_free) + sizeof(void *);
#if X_TRACING
  EXPECT_GT(sizeof(struct xWork_), base_size);
#else
  EXPECT_EQ(sizeof(struct xWork_), base_size);
#endif
}
