/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

#include <benchmark/benchmark.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/sys/internal.h>
#include <xpp/tracing.h>

#include <x/base/thread.h>
#include <x/base/time.h>
#include <x/base/trace.h>

namespace {

namespace tr = xpp::tracing;

tr::Subscriber subscriber_for(benchmark::State &state, double rate) {
  if (rate < 0) return tr::Subscriber();
  auto result = tr::registry().with(tr::flight_recorder().sample(rate)).build();
  if (!result) {
    state.SkipWithError(result.unwrap_err().message());
    return tr::Subscriber();
  }
  return std::move(result).unwrap();
}

void report(benchmark::State &state, const tr::Subscriber &subscriber, tr::Stats before,
            int64_t items) {
  const auto stats = subscriber.stats();
  state.SetItemsProcessed(state.iterations() * items);
  state.counters["recorded"] = static_cast<double>(stats.accepted - before.accepted);
  state.counters["dropped"]  = static_cast<double>(stats.dropped - before.dropped);
  if (stats.dropped != before.dropped)
    state.SkipWithError("lost native records without a concurrent snapshot");
}

#if X_TRACING
// Vary the subject so sampling covers independent operations.
void BM_FlightRecorderHotPath(benchmark::State &state, double rate) {
  const auto subscriber = subscriber_for(state, rate);
  if (rate >= 0 && !subscriber) return;
  const xTraceContext context = subscriber.native_context();
  constexpr uint64_t  kEvents = 4096;
  for (uint64_t i = 1; i <= kEvents; ++i)
    xTraceRecordAt(context, xTraceKind_TaskSubmit, i, 0);
  const auto before = subscriber.stats();
  for (auto _ : state) {
    for (uint64_t i = 1; i <= kEvents; ++i)
      xTraceRecordAt(context, xTraceKind_TaskSubmit, i, 0);
  }
  report(state, subscriber, before, kEvents);
}
BENCHMARK_CAPTURE(BM_FlightRecorderHotPath, NoRecorder, -1.0)->UseRealTime();
BENCHMARK_CAPTURE(BM_FlightRecorderHotPath, Sampled1, 0.01)->UseRealTime();
BENCHMARK_CAPTURE(BM_FlightRecorderHotPath, Full, 1.0)->UseRealTime();

// All writers share a recorder. This catches cache-line contention between
// neighboring shards, which independent per-thread recorders would hide.
struct Burst {
  static constexpr int64_t kEvents = 2000000;

  xTraceContext     context{};
  std::atomic<int>  ready{0};
  std::atomic<bool> go{false};

  static void *write(void *arg) {
    auto &burst = *static_cast<Burst *>(arg);
    auto  ctx   = burst.context;
    ctx.task_id = xTraceNextId();
    for (int i = 0; i < 50000; ++i)
      xTraceRecordAt(ctx, xTraceKind_TaskPollBegin, ctx.task_id, 0);
    burst.ready.fetch_add(1, std::memory_order_release);
    while (!burst.go.load(std::memory_order_acquire))
      xpp::sys::_::yield_thread();
    for (int64_t i = 0; i < kEvents; ++i)
      xTraceRecordAt(ctx, xTraceKind_TaskPollBegin, ctx.task_id, 0);
    return nullptr;
  }
};

void BM_FlightRecorderParallel(benchmark::State &state) {
  const auto subscriber = subscriber_for(state, 1.0);
  if (!subscriber) return;
  const int     writers = static_cast<int>(state.range(0));
  const int64_t items   = writers * Burst::kEvents;
  for (auto _ : state) {
    Burst burst;
    burst.context = subscriber.native_context();
    xThread threads[8];
    int     started = 0;
    while (started < writers && !xThreadCreate(&threads[started], &Burst::write, &burst))
      ++started;
    while (burst.ready.load(std::memory_order_acquire) != started)
      xpp::sys::_::yield_thread();
    const auto     before = subscriber.stats();
    const uint64_t start  = xMonoNs();
    burst.go.store(true, std::memory_order_release);
    for (int i = 0; i < started; ++i)
      xThreadJoin(threads[i]);
    state.SetIterationTime(static_cast<double>(xMonoNs() - start) * 1e-9);
    if (started != writers ||
        subscriber.stats().accepted - before.accepted != static_cast<uint64_t>(items)) {
      state.SkipWithError("incomplete parallel record batch");
      return;
    }
  }
  state.SetItemsProcessed(state.iterations() * items);
}
BENCHMARK(BM_FlightRecorderParallel)->Arg(1)->Arg(4)->Arg(8)->Iterations(1)->UseManualTime();
#endif

uint64_t compute(uint64_t value) {
  for (int i = 0; i < 64; ++i) {
    value ^= value << 13;
    value ^= value >> 7;
    value ^= value << 17;
  }
  return value;
}

// One external producer, four workers, a rolling window of 64 FIFO joins.
// Measure process CPU as well as wall time, including all runtime workers.
void BM_FlightRecorderRuntime(benchmark::State &state, double rate) {
  const auto subscriber = subscriber_for(state, rate);
  if (rate >= 0 && !subscriber) return;
  auto built = xpp::Runtime::builder().workers(4).subscriber(subscriber).build();
  if (!built) {
    state.SkipWithError(xpp::runtime_error_message(built.unwrap_err()));
    return;
  }
  auto &runtime = *built;

  constexpr size_t       kTasks  = 4096;
  constexpr size_t       kWindow = 64;
  xpp::Promise<uint64_t> pending[kWindow];
  auto                   batch = [&] {
    uint64_t sum = 0;
    for (size_t i = 0; i < kTasks; ++i) {
      auto &slot = pending[i % kWindow];
      if (i >= kWindow) sum += slot.await();
      slot = runtime.spawn(compute, static_cast<uint64_t>(i + 1)).join();
    }
    for (auto &slot : pending)
      sum += slot.await();
    return sum;
  };

  uint64_t expected = 0;
  for (size_t i = 1; i <= kTasks; ++i)
    expected += compute(i);
  if (batch() != expected) {
    state.SkipWithError("wrong warmup checksum");
    return;
  }
  const auto before = subscriber.stats();
  for (auto _ : state) {
    if (batch() != expected) {
      state.SkipWithError("wrong task checksum");
      return;
    }
  }
  report(state, subscriber, before, kTasks);
}

BENCHMARK_CAPTURE(BM_FlightRecorderRuntime, NoRecorder, -1.0)
  ->MeasureProcessCPUTime()
  ->UseRealTime();
#if X_TRACING
BENCHMARK_CAPTURE(BM_FlightRecorderRuntime, Sampled1, 0.01)->MeasureProcessCPUTime()->UseRealTime();
BENCHMARK_CAPTURE(BM_FlightRecorderRuntime, Full, 1.0)->MeasureProcessCPUTime()->UseRealTime();
#endif

} // namespace
