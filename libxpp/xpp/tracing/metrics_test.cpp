/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <thread>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/option.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/field.h>
#include <xpp/tracing/layer.h>
#include <xpp/tracing/metrics.h>

#include <x/base/time.h>
#include <x/base/trace.h>

namespace {

using xpp::tracing::Context;
using xpp::tracing::Event;
using xpp::tracing::Fields;
using xpp::tracing::Level;
using xpp::tracing::Metadata;
using xpp::tracing::Metrics;
using xpp::tracing::MetricsSnapshot;
using xpp::tracing::SpanData;
using xpp::tracing::SpanId;

void sleep_millis(unsigned millis) {
  std::this_thread::sleep_for(std::chrono::milliseconds(millis));
}

TEST(TracingMetrics, IsCopyableAndSharesState) {
  static_assert(std::is_copy_constructible<Metrics>::value, "Metrics must be copyable");
  static_assert(std::is_copy_assignable<Metrics>::value, "Metrics must be copy-assignable");

  Metrics first  = xpp::tracing::metrics();
  Metrics second = first;

  const Event event(Metadata(Level::Info), "shared", Fields(), 0);
  first.on_event(event, Context());
  second.on_event(event, Context());

  const MetricsSnapshot snapshot = first.snapshot();
  EXPECT_EQ(snapshot.events[static_cast<size_t>(Level::Info)], 2u);
  EXPECT_EQ(second.snapshot().events[static_cast<size_t>(Level::Info)], 2u);
}

TEST(TracingMetrics, CountsEverySeverityAndFiltersByLevel) {
  Metrics     metrics  = xpp::tracing::metrics();
  const Level levels[] = {Level::Trace, Level::Debug, Level::Info, Level::Warn, Level::Error};
  for (Level level : levels) {
    const Event event(Metadata(level), "message", Fields(), 0);
    metrics.on_event(event, Context());
  }

  MetricsSnapshot snapshot = metrics.snapshot();
  for (size_t i = 0; i < 5; ++i)
    EXPECT_EQ(snapshot.events[i], 1u);

  Metrics filtered = metrics.level(Level::Warn);
  filtered.on_event(Event(Metadata(Level::Debug), "filtered out", Fields(), 0), Context());
  filtered.on_event(Event(Metadata(Level::Warn), "counted by copy", Fields(), 0), Context());
  EXPECT_FALSE(filtered.enabled(Metadata(Level::Info)));
  EXPECT_TRUE(filtered.enabled(Metadata(Level::Warn)));
  EXPECT_TRUE(filtered.enabled(Metadata(Level::Error)));
  EXPECT_EQ(filtered.level(), Level::Warn);
  EXPECT_EQ(metrics.level(), Level::Trace);
  EXPECT_EQ(metrics.snapshot().events[static_cast<size_t>(Level::Debug)], 2u);
  EXPECT_EQ(metrics.snapshot().events[static_cast<size_t>(Level::Warn)], 2u);

  xpp::tracing::_::Layer layer = xpp::tracing::_::Layer::make<Metrics>(filtered);
  EXPECT_TRUE(layer.enabled(Metadata(Level::Warn)));
  EXPECT_FALSE(layer.enabled(Metadata(Level::Debug)));
  xpp::Option<xpp::Arc<xpp::tracing::OwnedEvent>> shared;
  layer.event(Event(Metadata(Level::Warn), "kept by layer", Fields(), 0), Context(), shared);
  EXPECT_EQ(metrics.snapshot().events[static_cast<size_t>(Level::Warn)], 3u);
  EXPECT_EQ(metrics.snapshot().events[static_cast<size_t>(Level::Debug)], 2u);
}

TEST(TracingMetrics, CountsNativeRecordsByStableKindIndex) {
  Metrics metrics = xpp::tracing::metrics();
  for (int kind = 0; kind < xTraceKind_Count; ++kind) {
    xTraceRecord record{};
    record.kind = static_cast<xTraceKind>(kind);
    metrics.on_runtime(record);
  }
  xTraceRecord invalid{};
  invalid.kind = static_cast<xTraceKind>(xTraceKind_Count);
  metrics.on_runtime(invalid);
  invalid.kind = static_cast<xTraceKind>(-1);
  metrics.on_runtime(invalid);

  const MetricsSnapshot snapshot = metrics.snapshot();
  for (int kind = 0; kind < xTraceKind_Count; ++kind)
    EXPECT_EQ(snapshot.runtime[kind], 1u) << "kind=" << kind;
}

TEST(TracingMetrics, HistogramBoundsArePowerOfTwoMicrosecondsWithOverflow) {
  using xpp::tracing::_::metrics_duration_bucket;
  EXPECT_EQ(metrics_duration_bucket(0), 0u);
  EXPECT_EQ(metrics_duration_bucket(999), 0u);
  EXPECT_EQ(metrics_duration_bucket(1000), 1u); // [1, 2) us
  EXPECT_EQ(metrics_duration_bucket(1999), 1u);
  EXPECT_EQ(metrics_duration_bucket(2000), 2u); // [2, 4) us
  EXPECT_EQ(metrics_duration_bucket(3999), 2u);
  EXPECT_EQ(metrics_duration_bucket(4000), 3u);               // [4, 8) us
  EXPECT_EQ(metrics_duration_bucket(UINT64_C(1) << 30), 21u); // 2^30 ns == 2^20 us
  EXPECT_EQ(metrics_duration_bucket((UINT64_C(1) << 30) * UINT64_C(1000)), 31u);
  EXPECT_EQ(metrics_duration_bucket(std::numeric_limits<uint64_t>::max()), 31u);
  EXPECT_EQ(xpp::tracing::kMetricsDurationBuckets, 32u);
}

TEST(TracingMetrics, TracksSpanLifecycleAndRecordsDurationBucket) {
  Metrics      metrics = xpp::tracing::metrics();
  const SpanId id      = 10;

  metrics.on_new_span(SpanData(Context(1, id, 0), "work", Fields(), 0));
  MetricsSnapshot snapshot = metrics.snapshot();
  EXPECT_EQ(snapshot.spans_started, 1u);
  EXPECT_EQ(snapshot.spans_closed, 0u);
  EXPECT_EQ(snapshot.spans_active, 1u);

  sleep_millis(2);
  metrics.on_close(id);
  snapshot = metrics.snapshot();
  EXPECT_EQ(snapshot.spans_started, 1u);
  EXPECT_EQ(snapshot.spans_closed, 1u);
  EXPECT_EQ(snapshot.spans_active, 0u);
  EXPECT_GE(snapshot.span_total_ns, UINT64_C(1000000));
  EXPECT_GE(
    snapshot.span_duration[xpp::tracing::_::metrics_duration_bucket(snapshot.span_total_ns)], 1u);
  uint64_t total = 0;
  for (size_t i = 0; i < xpp::tracing::kMetricsDurationBuckets; ++i)
    total += snapshot.span_duration[i];
  EXPECT_EQ(total, 1u);
}

TEST(TracingMetrics, EnterExitAccountsActiveTimeAndOverlap) {
  Metrics      metrics = xpp::tracing::metrics();
  const SpanId id      = 42;
  metrics.on_new_span(SpanData(Context(1, id, 0), "nested", Fields(), xMonoNs()));

  metrics.on_enter(id);
  metrics.on_enter(id); // overlapping/nested re-entry of the same span
  sleep_millis(2);
  const MetricsSnapshot open = metrics.snapshot();
  EXPECT_EQ(open.enters, 2u);
  EXPECT_EQ(open.exits, 0u);
  EXPECT_GE(open.span_active_ns, UINT64_C(4000000)); // two intervals, each >= 2ms

  metrics.on_exit(id);
  metrics.on_exit(id);
  const MetricsSnapshot exited = metrics.snapshot();
  EXPECT_EQ(exited.exits, 2u);
  EXPECT_GE(exited.span_active_ns, UINT64_C(4000000));

  metrics.on_close(id);
  const MetricsSnapshot closed = metrics.snapshot();
  EXPECT_EQ(closed.spans_active, 0u);
  EXPECT_GE(closed.span_total_ns, UINT64_C(2000000));
  EXPECT_EQ(closed.span_active_ns, exited.span_active_ns);
}

TEST(TracingMetrics, CloseChargesUnfinishedEntriesAndRemovesActiveState) {
  Metrics      metrics = xpp::tracing::metrics();
  const SpanId id      = 77;
  metrics.on_new_span(SpanData(Context(1, id, 0), "unfinished", Fields(), xMonoNs()));
  metrics.on_enter(id);
  sleep_millis(2);
  metrics.on_close(id);

  const MetricsSnapshot snapshot = metrics.snapshot();
  EXPECT_EQ(snapshot.spans_active, 0u);
  EXPECT_EQ(snapshot.enters, 1u);
  EXPECT_EQ(snapshot.exits, 0u);
  EXPECT_GE(snapshot.span_active_ns, UINT64_C(2000000));
  EXPECT_GE(snapshot.span_total_ns, UINT64_C(2000000));
}

TEST(TracingMetrics, MigrationCountsOnlyThreadChangesAfterFirstEntry) {
  Metrics      metrics = xpp::tracing::metrics();
  const SpanId id      = 99;

  metrics.on_new_span(SpanData(Context(1, id, 0), "migrating", Fields(), xMonoNs()));
  metrics.on_enter(id);
  metrics.on_exit(id);
  EXPECT_EQ(metrics.snapshot().migrations, 0u);

  std::thread second([&] {
    metrics.on_enter(id);
    metrics.on_exit(id);
  });
  second.join();
  EXPECT_EQ(metrics.snapshot().migrations, 1u);

  std::thread same([&] {
    metrics.on_enter(id);
    metrics.on_exit(id);
    metrics.on_enter(id);
    metrics.on_exit(id);
  });
  same.join();
  // The first worker thread differs from the main thread, so only one more
  // change is charged for the second worker's first entry.
  EXPECT_EQ(metrics.snapshot().migrations, 2u);
  metrics.on_close(id);
}

TEST(TracingMetrics, RepeatedClosedSpansLeaveNoActiveState) {
  Metrics metrics = xpp::tracing::metrics();
  for (uint64_t i = 1; i <= 5000; ++i) {
    const SpanId id = i;
    metrics.on_new_span(SpanData(Context(id, id, 0), "short", Fields(), xMonoNs()));
    metrics.on_enter(id);
    metrics.on_exit(id);
    metrics.on_close(id);
  }

  const MetricsSnapshot snapshot = metrics.snapshot();
  EXPECT_EQ(snapshot.spans_started, 5000u);
  EXPECT_EQ(snapshot.spans_closed, 5000u);
  EXPECT_EQ(snapshot.spans_active, 0u);
  EXPECT_EQ(snapshot.enters, 5000u);
  EXPECT_EQ(snapshot.exits, 5000u);
  uint64_t durations = 0;
  for (size_t i = 0; i < xpp::tracing::kMetricsDurationBuckets; ++i)
    durations += snapshot.span_duration[i];
  EXPECT_EQ(durations, 5000u);

  // State is reusable after bulk removal.
  const SpanId live = 10001;
  metrics.on_new_span(SpanData(Context(live, live, 0), "live", Fields(), xMonoNs()));
  EXPECT_EQ(metrics.snapshot().spans_active, 1u);
  metrics.on_close(live);
  EXPECT_EQ(metrics.snapshot().spans_active, 0u);
}

TEST(TracingMetrics, DistinguishesHighBitsAcrossGrowthAndRemoval) {
  Metrics          metrics    = xpp::tracing::metrics();
  constexpr SpanId kSpanCount = 64;
  for (SpanId i = 1; i <= kSpanCount; ++i) {
    const SpanId id = (i << 32) | 7;
    metrics.on_new_span(SpanData(Context(1, id), "wide", Fields(), xMonoNs()));
    metrics.on_enter(id);
  }
  EXPECT_EQ(metrics.snapshot().spans_active, kSpanCount);

  for (SpanId i = kSpanCount; i != 0; --i) {
    const SpanId id = (i << 32) | 7;
    metrics.on_exit(id);
    metrics.on_close(id);
    metrics.on_close(id);
  }
  const MetricsSnapshot snapshot = metrics.snapshot();
  EXPECT_EQ(snapshot.spans_active, 0u);
  EXPECT_EQ(snapshot.spans_closed, kSpanCount);
  EXPECT_EQ(snapshot.exits, kSpanCount);
}

TEST(TracingMetrics, ConcurrentCallbacksAccumulateExactly) {
  Metrics          metrics     = xpp::tracing::metrics();
  constexpr size_t kThreads    = 4;
  constexpr size_t kIterations = 2500;

  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (size_t thread = 0; thread < kThreads; ++thread) {
    threads.emplace_back([&, thread] {
      for (size_t i = 0; i < kIterations; ++i) {
        const SpanId id = static_cast<SpanId>(thread * kIterations + i + 1);
        metrics.on_event(Event(Metadata(Level::Info), "concurrent", Fields(), 0), Context());
        xTraceRecord record{};
        record.kind = xTraceKind_TaskSubmit;
        metrics.on_runtime(record);
        metrics.on_new_span(SpanData(Context(id, id, 0), "concurrent", Fields(), xMonoNs()));
        metrics.on_enter(id);
        metrics.on_exit(id);
        metrics.on_close(id);
      }
    });
  }
  for (std::thread &thread : threads)
    thread.join();

  const MetricsSnapshot snapshot = metrics.snapshot();
  const uint64_t        expected = static_cast<uint64_t>(kThreads * kIterations);
  EXPECT_EQ(snapshot.events[static_cast<size_t>(Level::Info)], expected);
  EXPECT_EQ(snapshot.runtime[xTraceKind_TaskSubmit], expected);
  EXPECT_EQ(snapshot.spans_started, expected);
  EXPECT_EQ(snapshot.spans_closed, expected);
  EXPECT_EQ(snapshot.spans_active, 0u);
  EXPECT_EQ(snapshot.enters, expected);
  EXPECT_EQ(snapshot.exits, expected);
}

TEST(TracingMetrics, ConcurrentSameSpanReentryAccumulatesPerThread) {
  Metrics      metrics = xpp::tracing::metrics();
  const SpanId id      = 12345;
  metrics.on_new_span(SpanData(Context(1, id, 0), "shared", Fields(), xMonoNs()));

  std::thread first([&] {
    metrics.on_enter(id);
    metrics.on_enter(id);
    sleep_millis(2);
    metrics.on_exit(id);
    metrics.on_exit(id);
  });
  std::thread second([&] {
    metrics.on_enter(id);
    metrics.on_enter(id);
    sleep_millis(2);
    metrics.on_exit(id);
    metrics.on_exit(id);
  });
  first.join();
  second.join();

  const MetricsSnapshot snapshot = metrics.snapshot();
  EXPECT_EQ(snapshot.enters, 4u);
  EXPECT_EQ(snapshot.exits, 4u);
  EXPECT_GE(snapshot.migrations, 1u);
  EXPECT_GE(snapshot.span_active_ns, UINT64_C(8000000)); // two threads x two nested entries x 2ms
  metrics.on_close(id);
  EXPECT_EQ(metrics.snapshot().spans_active, 0u);
}

TEST(TracingMetrics, UnmatchedThreadExitDoesNotUnderflowOrCount) {
  Metrics      metrics = xpp::tracing::metrics();
  const SpanId id      = 54321;
  metrics.on_new_span(SpanData(Context(1, id, 0), "unmatched", Fields(), xMonoNs()));
  metrics.on_enter(id);

  std::thread other([&] { metrics.on_exit(id); });
  other.join();
  MetricsSnapshot snapshot = metrics.snapshot();
  EXPECT_EQ(snapshot.enters, 1u);
  EXPECT_EQ(snapshot.exits, 0u);

  metrics.on_exit(id);
  snapshot = metrics.snapshot();
  EXPECT_EQ(snapshot.exits, 1u);
  EXPECT_EQ(snapshot.spans_active, 1u);
  metrics.on_close(id);
}

TEST(TracingMetrics, ErasedLayerForwardsEveryHook) {
  Metrics                metrics = xpp::tracing::metrics().level(Level::Warn);
  xpp::tracing::_::Layer layer   = xpp::tracing::_::Layer::make<Metrics>(metrics);
  EXPECT_TRUE(layer.events());
  EXPECT_TRUE(layer.spans());
  EXPECT_TRUE(layer.runtime());
  EXPECT_FALSE(layer.enabled(Metadata(Level::Info)));
  EXPECT_TRUE(layer.enabled(Metadata(Level::Warn)));

  const SpanId                                    id = 555;
  xpp::Option<xpp::Arc<xpp::tracing::OwnedEvent>> shared;
  layer.event(Event(Metadata(Level::Warn), "layer", Fields(), 0), Context(), shared);
  layer.new_span(SpanData(Context(1, id, 0), "layer", Fields(), xMonoNs()));
  layer.enter(id);
  layer.exit(id);
  layer.close_span(id);
  xTraceRecord record{};
  record.kind = xTraceKind_HttpRequestBegin;
  layer.runtime_record(record);

  const MetricsSnapshot snapshot = metrics.snapshot();
  EXPECT_EQ(snapshot.events[static_cast<size_t>(Level::Warn)], 1u);
  EXPECT_EQ(snapshot.runtime[xTraceKind_HttpRequestBegin], 1u);
  EXPECT_EQ(snapshot.spans_closed, 1u);
  EXPECT_EQ(snapshot.spans_active, 0u);
}

} // namespace
