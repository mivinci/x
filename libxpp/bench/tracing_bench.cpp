/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>

#include <benchmark/benchmark.h>
#include <xpp/promise/core.h>
#include <xpp/runtime.h>
#include <xpp/tracing.h>
#include <xpp/tracing/instrument.h>

namespace {

struct Counts {
  std::atomic<uint64_t> filters{0};
  std::atomic<uint64_t> events{0};
};

uint64_t dropped_count(const xpp::tracing::Subscriber &subscriber) {
  const xpp::tracing::Stats stats = subscriber.stats();
  return stats.dropped + stats.runtime_dropped;
}

struct CountLayer {
  CountLayer(Counts *counts_, bool match_) : counts(counts_), match(match_) {}
  Counts *counts;
  bool    match;

  bool enabled(const xpp::tracing::Metadata &metadata) noexcept {
    counts->filters.fetch_add(1, std::memory_order_relaxed);
    return match && metadata.level >= xpp::tracing::Level::Info;
  }

  void on_event(const xpp::tracing::Event &, const xpp::tracing::Context &) noexcept {
    counts->events.fetch_add(1, std::memory_order_relaxed);
  }
};

struct Layers {
  Counts counts[129];
};

void BM_CachedEvent(benchmark::State &state) {
  const size_t layers = static_cast<size_t>(state.range(0));
  const size_t hits   = static_cast<size_t>(state.range(1));
  Layers       layers_state{};
  auto         registry = xpp::tracing::registry();
  for (size_t index = 0; index < layers; ++index)
    registry.emplace<CountLayer>(&layers_state.counts[index], index < hits);
  auto built = registry.build();
  if (built.is_err()) {
    state.SkipWithError(built.unwrap_err().message());
    return;
  }
  auto                           subscriber = std::move(built).unwrap();
  const xpp::tracing::Metadata   accepted(xpp::tracing::Level::Info, "bench.cached.accepted");
  const xpp::tracing::Metadata   rejected(xpp::tracing::Level::Trace, "bench.cached.rejected");
  xpp::tracing::_::CallsiteCache accepted_cache;
  xpp::tracing::_::CallsiteCache rejected_cache;
  // Each callsite evaluates every participating Layer's static filter once
  // while warming; repeated hits take the cached route.
  if (subscriber.enabled(accepted, accepted_cache) != (hits != 0) ||
      subscriber.enabled(accepted, accepted_cache) != (hits != 0) ||
      subscriber.enabled(rejected, rejected_cache) ||
      subscriber.enabled(rejected, rejected_cache)) {
    state.SkipWithError("callsite cache warmup returned wrong routes");
    return;
  }
  for (auto _ : state) {
    if (hits == 0) {
      const bool enabled = subscriber.enabled(rejected, rejected_cache);
      int        route   = enabled ? 1 : 0;
      benchmark::DoNotOptimize(route);
      if (enabled) {
        state.SkipWithError("rejected route changed");
        break;
      }
    } else {
      const xpp::tracing::Event event(accepted, "event", xpp::tracing::Fields(), 0);
      subscriber.event(event, xpp::tracing::Context(), accepted_cache);
      benchmark::DoNotOptimize(subscriber);
    }
  }
  if (!subscriber || (layers != 0 && subscriber.id() == 0)) {
    state.SkipWithError("not using the benchmark's subscriber");
    return;
  }
  const xpp::io::Result<void> flushed = subscriber.flush().await();
  if (flushed.is_err()) {
    state.SkipWithError("flush failed");
    return;
  }
  uint64_t collected = 0;
  for (size_t index = 0; index < layers; ++index) {
    const Counts  &counts   = layers_state.counts[index];
    const uint64_t filters  = counts.filters.load(std::memory_order_relaxed);
    const uint64_t events   = counts.events.load(std::memory_order_relaxed);
    const uint64_t expected = static_cast<uint64_t>(state.iterations()) * (index < hits ? 1 : 0);
    if (filters != 2 || events != expected)
      state.SkipWithError("hot event route lost layers or reran static filtering");
    collected += events;
  }
  const uint64_t dropped      = dropped_count(subscriber);
  state.counters["collected"] = static_cast<double>(collected);
  state.counters["dropped"]   = static_cast<double>(dropped);
  if (collected != static_cast<uint64_t>(state.iterations()) * hits)
    state.SkipWithError("collected events did not match the timed route");
  if (dropped != 0) state.SkipWithError("benchmark subscriber dropped events");
}
BENCHMARK(BM_CachedEvent)
  ->Args({1, 0})
  ->Args({64, 0})
  ->Args({129, 0})
  ->Args({1, 1})
  ->Args({64, 64})
  ->Args({65, 65})
  ->Args({129, 129})
  ->Args({129, 64})
  ->ArgNames({"layers", "matching"})
  ->UseRealTime();

struct SpanCounts {
  std::atomic<uint64_t> spans{0};
  std::atomic<uint64_t> enters{0};
  std::atomic<uint64_t> exits{0};
  std::atomic<uint64_t> closed{0};
};

struct SpanLayer {
  explicit SpanLayer(SpanCounts *counts_) : counts(counts_) {}
  SpanCounts *counts;
  void        on_new_span(const xpp::tracing::SpanData &) noexcept {
    counts->spans.fetch_add(1, std::memory_order_relaxed);
  }
  void on_enter(xpp::tracing::SpanId) noexcept {
    counts->enters.fetch_add(1, std::memory_order_relaxed);
  }
  void on_exit(xpp::tracing::SpanId) noexcept {
    counts->exits.fetch_add(1, std::memory_order_relaxed);
  }
  void on_close(xpp::tracing::SpanId) noexcept {
    counts->closed.fetch_add(1, std::memory_order_relaxed);
  }
};

void BM_Promise(benchmark::State &state) {
  SpanCounts counts{};
  auto       registry = xpp::tracing::registry();
  registry.emplace<SpanLayer>(&counts);
  auto built = registry.build();
  if (built.is_err()) {
    state.SkipWithError(built.unwrap_err().message());
    return;
  }
  auto           subscriber = std::move(built).unwrap();
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           span =
    xpp::tracing::in_scope(subscriber, [] { return xpp::tracing::span("bench.promise"); });
  for (auto _ : state) {
    int result = xpp::resolve(42).instrument(span).await();
    benchmark::DoNotOptimize(result);
  }
  span                                = xpp::tracing::Span();
  const xpp::io::Result<void> flushed = subscriber.flush().await();
  if (flushed.is_err()) {
    state.SkipWithError("flush failed");
    return;
  }
#if X_TRACING
  const uint64_t iterations = static_cast<uint64_t>(state.iterations());
  if (counts.spans.load(std::memory_order_relaxed) != 1 ||
      counts.closed.load(std::memory_order_relaxed) != 1 ||
      counts.enters.load(std::memory_order_relaxed) != 2 * iterations ||
      counts.exits.load(std::memory_order_relaxed) != 2 * iterations)
    state.SkipWithError("promise instrumentation did not pair poll and destruction activations");
#endif
  const uint64_t collected =
    counts.spans.load(std::memory_order_relaxed) + counts.closed.load(std::memory_order_relaxed) +
    counts.enters.load(std::memory_order_relaxed) + counts.exits.load(std::memory_order_relaxed);
  const uint64_t dropped      = dropped_count(subscriber);
  state.counters["collected"] = static_cast<double>(collected);
  state.counters["dropped"]   = static_cast<double>(dropped);
#if X_TRACING
  if (collected != 2 + 2 * static_cast<uint64_t>(state.iterations()) * 2)
    state.SkipWithError("collected span lifecycle did not match the timed route");
  if (dropped != 0) state.SkipWithError("benchmark subscriber dropped span events");
#else
  if (collected != 0 || dropped != 0)
    state.SkipWithError("tracing disabled but span benchmark collected records");
#endif
}
BENCHMARK(BM_Promise)->UseRealTime();

struct RuntimeLayer {
  explicit RuntimeLayer(std::atomic<uint64_t> *records_) : records(records_) {}
  std::atomic<uint64_t> *records;
#if X_TRACING
  void on_runtime(const xTraceRecord &) noexcept {
    records->fetch_add(1, std::memory_order_relaxed);
  }
#else
  void on_event(const xpp::tracing::Event &, const xpp::tracing::Context &) noexcept {
    records->fetch_add(1, std::memory_order_relaxed);
  }
#endif
};

enum class RuntimeMode {
  NoSubscriber,
  Sampled,
  Full,
};

void BM_Runtime(benchmark::State &state, RuntimeMode mode) {
  std::atomic<uint64_t>    records{0};
  xpp::tracing::Subscriber subscriber;
  if (mode != RuntimeMode::NoSubscriber) {
    auto registry = xpp::tracing::registry();
    registry.emplace<RuntimeLayer>(&records).runtime_buffer(1, 1024);
    if (mode == RuntimeMode::Sampled) registry.sample(0.5);
    auto built = registry.build();
    if (built.is_err()) {
      state.SkipWithError(built.unwrap_err().message());
      return;
    }
    subscriber = std::move(built).unwrap();
  }
  auto built = xpp::Runtime::builder().subscriber(subscriber).build();
  if (!built) {
    state.SkipWithError(xpp::runtime_error_message(built.unwrap_err()));
    return;
  }
  auto &runtime = *built;
  runtime.block_on([] { return 42; });
  for (auto _ : state) {
    int result = runtime.block_on([] { return 42; });
    benchmark::DoNotOptimize(result);
  }
  if (subscriber) {
    const xpp::io::Result<void> flushed = subscriber.flush().await();
    if (flushed.is_err()) {
      state.SkipWithError("flush failed");
      return;
    }
  }
  const uint64_t collected    = records.load(std::memory_order_relaxed);
  const uint64_t dropped      = subscriber ? dropped_count(subscriber) : 0;
  const uint64_t total        = collected + dropped;
  state.counters["collected"] = static_cast<double>(collected);
  state.counters["dropped"]   = static_cast<double>(dropped);
#if X_TRACING
  const uint64_t tasks = static_cast<uint64_t>(state.iterations()) + 1;
  if (mode == RuntimeMode::NoSubscriber) {
    if (total != 0) state.SkipWithError("runtime without a subscriber emitted native records");
  } else if (mode == RuntimeMode::Full) {
    if (total != 6 * tasks) state.SkipWithError("full runtime trace did not capture every record");
  } else {
    if (total % 6 != 0 || total > 6 * tasks)
      state.SkipWithError("sampled runtime trace captured partial or extra records");
  }
#else
  if (total != 0) state.SkipWithError("tracing disabled but runtime benchmark collected records");
#endif
}
BENCHMARK_CAPTURE(BM_Runtime, NoSubscriber, RuntimeMode::NoSubscriber)->UseRealTime();
BENCHMARK_CAPTURE(BM_Runtime, Sampled, RuntimeMode::Sampled)->UseRealTime();
BENCHMARK_CAPTURE(BM_Runtime, Full, RuntimeMode::Full)->UseRealTime();

} // namespace
