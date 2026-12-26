/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * metrics.h - Shared numeric counters for events, native tracing records,
 *             and span lifecycles.
 */

#ifndef XPP_TRACING_METRICS_H
#define XPP_TRACING_METRICS_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>

#include <xpp/arc.h>
#include <xpp/tracing/event.h>
#include <xpp/vec.h>

#include <x/base/time.h>
#include <x/base/trace.h>

namespace xpp {
namespace tracing {

constexpr size_t kMetricsDurationBuckets = 32;

/// Snapshot of a Metrics layer. Metrics copies share the same underlying
/// counters; snapshot() returns an independent value.
///
/// \c span_duration is a fixed histogram of closed-span lifetimes in
/// microseconds:
/// - index 0: [0, 1) us
/// - index k (1 <= k <= 30): [2^(k-1), 2^k) us
/// - index 31 (overflow): >= 2^30 us (about 17.9 minutes)
///
/// \c span_total_ns sums complete lifetimes (SpanData.started_ns to close)
/// of closed spans. \c span_active_ns sums entered intervals (enter to exit),
/// including elapsed time of intervals still open at snapshot time. Overlapping
/// or nested re-entries of the same span can therefore make span_active_ns
/// exceed span_total_ns.
struct MetricsSnapshot {
  uint64_t events[5]                              = {};
  uint64_t runtime[xTraceKind_Count]              = {};
  uint64_t spans_started                          = 0;
  uint64_t spans_closed                           = 0;
  uint64_t spans_active                           = 0;
  uint64_t enters                                 = 0;
  uint64_t exits                                  = 0;
  uint64_t migrations                             = 0;
  uint64_t span_total_ns                          = 0;
  uint64_t span_active_ns                         = 0;
  uint64_t span_duration[kMetricsDurationBuckets] = {};
};

namespace _ {

inline size_t metrics_duration_bucket(uint64_t duration_ns) noexcept {
  const uint64_t us = duration_ns / UINT64_C(1000);
  if (us == 0) return 0;
  if (us >= (UINT64_C(1) << 30)) return kMetricsDurationBuckets - 1;
  unsigned bit = 0;
  for (uint64_t value = us; (value >>= 1) != 0; ++bit) {}
  return static_cast<size_t>(bit + 1);
}

inline uint64_t metrics_elapsed(uint64_t now, uint64_t start) noexcept {
  return now > start ? now - start : 0;
}

#if !X_TRACING
inline uint64_t metrics_next_thread_id() noexcept {
  static std::atomic<uint64_t> next{0};
  uint64_t                     value = next.fetch_add(1, std::memory_order_relaxed) + 1;
  while (value == 0)
    value = next.fetch_add(1, std::memory_order_relaxed) + 1;
  return value;
}
#endif

inline uint64_t metrics_thread_id() {
#if X_TRACING
  return xTraceThreadId();
#else
  static thread_local const uint64_t id = metrics_next_thread_id();
  return id;
#endif
}

struct MetricsEntry {
  uint64_t thread_id = 0;
  uint64_t start_ns  = 0;
};

struct MetricsSpanRecord {
  uint64_t               started_ns        = 0;
  uint64_t               last_enter_thread = 0;
  bool                   has_started       = false;
  xpp::Vec<MetricsEntry> entries;
};

class MetricsState {
public:
  MetricsState() {
    for (size_t i = 0; i < 5; ++i)
      m_events[i].store(0, std::memory_order_relaxed);
    for (size_t i = 0; i < static_cast<size_t>(xTraceKind_Count); ++i)
      m_runtime[i].store(0, std::memory_order_relaxed);
  }

  MetricsState(const MetricsState &)            = delete;
  MetricsState &operator=(const MetricsState &) = delete;
  MetricsState(MetricsState &&)                 = delete;
  MetricsState &operator=(MetricsState &&)      = delete;

  void record_event(Level level) noexcept {
    const size_t index = static_cast<size_t>(level);
    if (index < 5) m_events[index].fetch_add(1, std::memory_order_relaxed);
  }

  void record_runtime(xTraceKind kind) noexcept {
    const size_t index = static_cast<size_t>(kind);
    if (index < static_cast<size_t>(xTraceKind_Count))
      m_runtime[index].fetch_add(1, std::memory_order_relaxed);
  }

  void span_new(SpanId id, uint64_t started_ns) {
    if (id == 0) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    try {
      MetricsSpanRecord &record = m_records[id];
      record.started_ns         = started_ns;
      record.has_started        = true;
      ++m_spans_started;
    } catch (const std::bad_alloc &) {}
  }

  void span_enter(SpanId id) {
    if (id == 0) return;
    const uint64_t              thread = metrics_thread_id();
    const uint64_t              now    = xMonoNs();
    std::lock_guard<std::mutex> lock(m_mutex);
    try {
      MetricsSpanRecord &record = m_records[id];
      if (!record.has_started) {
        record.started_ns  = now;
        record.has_started = true;
      }
      MetricsEntry entry;
      entry.thread_id = thread;
      entry.start_ns  = now;
      if (record.entries.try_push(entry).is_err()) return;
      ++m_enters;
      const uint64_t previous_thread = record.last_enter_thread;
      if (previous_thread != 0 && previous_thread != thread) ++m_migrations;
      if (previous_thread != thread) record.last_enter_thread = thread;
    } catch (const std::bad_alloc &) {
      return;
    }
  }

  void span_exit(SpanId id) {
    if (id == 0) return;
    const uint64_t              thread = metrics_thread_id();
    const uint64_t              now    = xMonoNs();
    std::lock_guard<std::mutex> lock(m_mutex);
    auto                        found = m_records.find(id);
    if (found == m_records.end()) return;
    MetricsSpanRecord &record = found->second;
    size_t             index  = record.entries.len();
    while (index != 0 && record.entries[index - 1].thread_id != thread)
      --index;
    if (index == 0) return;
    --index;
    m_span_active_ns += metrics_elapsed(now, record.entries[index].start_ns);
    record.entries.swap_remove(index);
    ++m_exits;
  }

  void span_close(SpanId id) {
    if (id == 0) return;
    const uint64_t              now = xMonoNs();
    std::lock_guard<std::mutex> lock(m_mutex);
    auto                        found = m_records.find(id);
    if (found == m_records.end()) return;
    MetricsSpanRecord &record = found->second;
    ++m_spans_closed;
    for (size_t i = 0; i < record.entries.len(); ++i)
      m_span_active_ns += metrics_elapsed(now, record.entries[i].start_ns);
    if (record.has_started) {
      const uint64_t duration = metrics_elapsed(now, record.started_ns);
      m_span_total_ns += duration;
      ++m_span_duration[metrics_duration_bucket(duration)];
    }
    m_records.erase(found);
  }

  MetricsSnapshot snapshot() const {
    MetricsSnapshot result;
    for (size_t i = 0; i < 5; ++i)
      result.events[i] = m_events[i].load(std::memory_order_relaxed);
    for (size_t i = 0; i < xTraceKind_Count; ++i)
      result.runtime[i] = m_runtime[i].load(std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(m_mutex);
    const uint64_t              now = xMonoNs();
    result.spans_started            = m_spans_started;
    result.spans_closed             = m_spans_closed;
    result.spans_active             = static_cast<uint64_t>(m_records.size());
    result.enters                   = m_enters;
    result.exits                    = m_exits;
    result.migrations               = m_migrations;
    result.span_total_ns            = m_span_total_ns;

    uint64_t active_ns = m_span_active_ns;
    for (const auto &pair : m_records) {
      const MetricsSpanRecord &record = pair.second;
      for (size_t i = 0; i < record.entries.len(); ++i)
        active_ns += metrics_elapsed(now, record.entries[i].start_ns);
    }
    result.span_active_ns = active_ns;
    for (size_t i = 0; i < kMetricsDurationBuckets; ++i)
      result.span_duration[i] = m_span_duration[i];
    return result;
  }

private:
  std::atomic<uint64_t> m_events[5];
  std::atomic<uint64_t> m_runtime[xTraceKind_Count];
  mutable std::mutex    m_mutex;

  uint64_t m_spans_started                          = 0;
  uint64_t m_spans_closed                           = 0;
  uint64_t m_enters                                 = 0;
  uint64_t m_exits                                  = 0;
  uint64_t m_migrations                             = 0;
  uint64_t m_span_total_ns                          = 0;
  uint64_t m_span_active_ns                         = 0;
  uint64_t m_span_duration[kMetricsDurationBuckets] = {};

  std::unordered_map<SpanId, MetricsSpanRecord> m_records;
};

} // namespace _

/// Copyable, thread-safe shared metrics Layer. Copies observe the same
/// counters; level() adjusts only the returned copy.
class Metrics {
public:
  Metrics() : m_state(xpp::Arc<_::MetricsState>::make()), m_level(Level::Trace) {}

  Metrics(const Metrics &) noexcept            = default;
  Metrics &operator=(const Metrics &) noexcept = default;
  Metrics(Metrics &&) noexcept                 = default;
  Metrics &operator=(Metrics &&) noexcept      = default;

  Metrics level(Level minimum) const noexcept {
    Metrics result(*this);
    result.m_level = minimum;
    return result;
  }

  Level level() const noexcept {
    return m_level;
  }

  bool enabled(const Metadata &metadata) const noexcept {
    return metadata.level >= m_level;
  }

  void on_event(const Event &event, const Context &) const noexcept {
    m_state->record_event(event.level());
  }

  void on_new_span(const SpanData &span) const {
    m_state->span_new(span.context.span_id, span.started_ns);
  }

  void on_enter(SpanId id) const {
    m_state->span_enter(id);
  }

  void on_exit(SpanId id) const {
    m_state->span_exit(id);
  }

  void on_close(SpanId id) const {
    m_state->span_close(id);
  }

  void on_runtime(const xTraceRecord &record) const noexcept {
    m_state->record_runtime(record.kind);
  }

  MetricsSnapshot snapshot() const {
    return m_state->snapshot();
  }

private:
  xpp::Arc<_::MetricsState> m_state;
  Level                     m_level;
};

inline Metrics metrics() {
  return Metrics();
}

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_METRICS_H
