/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tracer_test.cpp - Tests for bounded native tracing buffer delivery.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <x/base/base.h>
#include <x/base/trace.h>

#if X_TRACING

#include <errno.h>
#include <stdint.h>

#include <x/base/time.h>
#include <x/base/trace_private.h>
#include <x/trace/tracer.h>

struct TraceTestRecorder {
  std::mutex                mutex;
  std::condition_variable   cv;
  std::vector<xTraceRecord> records;
  std::vector<size_t>       batch_sizes;
  std::vector<uint64_t>     batch_first_subjects;
  std::vector<uint64_t>     batch_last_subjects;
  uint64_t                  consume_calls = 0;
  uint64_t                  done_calls    = 0;
  uint64_t                  drop_calls    = 0;
  int                       last_error    = -1;
};

static void recorder_consume(void *arg, const xTraceRecord *records, size_t count) {
  TraceTestRecorder          *rec = static_cast<TraceTestRecorder *>(arg);
  std::lock_guard<std::mutex> lock(rec->mutex);
  rec->records.insert(rec->records.end(), records, records + count);
  rec->batch_sizes.push_back(count);
  rec->batch_first_subjects.push_back(count ? records[0].subject : 0);
  rec->batch_last_subjects.push_back(count ? records[count - 1].subject : 0);
  rec->consume_calls++;
  rec->cv.notify_all();
}

static void recorder_done(void *arg, int error) {
  TraceTestRecorder          *rec = static_cast<TraceTestRecorder *>(arg);
  std::lock_guard<std::mutex> lock(rec->mutex);
  rec->done_calls++;
  rec->last_error = error;
  rec->cv.notify_all();
}

static void recorder_drop(void *arg) {
  TraceTestRecorder          *rec = static_cast<TraceTestRecorder *>(arg);
  std::lock_guard<std::mutex> lock(rec->mutex);
  rec->drop_calls++;
  rec->cv.notify_all();
}

template <typename Predicate>
static bool wait_recorder(TraceTestRecorder *rec, Predicate predicate, int timeout_ms = 5000) {
  std::unique_lock<std::mutex> lock(rec->mutex);
  return rec->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), predicate);
}

static bool wait_recorder_done(TraceTestRecorder *rec, uint64_t target, int timeout_ms = 5000) {
  return wait_recorder(rec, [rec, target]() { return rec->done_calls >= target; }, timeout_ms);
}

struct TraceTestGateState {
  std::mutex                mutex;
  std::condition_variable   cv;
  std::vector<xTraceRecord> records;
  std::vector<size_t>       batch_sizes;
  std::vector<uint64_t>     batch_first_thread_ids;
  std::vector<uint64_t>     batch_last_thread_ids;
  std::vector<uint64_t>     batch_first_subjects;
  std::vector<uint64_t>     batch_last_subjects;
  uint64_t                  consume_calls = 0;
  uint64_t                  done_calls    = 0;
  uint64_t                  drop_calls    = 0;
  int                       last_error    = -1;
  std::vector<size_t>       done_record_counts;
  std::vector<size_t>       done_consume_calls;

  int entered     = 0;
  int allowed     = 0;
  int block_until = 0;

  xTracer tracer             = nullptr;
  int     self_destroy_entry = 0;
  bool    destroy_in_done    = false;
};

static void gate_consume(void *arg, const xTraceRecord *records, size_t count) {
  TraceTestGateState *state        = static_cast<TraceTestGateState *>(arg);
  int                 entry        = 0;
  xTracer             self_destroy = nullptr;
  {
    std::unique_lock<std::mutex> lock(state->mutex);
    entry = ++state->entered;
    state->cv.notify_all();
    if (entry <= state->block_until) {
      state->cv.wait(lock, [state, entry]() { return state->allowed >= entry; });
    }
    if (state->self_destroy_entry != 0 && entry == state->self_destroy_entry) {
      self_destroy  = state->tracer;
      state->tracer = nullptr;
    }
  }

  if (self_destroy) xTracerDestroy(self_destroy);

  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->records.insert(state->records.end(), records, records + count);
    state->batch_sizes.push_back(count);
    state->batch_first_thread_ids.push_back(count ? records[0].thread_id : 0);
    state->batch_last_thread_ids.push_back(count ? records[count - 1].thread_id : 0);
    state->batch_first_subjects.push_back(count ? records[0].subject : 0);
    state->batch_last_subjects.push_back(count ? records[count - 1].subject : 0);
    state->consume_calls++;
    state->cv.notify_all();
  }
}

static void gate_done(void *arg, int error) {
  TraceTestGateState *state   = static_cast<TraceTestGateState *>(arg);
  bool                destroy = false;
  xTracer             tracer  = nullptr;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->done_calls++;
    state->last_error = error;
    state->done_record_counts.push_back(state->records.size());
    state->done_consume_calls.push_back(state->consume_calls);
    destroy = state->destroy_in_done;
    if (destroy) {
      tracer        = state->tracer;
      state->tracer = nullptr;
    }
    state->cv.notify_all();
  }
  if (destroy) xTracerDestroy(tracer);
}

static void gate_drop(void *arg) {
  TraceTestGateState *state = static_cast<TraceTestGateState *>(arg);
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->drop_calls++;
    state->cv.notify_all();
  }
}

template <typename Predicate>
static bool wait_gate(TraceTestGateState *state, Predicate predicate, int timeout_ms = 5000) {
  std::unique_lock<std::mutex> lock(state->mutex);
  return state->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), predicate);
}

static bool wait_gate_entered(TraceTestGateState *state, int target, int timeout_ms = 5000) {
  return wait_gate(state, [state, target]() { return state->entered >= target; }, timeout_ms);
}

static void release_gate(TraceTestGateState *state, int allowed) {
  std::lock_guard<std::mutex> lock(state->mutex);
  if (allowed > state->allowed) state->allowed = allowed;
  state->cv.notify_all();
}

static void set_gate_tracer(TraceTestGateState *state, xTracer tracer) {
  std::lock_guard<std::mutex> lock(state->mutex);
  state->tracer = tracer;
}

static xTracer detach_gate_tracer(TraceTestGateState *state) {
  std::lock_guard<std::mutex> lock(state->mutex);
  xTracer                     tracer = state->tracer;
  state->tracer                      = nullptr;
  return tracer;
}

struct TraceGateGuard {
  TraceTestGateState *state;

  explicit TraceGateGuard(TraceTestGateState *state_) : state(state_) {}

  ~TraceGateGuard() {
    finish();
  }

  void finish() {
    if (!state) return;
    release_gate(state, std::numeric_limits<int>::max());
    xTracer handle_to_destroy = detach_gate_tracer(state);
    if (handle_to_destroy) xTracerDestroy(handle_to_destroy);
    wait_gate(state, [this]() { return state->drop_calls >= 1; });
  }
};

static xTraceContext make_context(xTracer tracer, uint64_t trace_id, uint64_t span_id,
                                  uint64_t task_id) {
  xTraceContext context = xTracerContext(tracer);
  context.trace_id      = trace_id;
  context.span_id       = span_id;
  context.task_id       = task_id;
  return context;
}

static void get_real_thread_ids(uint64_t *first, uint64_t *second) {
  std::atomic<uint64_t> first_id{0};
  std::atomic<uint64_t> second_id{0};
  std::thread           first_thread(
    [&first_id]() { first_id.store(xTraceThreadId(), std::memory_order_release); });
  std::thread second_thread(
    [&second_id]() { second_id.store(xTraceThreadId(), std::memory_order_release); });
  first_thread.join();
  second_thread.join();
  *first  = first_id.load(std::memory_order_acquire);
  *second = second_id.load(std::memory_order_acquire);
}

static void emit_record_for_thread(xTracer tracer, uint64_t thread_id, xTraceKind kind,
                                   uint64_t subject, uint64_t value) {
  xTraceRecord  record  = {};
  xTraceContext context = xTracerContext(tracer);
  record.timestamp_ns   = xMonoNs();
  record.thread_id      = thread_id;
  record.kind           = kind;
  record.subject        = subject;
  record.value          = value;
  context.sink->record(context.sink, &record);
}

TEST(TracerTest, RejectsInvalidConfigurationWithoutDrop) {
  TraceTestRecorder rec;
  xTracer           tracer = reinterpret_cast<xTracer>(static_cast<uintptr_t>(1));

  EXPECT_EQ(xTracerOpen(0, 1, 1.0, recorder_consume, &rec, recorder_drop, &tracer), EINVAL);
  EXPECT_EQ(tracer, nullptr);
  EXPECT_EQ(rec.drop_calls, 0u);

  tracer = reinterpret_cast<xTracer>(static_cast<uintptr_t>(1));
  EXPECT_EQ(xTracerOpen(1, 0, 1.0, recorder_consume, &rec, recorder_drop, &tracer), EINVAL);
  EXPECT_EQ(tracer, nullptr);

  tracer = reinterpret_cast<xTracer>(static_cast<uintptr_t>(1));
  EXPECT_EQ(xTracerOpen(1, 1, 1.0, nullptr, &rec, recorder_drop, &tracer), EINVAL);
  EXPECT_EQ(tracer, nullptr);

  EXPECT_EQ(xTracerOpen(1, 1, 1.0, recorder_consume, &rec, recorder_drop, nullptr), EINVAL);

  tracer = reinterpret_cast<xTracer>(static_cast<uintptr_t>(1));
  EXPECT_EQ(xTracerOpen(SIZE_MAX, 1, 1.0, recorder_consume, &rec, recorder_drop, &tracer),
            EOVERFLOW);
  EXPECT_EQ(tracer, nullptr);

  tracer = reinterpret_cast<xTracer>(static_cast<uintptr_t>(1));
  EXPECT_EQ(xTracerOpen(1, SIZE_MAX, 1.0, recorder_consume, &rec, recorder_drop, &tracer),
            EOVERFLOW);
  EXPECT_EQ(tracer, nullptr);

  tracer = reinterpret_cast<xTracer>(static_cast<uintptr_t>(1));
  EXPECT_EQ(
    xTracerOpen(65536, SIZE_MAX / 65536 + 1, 1.0, recorder_consume, &rec, recorder_drop, &tracer),
    EOVERFLOW);
  EXPECT_EQ(tracer, nullptr);
  EXPECT_EQ(rec.drop_calls, 0u);
  EXPECT_EQ(rec.consume_calls, 0u);

  const double invalid_rates[] = {-0.01, 1.01, std::numeric_limits<double>::quiet_NaN(),
                                  std::numeric_limits<double>::infinity(),
                                  -std::numeric_limits<double>::infinity()};
  for (double rate : invalid_rates) {
    tracer = reinterpret_cast<xTracer>(static_cast<uintptr_t>(1));
    EXPECT_EQ(xTracerOpen(1, 1, rate, recorder_consume, &rec, recorder_drop, &tracer), EINVAL);
    EXPECT_EQ(tracer, nullptr);
  }
  EXPECT_EQ(rec.drop_calls, 0u);
  EXPECT_EQ(rec.consume_calls, 0u);
}

TEST(TracerTest, SamplesBeforeQueueingWithTraceTaskSubjectPriority) {
  TraceTestRecorder rec;
  xTracer           tracer = nullptr;
  const double      rate   = 0.25;
  ASSERT_EQ(xTracerOpen(1, 8, rate, recorder_consume, &rec, recorder_drop, &tracer), 0);

  const uint64_t      trace_ids[] = {41, 0, 42, 0, 45, 0, 47, 46};
  const uint64_t      task_ids[]  = {31, 0, 0, 33, 0, 0, 33, 0};
  const uint64_t      subjects[]  = {11, 12, 13, 14, 15, 41, 17, 6};
  std::vector<size_t> expected;

  for (size_t i = 0; i < sizeof(trace_ids) / sizeof(trace_ids[0]); i++) {
    xTraceContext context    = xTracerContext(tracer);
    context.trace_id         = trace_ids[i];
    context.task_id          = task_ids[i];
    context.span_id          = 1;
    const uint64_t sample_id = context.trace_id != 0
                                 ? context.trace_id
                                 : (context.task_id != 0 ? context.task_id : subjects[i]);
    if (xTraceSample(sample_id, rate)) expected.push_back(i);
    xTraceRecordAt(context, xTraceKind_TaskSubmit, subjects[i], i);
  }

  xTracerFlush(tracer, recorder_done, &rec);
  ASSERT_TRUE(wait_recorder(&rec, [&rec]() { return rec.done_calls >= 1; }));
  EXPECT_EQ(rec.last_error, 0);
  ASSERT_EQ(rec.records.size(), expected.size());
  for (size_t i = 0; i < expected.size(); i++) {
    const size_t index = expected[i];
    EXPECT_EQ(rec.records[i].subject, subjects[index]);
    EXPECT_EQ(rec.records[i].value, index);
  }
  EXPECT_EQ(xTracerDropped(tracer), 0u);
  EXPECT_EQ(rec.drop_calls, 0u);
  EXPECT_EQ(expected.size(), 3u);

  xTracerDestroy(tracer);
  EXPECT_EQ(rec.drop_calls, 1u);
}

TEST(TracerTest, ZeroSampleRateDropsEverythingBeforeQueueing) {
  TraceTestRecorder rec;
  xTracer           tracer = nullptr;
  ASSERT_EQ(xTracerOpen(1, 1, 0.0, recorder_consume, &rec, recorder_drop, &tracer), 0);

  xTraceContext context = xTracerContext(tracer);
  context.trace_id      = 101;
  context.task_id       = 202;
  for (uint64_t i = 0; i < 30; i++)
    xTraceRecordAt(context, xTraceKind_TaskSubmit, 1000 + i, i);

  xTracerFlush(tracer, recorder_done, &rec);
  ASSERT_TRUE(wait_recorder(&rec, [&rec]() { return rec.done_calls >= 1; }));
  EXPECT_EQ(rec.last_error, 0);
  EXPECT_EQ(rec.consume_calls, 0u);
  EXPECT_EQ(rec.records.size(), 0u);
  EXPECT_EQ(xTracerDropped(tracer), 0u);

  xTracerDestroy(tracer);
  EXPECT_EQ(rec.drop_calls, 1u);
}

TEST(TracerTest, FullSampleRatePassesWithoutSamplingDecision) {
  TraceTestRecorder rec;
  xTracer           tracer = nullptr;
  ASSERT_EQ(xTracerOpen(1, 4, 1.0, recorder_consume, &rec, recorder_drop, &tracer), 0);

  xTraceContext context = xTracerContext(tracer);
  xTraceRecordAt(context, xTraceKind_TaskSubmit, 1, 0);
  xTraceRecordAt(context, xTraceKind_TaskSubmit, 2, 0);

  xTracerFlush(tracer, recorder_done, &rec);
  ASSERT_TRUE(wait_recorder(&rec, [&rec]() { return rec.done_calls >= 1; }));
  EXPECT_EQ(rec.last_error, 0);
  ASSERT_EQ(rec.records.size(), 2u);
  EXPECT_EQ(rec.records[0].subject, 1u);
  EXPECT_EQ(rec.records[1].subject, 2u);
  EXPECT_EQ(xTracerDropped(tracer), 0u);

  xTracerDestroy(tracer);
  EXPECT_EQ(rec.drop_calls, 1u);
}

TEST(TracerTest, ContextIsBorrowedAndZeroId) {
  TraceTestRecorder rec;
  xTracer           tracer = nullptr;
  ASSERT_EQ(xTracerOpen(2, 16, 1.0, recorder_consume, &rec, recorder_drop, &tracer), 0);
  ASSERT_NE(tracer, nullptr);

  xTraceContext context = xTracerContext(tracer);
  EXPECT_NE(context.sink, nullptr);
  EXPECT_EQ(context.trace_id, 0u);
  EXPECT_EQ(context.span_id, 0u);
  EXPECT_EQ(context.task_id, 0u);

  xTraceContext empty = xTracerContext(nullptr);
  EXPECT_EQ(empty.sink, nullptr);
  EXPECT_EQ(empty.trace_id, 0u);
  EXPECT_EQ(empty.span_id, 0u);
  EXPECT_EQ(empty.task_id, 0u);

  xTracerDestroy(tracer);
  EXPECT_EQ(rec.drop_calls, 1u);
}

TEST(TracerTest, DispatchesRecordsInBatchesAndPreservesFields) {
  TraceTestRecorder rec;
  xTracer           tracer = nullptr;
  ASSERT_EQ(xTracerOpen(2, 256, 1.0, recorder_consume, &rec, recorder_drop, &tracer), 0);

  xTraceContext context  = make_context(tracer, 101, 202, 303);
  xTraceContext previous = xTraceSwap(context);
  for (int i = 0; i < 50; i++) {
    X_TRACE(xTraceKind_TaskEnqueue, static_cast<uint64_t>(1000 + i), static_cast<uint64_t>(i * 3));
  }
  xTraceContext restored = xTraceSwap(previous);
  EXPECT_EQ(restored.sink, context.sink);

  xTracerFlush(tracer, recorder_done, &rec);
  ASSERT_TRUE(wait_recorder_done(&rec, 1));
  ASSERT_TRUE(wait_recorder(&rec, [&rec]() { return rec.records.size() >= 50u; }));

  EXPECT_EQ(rec.last_error, 0);
  EXPECT_EQ(rec.drop_calls, 0u);
  ASSERT_EQ(rec.records.size(), 50u);
  for (size_t i = 0; i < rec.records.size(); i++) {
    const xTraceRecord &record = rec.records[i];
    EXPECT_NE(record.timestamp_ns, 0u);
    EXPECT_EQ(record.thread_id, xTraceThreadId());
    EXPECT_EQ(record.trace_id, 101u);
    EXPECT_EQ(record.span_id, 202u);
    EXPECT_EQ(record.task_id, 303u);
    EXPECT_EQ(record.subject, static_cast<uint64_t>(1000 + i));
    EXPECT_EQ(record.value, static_cast<uint64_t>(i * 3));
    EXPECT_EQ(record.kind, xTraceKind_TaskEnqueue);
  }
  for (size_t batch : rec.batch_sizes) {
    EXPECT_GT(batch, 0u);
    EXPECT_LE(batch, 64u);
  }

  xTracerDestroy(tracer);
  EXPECT_EQ(rec.drop_calls, 1u);
}

TEST(TracerTest, EmptyFlushCompletesExactlyOnce) {
  TraceTestRecorder rec;
  xTracer           tracer = nullptr;
  ASSERT_EQ(xTracerOpen(1, 8, 1.0, recorder_consume, &rec, recorder_drop, &tracer), 0);

  xTracerFlush(tracer, recorder_done, &rec);
  EXPECT_TRUE(wait_recorder_done(&rec, 1));
  EXPECT_EQ(rec.done_calls, 1u);
  EXPECT_EQ(rec.last_error, 0);
  EXPECT_EQ(rec.consume_calls, 0u);

  xTracerFlush(tracer, recorder_done, &rec);
  EXPECT_TRUE(wait_recorder_done(&rec, 2));
  EXPECT_EQ(rec.done_calls, 2u);

  xTracerDestroy(tracer);
  EXPECT_EQ(rec.drop_calls, 1u);
}

TEST(TracerTest, BlockedConsumerFlushBoundaryAndRingWrapDrop) {
  TraceTestGateState state;
  state.block_until = 1;
  xTracer tracer    = nullptr;
  ASSERT_EQ(xTracerOpen(1, 4, 1.0, gate_consume, &state, gate_drop, &tracer), 0);
  TraceGateGuard guard(&state);
  set_gate_tracer(&state, tracer);

  xTraceContext context = make_context(tracer, 7, 8, 9);
  xTraceRecordAt(context, xTraceKind_TaskSubmit, 1, 11);
  ASSERT_TRUE(wait_gate_entered(&state, 1));

  for (uint64_t i = 0; i < 10; i++)
    xTraceRecordAt(context, xTraceKind_TaskWake, 100 + i, i);
  EXPECT_EQ(xTracerDropped(tracer), 6u);

  xTracerFlush(tracer, gate_done, &state);
  EXPECT_EQ(state.done_calls, 0u);
  release_gate(&state, 1);
  ASSERT_TRUE(wait_gate(&state, [&state]() { return state.done_calls >= 1; }));
  EXPECT_EQ(state.last_error, 0);
  EXPECT_EQ(state.records.size(), 5u);
  for (size_t batch : state.batch_sizes)
    EXPECT_LE(batch, 4u);

  for (uint64_t i = 0; i < 4; i++)
    xTraceRecordAt(context, xTraceKind_TaskFinish, 200 + i, i);
  xTracerFlush(tracer, gate_done, &state);
  ASSERT_TRUE(wait_gate(&state, [&state]() { return state.done_calls >= 2; }));
  EXPECT_EQ(state.last_error, 0);
  EXPECT_EQ(state.records.size(), 9u);
  EXPECT_EQ(xTracerDropped(tracer), 6u);

  guard.finish();
  EXPECT_EQ(state.drop_calls, 1u);
}

TEST(TracerTest, FlushIsNotDelayedByLaterRecords) {
  TraceTestGateState state;
  state.block_until = 3;
  xTracer tracer    = nullptr;
  ASSERT_EQ(xTracerOpen(1, 8, 1.0, gate_consume, &state, gate_drop, &tracer), 0);
  TraceGateGuard guard(&state);
  set_gate_tracer(&state, tracer);

  xTraceContext context = make_context(tracer, 55, 66, 77);
  xTraceRecordAt(context, xTraceKind_HttpRequestBegin, 1, 0);
  ASSERT_TRUE(wait_gate_entered(&state, 1));

  for (uint64_t i = 0; i < 3; i++)
    xTraceRecordAt(context, xTraceKind_TcpWrite, 10 + i, i);
  xTracerFlush(tracer, gate_done, &state);
  EXPECT_EQ(state.done_calls, 0u);

  release_gate(&state, 1);
  ASSERT_TRUE(wait_gate_entered(&state, 2));

  for (uint64_t i = 0; i < 4; i++)
    xTraceRecordAt(context, xTraceKind_HttpResponseEnd, 20 + i, i);
  release_gate(&state, 2);
  ASSERT_TRUE(wait_gate_entered(&state, 3));

  ASSERT_TRUE(wait_gate(&state, [&state]() { return state.done_calls >= 1; }));
  EXPECT_EQ(state.done_calls, 1u);
  EXPECT_EQ(state.last_error, 0);
  EXPECT_EQ(state.consume_calls, 2u);
  EXPECT_EQ(state.records.size(), 4u);

  xTracerFlush(tracer, gate_done, &state);
  release_gate(&state, 3);
  ASSERT_TRUE(wait_gate(&state, [&state]() { return state.done_calls >= 2; }));
  EXPECT_EQ(state.done_calls, 2u);
  EXPECT_EQ(state.records.size(), 8u);
  EXPECT_EQ(state.consume_calls, 3u);
  EXPECT_EQ(xTracerDropped(tracer), 0u);

  guard.finish();
  EXPECT_EQ(state.drop_calls, 1u);
}

TEST(TracerTest, FlushBarrierBlocksLaterRecordsFromJoiningItsBatch) {
  TraceTestGateState state;
  state.block_until  = 3;
  xTracer tracer     = nullptr;
  int     open_error = xTracerOpen(1, 8, 1.0, gate_consume, &state, gate_drop, &tracer);
  ASSERT_EQ(open_error, 0);
  TraceGateGuard guard(&state);
  set_gate_tracer(&state, tracer);

  xTraceContext context = make_context(tracer, 77, 88, 99);
  xTraceRecordAt(context, xTraceKind_TaskSubmit, 1, 0);
  ASSERT_TRUE(wait_gate_entered(&state, 1));
  release_gate(&state, 1);

  xTraceRecordAt(context, xTraceKind_TaskWake, 2, 0);
  xTracerFlush(tracer, gate_done, &state);
  xTraceRecordAt(context, xTraceKind_TaskFinish, 3, 0);
  ASSERT_TRUE(wait_gate_entered(&state, 2));

  release_gate(&state, 2);
  ASSERT_TRUE(wait_gate(&state, [&state]() { return state.done_calls >= 1; }));
  ASSERT_TRUE(wait_gate_entered(&state, 3));
  EXPECT_EQ(state.done_record_counts.at(0), 2u);
  EXPECT_EQ(state.done_consume_calls.at(0), 2u);
  EXPECT_EQ(state.records.size(), 2u);
  EXPECT_EQ(state.records[0].subject, 1u);
  EXPECT_EQ(state.records[1].subject, 2u);

  release_gate(&state, 3);
  ASSERT_TRUE(wait_gate(&state, [&state]() { return state.records.size() == 3u; }));
  EXPECT_EQ(state.records[2].subject, 3u);

  guard.finish();
  EXPECT_EQ(state.drop_calls, 1u);
}

TEST(TracerTest, FlushBarrierAcrossShardsWaitsForAllBoundariesBeforeNextBatch) {
  TraceTestGateState state;
  state.block_until  = 4;
  xTracer tracer     = nullptr;
  int     open_error = xTracerOpen(2, 8, 1.0, gate_consume, &state, gate_drop, &tracer);
  ASSERT_EQ(open_error, 0);
  TraceGateGuard guard(&state);
  set_gate_tracer(&state, tracer);

  uint64_t first_thread  = 0;
  uint64_t second_thread = 0;
  get_real_thread_ids(&first_thread, &second_thread);
  ASSERT_NE(first_thread, 0u);
  ASSERT_NE(second_thread, 0u);
  ASSERT_NE((first_thread - 1u) % 2u, (second_thread - 1u) % 2u);

  emit_record_for_thread(tracer, first_thread, xTraceKind_TaskSubmit, 1, 0);
  ASSERT_TRUE(wait_gate_entered(&state, 1));

  emit_record_for_thread(tracer, second_thread, xTraceKind_TaskWake, 2, 0);
  xTracerFlush(tracer, gate_done, &state);
  emit_record_for_thread(tracer, first_thread, xTraceKind_TaskFinish, 3, 0);
  emit_record_for_thread(tracer, second_thread, xTraceKind_TaskFinish, 4, 0);

  release_gate(&state, 1);
  ASSERT_TRUE(wait_gate_entered(&state, 2));
  release_gate(&state, 2);
  ASSERT_TRUE(wait_gate_entered(&state, 3));
  release_gate(&state, 3);
  ASSERT_TRUE(wait_gate(&state, [&state]() { return state.done_calls >= 1; }));
  EXPECT_EQ(state.done_record_counts.at(0), 2u);
  EXPECT_EQ(state.done_consume_calls.at(0), 2u);

  ASSERT_TRUE(wait_gate_entered(&state, 4));

  guard.finish();
  EXPECT_EQ(state.drop_calls, 1u);
}

TEST(TracerTest, ConsumerRoundRobinsShardsInBoundedBatches) {
  TraceTestGateState state;
  state.block_until    = 4;
  xTracer gated_tracer = nullptr;
  int     open_error   = xTracerOpen(3, 128, 1.0, gate_consume, &state, gate_drop, &gated_tracer);
  ASSERT_EQ(open_error, 0);
  TraceGateGuard guard(&state);
  set_gate_tracer(&state, gated_tracer);

  uint64_t first_thread  = 0;
  uint64_t second_thread = 0;
  get_real_thread_ids(&first_thread, &second_thread);
  ASSERT_NE(first_thread, 0u);
  ASSERT_NE(second_thread, 0u);
  ASSERT_NE((first_thread - 1u) % 3u, (second_thread - 1u) % 3u);

  emit_record_for_thread(gated_tracer, first_thread, xTraceKind_WorkSubmit, 1, 0);
  ASSERT_TRUE(wait_gate_entered(&state, 1));
  for (uint64_t i = 0; i < 70; i++)
    emit_record_for_thread(gated_tracer, first_thread, xTraceKind_WorkSubmit, 100u + i, i);
  for (uint64_t i = 0; i < 10; i++)
    emit_record_for_thread(gated_tracer, second_thread, xTraceKind_WorkSubmit, 200u + i, i);

  int next_entered = 2;
  release_gate(&state, 1);
  ASSERT_TRUE(wait_gate_entered(&state, 2));
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    ASSERT_EQ(state.batch_sizes.size(), 1u);
    EXPECT_EQ(state.batch_sizes[0], 1u);
    EXPECT_EQ(state.batch_first_subjects[0], 1u);
  }
  release_gate(&state, 2);

  ASSERT_TRUE(wait_gate(&state, [&state, &next_entered]() {
    return state.entered >= next_entered + 1 && state.consume_calls >= 2u;
  }));
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    ASSERT_EQ(state.batch_sizes.size(), 2u);
    EXPECT_EQ(state.batch_sizes[1], 10u);
    EXPECT_EQ(state.batch_first_thread_ids[1], second_thread);
    EXPECT_EQ(state.batch_last_thread_ids[1], second_thread);
    EXPECT_EQ(state.batch_first_subjects[1], 200u);
    EXPECT_EQ(state.batch_last_subjects[1], 209u);
  }
  next_entered = 3;
  release_gate(&state, next_entered);
  ASSERT_TRUE(wait_gate(&state, [&state, &next_entered]() {
    return state.entered >= next_entered + 1 && state.consume_calls >= 3u;
  }));
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    ASSERT_EQ(state.batch_sizes.size(), 3u);
    EXPECT_EQ(state.batch_sizes[2], 64u);
    EXPECT_EQ(state.batch_first_thread_ids[2], first_thread);
    EXPECT_EQ(state.batch_last_thread_ids[2], first_thread);
    EXPECT_EQ(state.batch_first_subjects[2], 100u);
    EXPECT_EQ(state.batch_last_subjects[2], 163u);
  }
  next_entered = 4;
  release_gate(&state, next_entered);
  ASSERT_TRUE(wait_gate(
    &state, [&state]() { return state.consume_calls == 4u && state.records.size() == 81u; }));

  ASSERT_EQ(state.batch_sizes.size(), 4u);
  for (size_t batch : state.batch_sizes) {
    EXPECT_GT(batch, 0u);
    EXPECT_LE(batch, 64u);
  }
  EXPECT_EQ(state.batch_sizes[3], 6u);
  EXPECT_EQ(state.batch_first_thread_ids[3], first_thread);
  EXPECT_EQ(state.batch_last_thread_ids[3], first_thread);
  EXPECT_EQ(state.batch_first_subjects[3], 164u);
  EXPECT_EQ(state.batch_last_subjects[3], 169u);

  std::set<uint64_t> delivered;
  for (const xTraceRecord &record : state.records) {
    EXPECT_EQ(record.thread_id == first_thread || record.thread_id == second_thread, true);
    EXPECT_EQ(record.kind, xTraceKind_WorkSubmit);
    delivered.insert(record.subject);
  }
  EXPECT_EQ(delivered.size(), 81u);
  EXPECT_EQ(state.consume_calls, 4u);
  EXPECT_EQ(state.drop_calls, 0u);

  guard.finish();
  EXPECT_EQ(state.drop_calls, 1u);
}

TEST(TracerTest, MultipleProducersAndConcurrentFlushes) {
  TraceTestRecorder rec;
  xTracer           tracer = nullptr;
  ASSERT_EQ(xTracerOpen(8, 4096, 1.0, recorder_consume, &rec, recorder_drop, &tracer), 0);

  xTraceContext            base = make_context(tracer, 999, 0, 0);
  std::vector<std::thread> producers;
  std::vector<std::thread> flushers;
  std::mutex               thread_id_mutex;
  std::set<uint64_t>       thread_ids;

  for (int t = 0; t < 4; t++) {
    producers.emplace_back([&, t]() {
      xTraceRetain(base);
      uint64_t thread_id = xTraceThreadId();
      {
        std::lock_guard<std::mutex> lock(thread_id_mutex);
        thread_ids.insert(thread_id);
      }
      for (uint64_t i = 0; i < 1000; i++) {
        xTraceContext context = base;
        context.task_id       = static_cast<uint64_t>(t * 1000 + i + 1);
        xTraceRecordAt(context, xTraceKind_WorkBegin, static_cast<uint64_t>(t * 1000 + i), i);
      }
      xTraceRelease(base);
    });
  }

  for (int t = 0; t < 3; t++) {
    flushers.emplace_back([&]() {
      for (int i = 0; i < 50; i++)
        xTracerFlush(tracer, recorder_done, &rec);
    });
  }

  for (auto &thread : producers)
    thread.join();
  for (auto &thread : flushers)
    thread.join();
  xTracerFlush(tracer, recorder_done, &rec);

  ASSERT_TRUE(wait_recorder_done(&rec, 151));
  ASSERT_TRUE(wait_recorder(&rec, [&rec]() { return rec.records.size() >= 4000u; }));
  EXPECT_EQ(rec.last_error, 0);
  EXPECT_EQ(rec.done_calls, 151u);
  EXPECT_EQ(rec.drop_calls, 0u);
  EXPECT_EQ(xTracerDropped(tracer), 0u);
  EXPECT_EQ(thread_ids.size(), 4u);

  std::set<uint64_t> subjects;
  for (const xTraceRecord &record : rec.records) {
    EXPECT_EQ(record.trace_id, 999u);
    EXPECT_NE(record.thread_id, 0u);
    EXPECT_EQ(record.kind, xTraceKind_WorkBegin);
    EXPECT_EQ(record.value, record.subject % 1000u);
    subjects.insert(record.subject);
  }
  EXPECT_EQ(rec.records.size(), 4000u);
  EXPECT_EQ(subjects.size(), 4000u);
  for (size_t batch : rec.batch_sizes) {
    EXPECT_GT(batch, 0u);
    EXPECT_LE(batch, 64u);
  }

  xTracerDestroy(tracer);
  EXPECT_EQ(rec.drop_calls, 1u);
}

TEST(TracerTest, RetainedContextIsInertAfterDestroy) {
  TraceTestGateState state;
  xTracer            tracer     = nullptr;
  int                open_error = xTracerOpen(1, 8, 1.0, gate_consume, &state, gate_drop, &tracer);
  ASSERT_EQ(open_error, 0);
  TraceGateGuard guard(&state);
  set_gate_tracer(&state, tracer);

  xTraceContext context = make_context(tracer, 1, 2, 3);
  xTraceRetain(context);
  xTraceRecordAt(context, xTraceKind_TaskSubmit, 10, 20);
  xTracerFlush(tracer, gate_done, &state);
  ASSERT_TRUE(wait_gate(&state, [&state]() { return state.done_calls >= 1; }));
  ASSERT_EQ(state.records.size(), 1u);

  (void)detach_gate_tracer(&state);
  xTracerDestroy(tracer);
  tracer = nullptr;
  EXPECT_EQ(state.drop_calls, 1u);

  xTraceRecordAt(context, xTraceKind_TaskFinish, 30, 40);
  EXPECT_EQ(state.records.size(), 1u);
  EXPECT_EQ(state.consume_calls, 1u);

  xTraceRelease(context);
  guard.finish();
}

TEST(TracerTest, DestroyCompletesPendingFlushAndDrains) {
  TraceTestGateState state;
  state.block_until  = 1;
  xTracer tracer     = nullptr;
  int     open_error = xTracerOpen(1, 8, 1.0, gate_consume, &state, gate_drop, &tracer);
  ASSERT_EQ(open_error, 0);
  TraceGateGuard guard(&state);
  set_gate_tracer(&state, tracer);

  xTraceContext context = make_context(tracer, 4, 5, 6);
  xTraceRecordAt(context, xTraceKind_TaskSubmit, 1, 0);
  ASSERT_TRUE(wait_gate_entered(&state, 1));
  xTraceRecordAt(context, xTraceKind_TaskPollBegin, 2, 0);

  xTracerFlush(tracer, gate_done, &state);
  EXPECT_EQ(state.done_calls, 0u);

  std::atomic<bool> destroyed{false};
  std::thread       destroyer([&]() {
    xTracerDestroy(tracer);
    destroyed.store(true, std::memory_order_release);
  });

  std::this_thread::yield();
  EXPECT_FALSE(destroyed.load(std::memory_order_acquire));
  release_gate(&state, 1);
  destroyer.join();
  (void)detach_gate_tracer(&state);
  tracer = nullptr;

  EXPECT_TRUE(destroyed.load(std::memory_order_acquire));
  ASSERT_TRUE(wait_gate(&state, [&state]() { return state.done_calls >= 1; }));
  EXPECT_TRUE(wait_gate(&state, [&state]() { return state.drop_calls >= 1; }));
  EXPECT_EQ(state.last_error, 0);
  EXPECT_EQ(state.drop_calls, 1u);
  EXPECT_EQ(state.records.size(), 2u);
  for (size_t batch : state.batch_sizes)
    EXPECT_GT(batch, 0u);
}

TEST(TracerTest, DestroyFromConsumeCallbackIsSafe) {
  TraceTestGateState state;
  state.block_until        = 1;
  state.self_destroy_entry = 1;
  xTracer tracer           = nullptr;
  int     open_error       = xTracerOpen(1, 8, 1.0, gate_consume, &state, gate_drop, &tracer);
  ASSERT_EQ(open_error, 0);
  TraceGateGuard guard(&state);
  set_gate_tracer(&state, tracer);

  xTraceContext context = make_context(tracer, 11, 12, 13);
  xTraceRetain(context);
  xTraceRecordAt(context, xTraceKind_TaskFinish, 77, 88);
  ASSERT_TRUE(wait_gate_entered(&state, 1));
  release_gate(&state, 1);
  tracer = nullptr;

  EXPECT_TRUE(wait_gate(&state, [&state]() { return state.drop_calls >= 1; }));
  ASSERT_EQ(state.records.size(), 1u);
  EXPECT_EQ(state.records[0].subject, 77u);

  xTraceRecordAt(context, xTraceKind_TaskSubmit, 99, 100);
  EXPECT_EQ(state.records.size(), 1u);
  EXPECT_EQ(state.consume_calls, 1u);

  xTraceRelease(context);
  guard.finish();
}

TEST(TracerTest, DestroyFromDoneCallbackIsSafe) {
  TraceTestGateState state;
  state.block_until     = 1;
  state.destroy_in_done = true;
  xTracer tracer        = nullptr;
  int     open_error    = xTracerOpen(1, 8, 1.0, gate_consume, &state, gate_drop, &tracer);
  ASSERT_EQ(open_error, 0);
  TraceGateGuard guard(&state);
  set_gate_tracer(&state, tracer);

  xTraceContext context = make_context(tracer, 21, 22, 23);
  xTraceRecordAt(context, xTraceKind_TaskSubmit, 1, 0);
  ASSERT_TRUE(wait_gate_entered(&state, 1));
  xTraceRecordAt(context, xTraceKind_TaskWake, 2, 0);
  xTracerFlush(tracer, gate_done, &state);
  tracer = nullptr;

  release_gate(&state, 1);
  ASSERT_TRUE(
    wait_gate(&state, [&state]() { return state.done_calls >= 1 && state.drop_calls >= 1; }));
  EXPECT_EQ(state.last_error, 0);
  EXPECT_EQ(state.records.size(), 2u);

  // The consumer frees the tracer after the callback; only the external state
  // is observed here, never the destroyed handle.
  EXPECT_TRUE(wait_gate(&state, [&state]() { return state.drop_calls == 1; }));
  guard.finish();
}

TEST(TracerTest, DestroyDoesNotWaitForRetainedProducerHandles) {
  TraceTestRecorder rec;
  xTracer           tracer = nullptr;
  ASSERT_EQ(xTracerOpen(4, 1024, 1.0, recorder_consume, &rec, recorder_drop, &tracer), 0);

  xTraceContext context = make_context(tracer, 300, 0, 0);
  xTraceRetain(context);

  std::atomic<uint64_t>    emitted{0};
  std::atomic<int>         active{0};
  std::atomic<bool>        stop{false};
  std::vector<std::thread> producers;

  for (int t = 0; t < 4; t++) {
    active.fetch_add(1, std::memory_order_relaxed);
    producers.emplace_back([&, t]() {
      xTraceRetain(context);
      for (uint64_t i = 0; i < 2000000 && !stop.load(std::memory_order_relaxed); i++) {
        xTraceContext snapshot = context;
        snapshot.task_id       = t + 1;
        xTraceRecordAt(snapshot, xTraceKind_WorkSubmit,
                       static_cast<uint64_t>(t) * 1000000000ull + i, i);
        emitted.fetch_add(1, std::memory_order_relaxed);
      }
      xTraceRelease(context);
      active.fetch_sub(1, std::memory_order_release);
    });
  }

  for (int i = 0; i < 100000 && emitted.load(std::memory_order_relaxed) < 200; i++)
    std::this_thread::yield();
  EXPECT_GE(emitted.load(std::memory_order_relaxed), 200u);

  uint64_t dropped_before_destroy = xTracerDropped(tracer);
  xTracerDestroy(tracer);
  EXPECT_GT(active.load(std::memory_order_acquire), 0);
  EXPECT_EQ(rec.drop_calls, 1u);

  stop.store(true, std::memory_order_relaxed);
  for (auto &thread : producers)
    thread.join();

  std::set<uint64_t> subjects;
  for (const xTraceRecord &record : rec.records) {
    EXPECT_EQ(record.trace_id, 300u);
    EXPECT_EQ(record.kind, xTraceKind_WorkSubmit);
    subjects.insert(record.subject);
  }
  EXPECT_EQ(subjects.size(), rec.records.size());
  EXPECT_LE(rec.records.size(), emitted.load(std::memory_order_relaxed));
  EXPECT_LE(dropped_before_destroy, emitted.load(std::memory_order_relaxed));

  xTraceRelease(context);
}

#endif // X_TRACING
