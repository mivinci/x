/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * flight_recorder.h - Bounded native history and Perfetto snapshots.
 */

#ifndef XPP_TRACING_FLIGHT_RECORDER_H
#define XPP_TRACING_FLIGHT_RECORDER_H

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <new>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/io/error.h>
#include <xpp/os_string.h>
#include <xpp/panic.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/tracing/field.h>
#include <xpp/tracing/format.h>
#include <xpp/tracing/layer.h>
#include <xpp/tracing/perfetto.h>
#include <xpp/vec.h>

#include <x/base/error.h>
#include <x/base/random.h>
#include <x/base/time.h>
#include <x/base/trace.h>
#include <x/trace/flight_recorder.h>

namespace xpp {
namespace tracing {

using SnapshotInfo = xFlightSnapshotInfo;
using FlightStats  = xFlightStats;

namespace _ {

struct FlightState {
  FlightState() {
    options.capacity_bytes = 16 * 1024 * 1024;
    options.history_ms     = 5000;
    options.sample_rate    = 1.0;
    options.cooldown_ms    = 30000;
    options.max_files      = 8;
  }

  xFlightOptions options{};
  PathBuf        directory;
  // RegistryState owns the opening reference. This additional sink ref
  // lets copies safely query final statistics after the subscriber closes.
  std::atomic<xFlightRecorder> native{nullptr};

  ~FlightState() {
#if X_TRACING
    xTraceRelease(xFlightRecorderContext(native.load(std::memory_order_acquire)));
#endif
  }
};

#if X_TRACING

inline const char *trigger_name(xFlightTrigger trigger) noexcept {
  switch (trigger) {
  case xFlightTrigger_SlowPoll:
    return "slow_poll";
  case xFlightTrigger_SlowRequest:
    return "slow_request";
  case xFlightTrigger_LateTimer:
    return "late_timer";
  default:
    return "manual";
  }
}

inline int write_flight_buffer(FILE *file, FormatBuffer &out) {
  if (out.m_failed) return ENOMEM;
  const size_t size = out.m_data.len();
  if (std::fwrite(out.m_data.data(), 1, size, file) != size) return errno ? errno : EIO;
  out.m_data.clear();
  return 0;
}

// Use the live Perfetto encoder with a reusable buffer. Only the exporter
// walks the frozen blocks, so large files never require a second trace copy.
inline int encode_flight(FILE *file, xFlightSnapshot snapshot) noexcept {
  XPP_TRY {
    const SnapshotInfo info = xFlightSnapshotGetInfo(snapshot);
    FormatBuffer       out(32768);
    out.append_literal("{\"traceEvents\":[");
    uint64_t     written = 0;
    xTraceRecord record;
    const char  *operation;
    size_t       size;
    while (xFlightSnapshotNext(snapshot, &record, &operation, &size)) {
      if (written++) out.append(',');
      perfetto_append_runtime(out, record, Text(operation, size));
      if (out.m_data.len() >= 16384) {
        if (int error = write_flight_buffer(file, out)) return error;
      }
    }
    if (written != info.records) return EIO;
    out.append_literal("],\"flightRecorder\":{\"begin_ns\":");
    out.append_uint(info.begin_ns);
    out.append_literal(",\"end_ns\":");
    out.append_uint(info.end_ns);
    out.append_literal(",\"records\":");
    out.append_uint(info.records);
    out.append_literal(",\"bytes\":");
    out.append_uint(info.bytes);
    out.append_literal(",\"overwritten\":");
    out.append_uint(info.overwritten);
    out.append_literal(",\"dropped\":");
    out.append_uint(info.dropped);
    out.append_literal(",\"sample_rate\":");
    append_float(out, info.sample_rate, true);
    if (const char *service = xFlightSnapshotService(snapshot)) {
      // PID alone can be reused across hosts or after a process restart.
      static const uint64_t instance = [] {
        uint64_t id = 0;
        return xRandomBytes(&id, sizeof(id)) == xErrno_Ok ? id : xMonoNs();
      }();
      out.append_literal(",\"service\":");
      append_json_text(out, Text(service));
      out.append_literal(",\"instance\":\"");
      out.append_hex_uint(instance);
      out.append('-');
      out.append_uint(perfetto_process_id());
      out.append('"');
    }
    out.append_literal(",\"trigger\":");
    append_json_text(out, Text(trigger_name(info.trigger)));
    out.append_literal(",\"trigger_ns\":");
    out.append_uint(info.trigger_ns);
    out.append_literal(",\"subject\":");
    perfetto_append_id(out, info.subject);
    out.append_literal(",\"duration_ns\":");
    out.append_uint(info.duration_ns);
    out.append_literal("}}\n");
    return write_flight_buffer(file, out);
  }
  XPP_CATCH(...) {
    return ENOMEM;
  }
}

inline int flight_path(Path path, Vec<OsChar> &storage) {
  if (path.empty() || path.as_os_str().contains_nul()) return EINVAL;
  if (storage.try_extend_from_slice(path.as_native()).is_err() || storage.try_push(0).is_err())
    return ENOMEM;
  return 0;
}

template <class T> struct FlightCompletion {
  using Result = io::Result<T>;

  static void finish(void *arg, Result result) noexcept {
    auto *pending  = static_cast<PromiseResolver<Result> *>(arg);
    auto  resolver = std::move(*pending);
    delete pending;
    XPP_TRY {
      resolver.resolve(std::move(result));
    }
    XPP_CATCH(...) {}
  }
};

inline void flight_done(void *arg, int error, const SnapshotInfo *info) noexcept {
  using Result = io::Result<SnapshotInfo>;
  FlightCompletion<SnapshotInfo>::finish(arg, error ? Result(xpp::err, io::Error::from_errno(error))
                                                    : Result(xpp::ok, *info));
}

inline void flight_flushed(void *arg, int error) noexcept {
  FlightCompletion<void>::finish(arg, error
                                        ? io::Result<void>(xpp::err, io::Error::from_errno(error))
                                        : io::Result<void>(xpp::ok));
}

#endif // X_TRACING

} // namespace _

/// A copyable handle to one subscriber's rolling native event history.
/// Finish configuration on one thread before sharing or registering.
/// Copies share a single binding, even across multiple runtimes. Once
/// registered, all copies can request snapshots and read counters concurrently.
class FlightRecorder {
public:
  FlightRecorder() : m_state(Arc<_::FlightState>::make()) {}

  FlightRecorder &capacity_bytes(size_t bytes) noexcept {
    configure().options.capacity_bytes = bytes;
    return *this;
  }
  FlightRecorder &history_ms(uint64_t ms) noexcept {
    configure().options.history_ms = ms;
    return *this;
  }
  FlightRecorder &sample(double rate) noexcept {
    configure().options.sample_rate = rate;
    return *this;
  }
  FlightRecorder &on_slow_poll_us(uint64_t us) noexcept {
    configure().options.slow_poll_us = us;
    return *this;
  }
  FlightRecorder &on_slow_request_ms(uint64_t ms) noexcept {
    configure().options.slow_request_ms = ms;
    return *this;
  }
  FlightRecorder &on_late_timer_us(uint64_t us) noexcept {
    configure().options.timer_late_us = us;
    return *this;
  }
  FlightRecorder &post_trigger_ms(uint64_t ms) noexcept {
    configure().options.post_trigger_ms = ms;
    return *this;
  }
  FlightRecorder &cooldown_ms(uint64_t ms) noexcept {
    configure().options.cooldown_ms = ms;
    return *this;
  }
  FlightRecorder &directory(Path path) {
    configure().directory = PathBuf(path);
    return *this;
  }
  FlightRecorder &directory(PathBuf &&path) {
    configure().directory = std::move(path);
    return *this;
  }
  FlightRecorder &max_files(size_t count) noexcept {
    configure().options.max_files = count;
    return *this;
  }
  double sample_rate() const noexcept {
    return m_state->options.sample_rate;
  }

  /// Establish the boundary and copy the path now. The export thread
  /// finishes even if the caller drops the promise. Concurrent snapshots
  /// return EBUSY. Wait with co_await, or .await() at a blocking entry.
  Promise<io::Result<SnapshotInfo>> snapshot(Path path) const {
    using Result = io::Result<SnapshotInfo>;
#if X_TRACING
    auto native = m_state->native.load(std::memory_order_acquire);
    if (!native) return resolve(Result(xpp::err, io::Error::from_xerrno(xErrno_InvalidState)));
    Vec<OsChar> storage;
    if (int error = _::flight_path(path, storage))
      return resolve(Result(xpp::err, io::Error::from_errno(error)));
    auto  pair    = xpp::async<Result>();
    auto *pending = new (std::nothrow) PromiseResolver<Result>(std::move(pair.second));
    if (!pending) {
      pair.second.resolve(Result(xpp::err, io::Error(io::ErrorKind::OutOfMemory)));
    } else {
      const int error = xFlightRecorderSnapshot(native, storage.data(), &_::flight_done, pending);
      if (error) _::flight_done(pending, error, nullptr);
    }
    return std::move(pair.first);
#else
    (void)path;
    return resolve(Result(xpp::err, io::Error::from_xerrno(xErrno_NotSupported)));
#endif
  }

  Promise<io::Result<SnapshotInfo>> snapshot(PathBuf &&path) const {
    return snapshot(path.as_path());
  }

  FlightStats counters() const noexcept {
#if X_TRACING
    return xFlightRecorderGetStats(m_state->native.load(std::memory_order_acquire));
#else
    return FlightStats{};
#endif
  }

  Stats stats() const noexcept {
    const FlightStats counts = counters();
    Stats             result;
    result.accepted = counts.recorded;
    result.dropped  = counts.dropped;
    result.errors   = counts.errors;
    return result;
  }

  /// Wait for an already admitted snapshot. A dropped wait leaves it running.
  Promise<io::Result<void>> flush() const {
    return barrier(false);
  }

  /// Stop recording, end any post-trigger window and wait for publication.
  Promise<io::Result<void>> close() const {
    return barrier(true);
  }

private:
  friend struct _::RecorderBinding<FlightRecorder>;

  _::Barrier barrier(bool close) const {
#if X_TRACING
    auto native = m_state->native.load(std::memory_order_acquire);
    if (!native) return _::ready_error(io::ErrorKind::InvalidInput);
    auto  pair    = xpp::async<io::Result<void>>();
    auto *pending = new (std::nothrow) PromiseResolver<io::Result<void>>(std::move(pair.second));
    if (!pending)
      pair.second.resolve(io::Result<void>(xpp::err, io::Error(io::ErrorKind::OutOfMemory)));
    else
      xFlightRecorderFlush(native, close, &_::flight_flushed, pending);
    return std::move(pair.first);
#else
    (void)close;
    return resolve(io::Result<void>(xpp::err, io::Error::from_xerrno(xErrno_NotSupported)));
#endif
  }

  _::FlightState &configure() noexcept {
    XPP_ASSERT(!m_state->native.load(std::memory_order_acquire),
               "configure the flight recorder before registration");
    return *m_state;
  }

  Arc<_::FlightState> m_state;
};

inline FlightRecorder flight_recorder() {
  return FlightRecorder();
}

namespace _ {

template <> struct RecorderBinding<FlightRecorder> {
  static int bind(void *object, size_t shards, double sample, xTraceContext downstream,
                  const char *service, xFlightRecorder *out) {
#if X_TRACING
    auto &state  = *static_cast<FlightRecorder *>(object)->m_state;
    auto &native = state.native;
    if (native.load(std::memory_order_acquire)) return EBUSY;

    xFlightOptions options = state.options;
    options.shards         = shards;
    options.sample_rate    = sample;
    options.encode         = &encode_flight;
    Vec<OsChar> directory;
    if (!state.directory.empty()) {
      if (int error = flight_path(state.directory.as_path(), directory)) return error;
      options.directory = directory.data();
    }

    xFlightRecorder created = nullptr;
    int             error   = xFlightRecorderOpenNamed(&options, downstream, service, &created);
    if (error) return error;
    xTraceRetain(xFlightRecorderContext(created));
    xFlightRecorder expected = nullptr;
    if (!native.compare_exchange_strong(expected, created, std::memory_order_release,
                                        std::memory_order_relaxed)) {
      xTraceRelease(xFlightRecorderContext(created));
      xFlightRecorderDestroy(created);
      return EBUSY;
    }
    *out = created;
    return 0;
#else
    (void)object;
    (void)shards;
    (void)sample;
    (void)downstream;
    (void)service;
    (void)out;
    return EINVAL;
#endif
  }

  static constexpr RecorderHook hook = &bind;
};

} // namespace _

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_FLIGHT_RECORDER_H
