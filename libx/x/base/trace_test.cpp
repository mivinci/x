/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * trace_test.cpp - Tests for low-level native tracing primitives.
 */

#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <x/base/event.h>
#include <x/base/task.h>
#include <x/base/trace.h>

#if X_TRACING

#include <cerrno>

#include <x/base/trace_private.h>

#endif

TEST(TraceTest, KindValuesAreStable) {
  EXPECT_EQ(xTraceKind_TaskSubmit, 0);
  EXPECT_EQ(xTraceKind_TaskEnqueue, 1);
  EXPECT_EQ(xTraceKind_TaskPollBegin, 2);
  EXPECT_EQ(xTraceKind_TaskPollEnd, 3);
  EXPECT_EQ(xTraceKind_TaskWake, 4);
  EXPECT_EQ(xTraceKind_TaskYield, 5);
  EXPECT_EQ(xTraceKind_TaskSteal, 6);
  EXPECT_EQ(xTraceKind_TaskCancel, 7);
  EXPECT_EQ(xTraceKind_TaskFinish, 8);
  EXPECT_EQ(xTraceKind_TaskPublish, 9);
  EXPECT_EQ(xTraceKind_WorkSubmit, 10);
  EXPECT_EQ(xTraceKind_WorkBegin, 11);
  EXPECT_EQ(xTraceKind_WorkEnd, 12);
  EXPECT_EQ(xTraceKind_WorkPublish, 13);
  EXPECT_EQ(xTraceKind_SyncWait, 14);
  EXPECT_EQ(xTraceKind_SyncWake, 15);
  EXPECT_EQ(xTraceKind_SyncCancel, 16);
  EXPECT_EQ(xTraceKind_TcpConnect, 17);
  EXPECT_EQ(xTraceKind_TcpAccept, 18);
  EXPECT_EQ(xTraceKind_TcpRead, 19);
  EXPECT_EQ(xTraceKind_TcpWrite, 20);
  EXPECT_EQ(xTraceKind_TcpClose, 21);
  EXPECT_EQ(xTraceKind_TlsHandshakeBegin, 22);
  EXPECT_EQ(xTraceKind_TlsHandshakeEnd, 23);
  EXPECT_EQ(xTraceKind_HttpRequestBegin, 24);
  EXPECT_EQ(xTraceKind_HttpRequestEnd, 25);
  EXPECT_EQ(xTraceKind_HttpResponseBegin, 26);
  EXPECT_EQ(xTraceKind_HttpResponseEnd, 27);
  EXPECT_EQ(xTraceKind_WorkerPark, 28);
  EXPECT_EQ(xTraceKind_WorkerUnpark, 29);
  EXPECT_EQ(xTraceKind_WorkerSpinBegin, 30);
  EXPECT_EQ(xTraceKind_WorkerSpinEnd, 31);
  EXPECT_EQ(xTraceKind_WorkerSteal, 32);
  EXPECT_EQ(xTraceKind_WorkerQueue, 33);
  EXPECT_EQ(xTraceKind_TaskBudgetExhausted, 34);
  EXPECT_EQ(xTraceKind_TimerFire, 35);
  EXPECT_EQ(xTraceKind_IoPollBegin, 36);
  EXPECT_EQ(xTraceKind_IoPollEnd, 37);
  EXPECT_EQ(xTraceKind_ServiceBegin, 38);
  EXPECT_EQ(xTraceKind_ServiceQueue, 39);
  EXPECT_EQ(xTraceKind_ServiceAdmit, 40);
  EXPECT_EQ(xTraceKind_ServiceRetry, 41);
  EXPECT_EQ(xTraceKind_ServiceEnd, 42);
#if X_SIMULATION
  EXPECT_EQ(xTraceKind_SimStep, 43);
  EXPECT_EQ(xTraceKind_SimPacket, 44);
  EXPECT_EQ(xTraceKind_TraceBind, 45);
#else
  EXPECT_EQ(xTraceKind_TraceBind, 43);
#endif
  EXPECT_EQ(xTraceKind_RtcGather, xTraceKind_SpanEnd + 1);
  EXPECT_EQ(xTraceKind_Count, xTraceKind_RtcClose + 1);
}

TEST(TraceTest, DisabledMacroDoesNotEvaluateArguments) {
  int ctx_evals     = 0;
  int kind_evals    = 0;
  int subject_evals = 0;
  int value_evals   = 0;

  X_TRACE((++kind_evals, xTraceKind_TaskSubmit), (++subject_evals, uint64_t(1)),
          (++value_evals, uint64_t(2)));
  EXPECT_EQ(kind_evals, 0);
  EXPECT_EQ(subject_evals, 0);
  EXPECT_EQ(value_evals, 0);

#if X_TRACING
  xTraceContext previous = xTraceSwap(xTraceContext{});
  ASSERT_EQ(previous.sink, nullptr);
  X_TRACE_AT((++ctx_evals, xTraceContext{}), (++kind_evals, xTraceKind_TaskSubmit),
             (++subject_evals, uint64_t(1)), (++value_evals, uint64_t(2)));
  EXPECT_EQ(ctx_evals, 1);
  EXPECT_EQ(kind_evals, 0);
  EXPECT_EQ(subject_evals, 0);
  EXPECT_EQ(value_evals, 0);

  xTraceContext restore = xTraceSwap(previous);
  EXPECT_EQ(restore.sink, nullptr);
#else
  X_TRACE_AT((++ctx_evals, xTraceContext{}), (++kind_evals, xTraceKind_TaskSubmit),
             (++subject_evals, uint64_t(1)), (++value_evals, uint64_t(2)));
  EXPECT_EQ(ctx_evals, 0);
  EXPECT_EQ(kind_evals, 0);
  EXPECT_EQ(subject_evals, 0);
  EXPECT_EQ(value_evals, 0);
#endif
}

#if X_TRACING

struct TraceCaptureState {
  std::mutex                mutex;
  std::vector<xTraceRecord> records;
  int                       retains     = 0;
  int                       releases    = 0;
  bool                      alter_errno = false;
};

struct TraceFakeSink {
  struct xTraceSink_ vtable = {};
  TraceCaptureState *state;
};

static TraceFakeSink *fake_sink_from(xTraceSink sink) {
  return reinterpret_cast<TraceFakeSink *>(sink);
}

static void fake_retain(xTraceSink sink) {
  TraceCaptureState          *state = fake_sink_from(sink)->state;
  std::lock_guard<std::mutex> lock(state->mutex);
  state->retains++;
}

static void fake_release(xTraceSink sink) {
  TraceCaptureState          *state = fake_sink_from(sink)->state;
  std::lock_guard<std::mutex> lock(state->mutex);
  state->releases++;
}

static void fake_record(xTraceSink sink, const xTraceRecord *record) {
  TraceCaptureState *state = fake_sink_from(sink)->state;
  if (state->alter_errno) errno = EIO;
  std::lock_guard<std::mutex> lock(state->mutex);
  state->records.push_back(*record);
}

TEST(TraceTest, KindNamesAreLowerDottedAndSafe) {
  EXPECT_STREQ(xTraceKindName(xTraceKind_TaskSubmit), "task.submit");
  EXPECT_STREQ(xTraceKindName(xTraceKind_TaskPollBegin), "task.poll.begin");
  EXPECT_STREQ(xTraceKindName(xTraceKind_WorkPublish), "work.publish");
  EXPECT_STREQ(xTraceKindName(xTraceKind_TlsHandshakeEnd), "tls.handshake.end");
  EXPECT_STREQ(xTraceKindName(xTraceKind_HttpResponseEnd), "http.response.end");
  EXPECT_STREQ(xTraceKindName(xTraceKind_WorkerPark), "worker.park");
  EXPECT_STREQ(xTraceKindName(xTraceKind_WorkerUnpark), "worker.unpark");
  EXPECT_STREQ(xTraceKindName(xTraceKind_WorkerSpinBegin), "worker.spin.begin");
  EXPECT_STREQ(xTraceKindName(xTraceKind_WorkerSpinEnd), "worker.spin.end");
  EXPECT_STREQ(xTraceKindName(xTraceKind_WorkerSteal), "worker.steal");
  EXPECT_STREQ(xTraceKindName(xTraceKind_WorkerQueue), "worker.queue");
  EXPECT_STREQ(xTraceKindName(xTraceKind_TaskBudgetExhausted), "task.budget.exhausted");
  EXPECT_STREQ(xTraceKindName(xTraceKind_TimerFire), "timer.fire");
  EXPECT_STREQ(xTraceKindName(xTraceKind_IoPollBegin), "io.poll.begin");
  EXPECT_STREQ(xTraceKindName(xTraceKind_IoPollEnd), "io.poll.end");
  EXPECT_STREQ(xTraceKindName(xTraceKind_ServiceBegin), "service.begin");
  EXPECT_STREQ(xTraceKindName(xTraceKind_ServiceQueue), "service.queue");
  EXPECT_STREQ(xTraceKindName(xTraceKind_ServiceAdmit), "service.admit");
  EXPECT_STREQ(xTraceKindName(xTraceKind_ServiceRetry), "service.retry");
  EXPECT_STREQ(xTraceKindName(xTraceKind_ServiceEnd), "service.end");
  EXPECT_STREQ(xTraceKindName(xTraceKind_TraceBind), "trace.bind");
  EXPECT_STREQ(xTraceKindName(xTraceKind_SpanBegin), "span.begin");
  EXPECT_STREQ(xTraceKindName(xTraceKind_SpanEnd), "span.end");
  EXPECT_STREQ(xTraceKindName(xTraceKind_RtcGather), "rtc.gather");
  EXPECT_STREQ(xTraceKindName(xTraceKind_RtcRestart), "rtc.restart");
  EXPECT_STREQ(xTraceKindName(xTraceKind_RtcCheck), "rtc.check");
  EXPECT_STREQ(xTraceKindName(xTraceKind_RtcSelected), "rtc.selected");
  EXPECT_STREQ(xTraceKindName(xTraceKind_RtcConsentLost), "rtc.consent.lost");
  EXPECT_STREQ(xTraceKindName(xTraceKind_RtcTurnRefresh), "rtc.turn.refresh");
  EXPECT_STREQ(xTraceKindName(xTraceKind_RtcDtls), "rtc.dtls");
  EXPECT_STREQ(xTraceKindName(xTraceKind_RtcSctp), "rtc.sctp");
  EXPECT_STREQ(xTraceKindName(xTraceKind_RtcChannelOpen), "rtc.channel.open");
  EXPECT_STREQ(xTraceKindName(xTraceKind_RtcChannelClose), "rtc.channel.close");
  EXPECT_STREQ(xTraceKindName(xTraceKind_RtcClose), "rtc.close");
  EXPECT_STREQ(xTraceKindName(static_cast<xTraceKind>(-1)), "unknown");
  EXPECT_STREQ(xTraceKindName(xTraceKind_Count), "unknown");
  EXPECT_STREQ(xTraceKindName(static_cast<xTraceKind>(xTraceKind_Count + 100)), "unknown");
}

TEST(TraceTest, RootAndChildSpanIdsUseDisjointWordsAcrossRefills) {
  std::set<uint64_t> words;
  for (size_t i = 0; i < 64; ++i) {
    uint64_t   trace[2] = {};
    const auto root     = xTraceNewSpanId(trace);
    const auto child    = xTraceNewSpanId(nullptr);
    ASSERT_NE(root, 0u);
    ASSERT_NE(child, 0u);
    ASSERT_NE(trace[0] | trace[1], 0u);
    for (auto id : {root, child, trace[0], trace[1]})
      EXPECT_TRUE(words.insert(id).second);
  }
}

TEST(TraceTest, IdsAreNonzeroAndUnique) {
  uint64_t first  = xTraceNextId();
  uint64_t second = xTraceNextId();
  EXPECT_NE(first, uint64_t(0));
  EXPECT_NE(second, uint64_t(0));
  EXPECT_NE(first, second);

  std::mutex               mutex;
  std::set<uint64_t>       ids;
  std::set<uint64_t>       thread_ids;
  std::vector<std::thread> threads;

  for (int t = 0; t < 4; t++) {
    threads.emplace_back([&]() {
      uint64_t thread_id = xTraceThreadId();
      EXPECT_NE(thread_id, uint64_t(0));
      EXPECT_EQ(xTraceThreadId(), thread_id);

      std::vector<uint64_t> local;
      local.reserve(256);
      for (int i = 0; i < 256; i++)
        local.push_back(xTraceNextId());

      std::lock_guard<std::mutex> lock(mutex);
      thread_ids.insert(thread_id);
      ids.insert(local.begin(), local.end());
    });
  }
  for (auto &thread : threads)
    thread.join();

  uint64_t main_thread = xTraceThreadId();
  EXPECT_NE(main_thread, uint64_t(0));
  EXPECT_EQ(xTraceThreadId(), main_thread);
  EXPECT_EQ(thread_ids.size(), 4u);
  EXPECT_EQ(ids.size(), 4u * 256u);
  EXPECT_EQ(ids.count(0), 0u);
}

TEST(TraceTest, TlsBindingRestoresPreviousContext) {
  TraceCaptureState state;
  TraceFakeSink     sink;
  sink.vtable.retain  = fake_retain;
  sink.vtable.release = fake_release;
  sink.vtable.record  = fake_record;
  sink.state          = &state;

  xTraceContext empty;
  empty.sink     = nullptr;
  empty.trace_id = 0;
  empty.span_id  = 0;
  empty.task_id  = 0;

  xTraceContext a;
  a.sink     = reinterpret_cast<xTraceSink>(&sink.vtable);
  a.trace_id = 11;
  a.span_id  = 22;
  a.task_id  = 33;

  xTraceContext b;
  b.sink     = reinterpret_cast<xTraceSink>(&sink.vtable);
  b.trace_id = 44;
  b.span_id  = 55;
  b.task_id  = 66;

  xTraceContext previous = xTraceSwap(a);
  EXPECT_EQ(previous.sink, nullptr);
  EXPECT_EQ(previous.trace_id, 0u);

  xTraceContext current = xTraceCurrent();
  EXPECT_EQ(current.sink, a.sink);
  EXPECT_EQ(current.trace_id, a.trace_id);
  EXPECT_EQ(current.span_id, a.span_id);
  EXPECT_EQ(current.task_id, a.task_id);

  xTraceContext inner = xTraceSwap(b);
  EXPECT_EQ(inner.sink, a.sink);
  EXPECT_EQ(inner.trace_id, a.trace_id);
  EXPECT_EQ(xTraceCurrent().trace_id, b.trace_id);

  xTraceContext outer = xTraceSwap(inner);
  EXPECT_EQ(outer.sink, b.sink);
  EXPECT_EQ(outer.trace_id, b.trace_id);
  EXPECT_EQ(xTraceCurrent().trace_id, a.trace_id);

  xTraceContext restored = xTraceSwap(previous);
  EXPECT_EQ(restored.sink, a.sink);
  EXPECT_EQ(restored.trace_id, a.trace_id);
  EXPECT_EQ(xTraceCurrent().sink, nullptr);
}

TEST(TraceTest, LoopScopeIsolatesAndRestoresNativeContext) {
  xTraceSink_   sink  = {};
  xTraceContext outer = {&sink, 1, 2, 3};
  xTraceContext seen  = {};
  xEventLoop    loop  = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);

  xTraceContext previous = xTraceSwap(outer);
  auto          capture  = [](void *arg) { *static_cast<xTraceContext *>(arg) = xTraceCurrent(); };
  EXPECT_EQ(xEventLoopPost(loop, capture, &seen), xErrno_Ok);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(seen.sink, outer.sink);
  EXPECT_EQ(seen.trace_id, 1u);
  EXPECT_EQ(seen.span_id, 2u);
  EXPECT_EQ(seen.task_id, 3u);

  xTraceLoopScope scope          = {&sink, true};
  xTraceLoopScope previous_scope = xTraceSwapLoopScope(scope);
  EXPECT_EQ(xEventLoopPost(loop, capture, &seen), xErrno_Ok);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(seen.sink, &sink);
  EXPECT_EQ(seen.trace_id, 0u);
  EXPECT_EQ(seen.span_id, 0u);
  EXPECT_EQ(seen.task_id, 0u);
  xTraceContext after = xTraceCurrent();
  EXPECT_EQ(after.sink, outer.sink);
  EXPECT_EQ(after.trace_id, 1u);
  EXPECT_EQ(after.span_id, 2u);
  EXPECT_EQ(after.task_id, 3u);

  xTraceSwap(previous);
  xTraceSwapLoopScope(previous_scope);
  xEventLoopDestroy(loop);
}

TEST(TraceTest, RecordAtFillsFieldsAndPreservesErrno) {
  TraceCaptureState state;
  state.alter_errno = true;
  TraceFakeSink sink;
  sink.vtable.retain  = fake_retain;
  sink.vtable.release = fake_release;
  sink.vtable.record  = fake_record;
  sink.state          = &state;

  xTraceContext context;
  context.sink     = reinterpret_cast<xTraceSink>(&sink.vtable);
  context.trace_id = 101;
  context.span_id  = 202;
  context.task_id  = 303;

  xTraceContext previous = xTraceSwap(context);
  errno                  = ERANGE;
  xTraceRecordAt(context, xTraceKind_TcpRead, 404, 505);
  EXPECT_EQ(errno, ERANGE);

  X_TRACE(xTraceKind_WorkEnd, 606, 707);
  EXPECT_EQ(errno, ERANGE);

  xTraceContext restored = xTraceSwap(previous);
  EXPECT_EQ(restored.sink, context.sink);

  ASSERT_EQ(state.records.size(), 2u);
  const xTraceRecord &first = state.records[0];
  EXPECT_NE(first.timestamp_ns, 0u);
  EXPECT_EQ(first.thread_id, xTraceThreadId());
  EXPECT_EQ(first.trace_id, context.trace_id);
  EXPECT_EQ(first.span_id, context.span_id);
  EXPECT_EQ(first.task_id, context.task_id);
  EXPECT_EQ(first.subject, 404u);
  EXPECT_EQ(first.value, 505u);
  EXPECT_EQ(first.kind, xTraceKind_TcpRead);

  const xTraceRecord &second = state.records[1];
  EXPECT_GE(second.timestamp_ns, first.timestamp_ns);
  EXPECT_EQ(second.subject, 606u);
  EXPECT_EQ(second.value, 707u);
  EXPECT_EQ(second.kind, xTraceKind_WorkEnd);
}

TEST(TraceTest, InvalidKindDoesNotReachSink) {
  TraceCaptureState state;
  TraceFakeSink     sink;
  sink.vtable.retain  = fake_retain;
  sink.vtable.release = fake_release;
  sink.vtable.record  = fake_record;
  sink.state          = &state;

  xTraceContext context;
  context.sink     = reinterpret_cast<xTraceSink>(&sink.vtable);
  context.trace_id = 1;
  context.span_id  = 2;
  context.task_id  = 3;

  errno = ERANGE;
  xTraceRecordAt(context, xTraceKind_Count, 10, 20);
  EXPECT_EQ(errno, ERANGE);
  xTraceRecordAt(context, static_cast<xTraceKind>(-1), 30, 40);
  EXPECT_EQ(errno, ERANGE);
  xTraceRecordAt(context, static_cast<xTraceKind>(xTraceKind_Count + 1), 50, 60);
  EXPECT_EQ(errno, ERANGE);
  EXPECT_TRUE(state.records.empty());

  xTraceRecordAt(context, xTraceKind_TcpAccept, 70, 80);
  ASSERT_EQ(state.records.size(), 1u);
  EXPECT_EQ(state.records[0].kind, xTraceKind_TcpAccept);
  EXPECT_EQ(state.records[0].subject, 70u);
  EXPECT_EQ(state.records[0].value, 80u);
}

TEST(TraceTest, EnabledMacroWithSinkEvaluatesArgumentsOnce) {
  TraceCaptureState state;
  TraceFakeSink     sink;
  sink.vtable.retain  = fake_retain;
  sink.vtable.release = fake_release;
  sink.vtable.record  = fake_record;
  sink.state          = &state;

  xTraceContext context;
  context.sink     = reinterpret_cast<xTraceSink>(&sink.vtable);
  context.trace_id = 1;
  context.span_id  = 2;
  context.task_id  = 3;

  int ctx_evals     = 0;
  int kind_evals    = 0;
  int subject_evals = 0;
  int value_evals   = 0;

  xTraceContext previous = xTraceSwap(context);
  X_TRACE((++kind_evals, xTraceKind_TaskYield), (++subject_evals, uint64_t(91)),
          (++value_evals, uint64_t(92)));
  X_TRACE_AT((++ctx_evals, context), (++kind_evals, xTraceKind_TaskSteal),
             (++subject_evals, uint64_t(93)), (++value_evals, uint64_t(94)));
  xTraceSwap(previous);

  EXPECT_EQ(ctx_evals, 1);
  EXPECT_EQ(kind_evals, 2);
  EXPECT_EQ(subject_evals, 2);
  EXPECT_EQ(value_evals, 2);
  ASSERT_EQ(state.records.size(), 2u);
  EXPECT_EQ(state.records[0].kind, xTraceKind_TaskYield);
  EXPECT_EQ(state.records[0].subject, 91u);
  EXPECT_EQ(state.records[0].value, 92u);
  EXPECT_EQ(state.records[1].kind, xTraceKind_TaskSteal);
  EXPECT_EQ(state.records[1].subject, 93u);
  EXPECT_EQ(state.records[1].value, 94u);
}

TEST(TraceTest, ServiceKindsAreOrdinaryEvents) {
  TraceCaptureState state;
  TraceFakeSink     sink;
  sink.vtable.record = fake_record;
  sink.state         = &state;

  xTraceContext    context = {&sink.vtable, 1, 2, 3};
  const auto       subject = xTraceNextId();
  const xTraceKind kinds[] = {
    xTraceKind_ServiceBegin, xTraceKind_ServiceQueue, xTraceKind_ServiceAdmit,
    xTraceKind_ServiceRetry, xTraceKind_ServiceEnd,
  };
  const uint64_t values[] = {UINT64_MAX, 1, 2, 15, 7};
  for (int i = 0; i < 5; i++)
    xTraceRecordAt(context, kinds[i], subject, values[i]);

  ASSERT_EQ(state.records.size(), 5u);
  for (int i = 0; i < 5; i++) {
    EXPECT_EQ(state.records[i].kind, kinds[i]);
    EXPECT_EQ(state.records[i].subject, subject);
    EXPECT_EQ(state.records[i].value, values[i]);
  }
}

TEST(TraceTest, RetainAndReleaseDelegateToSink) {
  TraceCaptureState state;
  TraceFakeSink     sink;
  sink.vtable.retain  = fake_retain;
  sink.vtable.release = fake_release;
  sink.vtable.record  = fake_record;
  sink.state          = &state;

  xTraceContext context;
  context.sink     = reinterpret_cast<xTraceSink>(&sink.vtable);
  context.trace_id = 1;
  context.span_id  = 2;
  context.task_id  = 3;

  xTraceRetain(context);
  xTraceRetain(context);
  xTraceRelease(context);
  EXPECT_EQ(state.retains, 2);
  EXPECT_EQ(state.releases, 1);

  xTraceContext empty;
  empty.sink = nullptr;
  xTraceRetain(empty);
  xTraceRelease(empty);
  EXPECT_EQ(state.retains, 2);
  EXPECT_EQ(state.releases, 1);
}

TEST(TraceTest, SamplingIsExactDeterministicAndUniform) {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(xTraceSample(0, 0.0));
  EXPECT_FALSE(xTraceSample(17, -1.0));
  EXPECT_FALSE(xTraceSample(17, nan));
  EXPECT_FALSE(xTraceSample(UINT64_MAX, 0.0));
  EXPECT_TRUE(xTraceSample(17, 1.0));
  EXPECT_TRUE(xTraceSample(17, 2.0));
  EXPECT_TRUE(xTraceSample(0, 1.0));

  int sampled_quarter = 0;
  int sampled_half    = 0;
  for (uint64_t id = 1; id <= 2000; id++) {
    bool quarter = xTraceSample(id, 0.25);
    EXPECT_EQ(quarter, xTraceSample(id, 0.25));
    if (quarter) {
      sampled_quarter++;
      EXPECT_TRUE(xTraceSample(id, 0.5));
    }
    if (xTraceSample(id, 0.5)) sampled_half++;
  }
  EXPECT_GE(sampled_quarter, 350);
  EXPECT_LE(sampled_quarter, 650);
  EXPECT_GE(sampled_half, 800);
  EXPECT_LE(sampled_half, 1200);
  EXPECT_GE(sampled_half, sampled_quarter);
}

#endif // X_TRACING
