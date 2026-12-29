/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_LAYER_H
#define XPP_TRACING_LAYER_H

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/promise/allocator.h>
#include <xpp/tracing/event.h>

#include <x/base/trace.h>
#include <x/trace/flight_recorder.h>

namespace xpp {
namespace tracing {

struct Stats {
  uint64_t accepted        = 0;
  uint64_t dropped         = 0;
  uint64_t errors          = 0;
  uint64_t callback_errors = 0;
  uint64_t runtime_dropped = 0;
  size_t   pending_records = 0;
  size_t   pending_bytes   = 0;
};

inline Stats &operator+=(Stats &left, const Stats &right) noexcept {
  left.accepted += right.accepted;
  left.dropped += right.dropped;
  left.errors += right.errors;
  left.callback_errors += right.callback_errors;
  left.runtime_dropped += right.runtime_dropped;
  left.pending_records += right.pending_records;
  left.pending_bytes += right.pending_bytes;
  return left;
}

namespace _ {

using Barrier = Promise<io::Result<void>>;

using EnabledHook = bool (*)(void *, const Metadata &);
using AcceptsHook = bool (*)(void *, const Event &, const Context &);
using EventHook   = void (*)(void *, const Event &, const Context &);
using OwnedHook   = void (*)(void *, const Arc<OwnedEvent> &);
using SpanHook    = void (*)(void *, const SpanData &);
using RecordHook  = void (*)(void *, SpanId, Fields, uint64_t);
using IdHook      = void (*)(void *, SpanId);
using RuntimeHook = void (*)(void *, const xTraceRecord &);
using OpenHook    = io::Result<void> (*)(void *);
using SampleHook  = double (*)(void *);
using StatsHook   = Stats (*)(void *);
using BarrierHook = Barrier (*)(void *);
using ReleaseHook = void (*)(void *);

// A recorder consumes records at the native sink, before the lossy delivery
// queue. The hook is supplied only by the built-in FlightRecorder.
using RecorderHook = int (*)(void *, size_t, double, xTraceContext, const char *,
                             xFlightRecorder *);
template <class T> struct RecorderBinding {
  static constexpr RecorderHook hook = nullptr;
};

class ActiveLayer {
public:
  explicit ActiveLayer(const void *identity) noexcept
      : m_identity(identity), m_previous(nullptr), m_active(false) {
    for (ActiveLayer *current = head(); current; current = current->m_previous) {
      if (current->m_identity == identity) return;
    }
    m_previous = head();
    m_active   = true;
    head()     = this;
  }

  ~ActiveLayer() noexcept {
    if (m_active) head() = m_previous;
  }

  explicit operator bool() const noexcept {
    return m_active;
  }

  static bool in_callback() noexcept {
    return head() != nullptr;
  }

  ActiveLayer(const ActiveLayer &)            = delete;
  ActiveLayer &operator=(const ActiveLayer &) = delete;

private:
  static ActiveLayer *&head() noexcept {
    static thread_local ActiveLayer *current = nullptr;
    return current;
  }

  const void  *m_identity;
  ActiveLayer *m_previous;
  bool         m_active;
};

inline Barrier ready_ok() {
  return xpp::resolve(io::Result<void>(xpp::ok));
}

inline Barrier ready_error(io::ErrorKind kind) {
  return xpp::resolve(io::Result<void>(xpp::err, io::Error(kind)));
}

template <class L> struct LayerOps {
  static bool enabled(void *object, const Metadata &metadata) {
    return static_cast<L *>(object)->enabled(metadata);
  }
  static bool accepts(void *object, const Event &event, const Context &context) {
    return static_cast<L *>(object)->accepts(event, context);
  }
  static void event(void *object, const Event &event, const Context &context) {
    static_cast<L *>(object)->on_event(event, context);
  }
  static void owned(void *object, const Arc<OwnedEvent> &event) {
    static_cast<L *>(object)->on_owned_event(event);
  }
  static void new_span(void *object, const SpanData &span) {
    static_cast<L *>(object)->on_new_span(span);
  }
  template <class Target>
  static auto update(Target *target, SpanId id, Fields fields, uint64_t revision,
                     int) -> decltype(target->on_record(id, fields, revision), void()) {
    target->on_record(id, fields, revision);
  }
  static void update(L *target, SpanId id, Fields fields, uint64_t, long) {
    target->on_record(id, fields);
  }
  static void record(void *object, SpanId id, Fields fields, uint64_t revision) {
    update(static_cast<L *>(object), id, fields, revision, 0);
  }
  static void enter(void *object, SpanId id) {
    static_cast<L *>(object)->on_enter(id);
  }
  static void exit(void *object, SpanId id) {
    static_cast<L *>(object)->on_exit(id);
  }
  static void close_span(void *object, SpanId id) {
    static_cast<L *>(object)->on_close(id);
  }
  static void runtime(void *object, const xTraceRecord &record) {
    static_cast<L *>(object)->on_runtime(record);
  }
  static io::Result<void> open(void *object) {
    return static_cast<L *>(object)->open();
  }
  static double sample(void *object) {
    return static_cast<L *>(object)->sample_rate();
  }
  static Stats stats(void *object) {
    return static_cast<L *>(object)->stats();
  }
  static Barrier flush_async(void *object) {
    return static_cast<L *>(object)->flush();
  }
  static Barrier flush_sync(void *object) {
    static_cast<L *>(object)->flush();
    return xpp::resolve(io::Result<void>(xpp::ok));
  }
  static Barrier close_async(void *object) {
    return static_cast<L *>(object)->close();
  }
  static Barrier close_sync(void *object) {
    static_cast<L *>(object)->close();
    return xpp::resolve(io::Result<void>(xpp::ok));
  }
  static void release(void *object) {
    xpp::Own<L, xpp::_::PromiseNodeAllocator> owner(static_cast<L *>(object));
  }
};

template <class L>
inline constexpr auto enable_hook(int) ->
  typename std::enable_if<
    std::is_same<decltype(std::declval<L &>().enabled(std::declval<const Metadata &>())),
                 bool>::value,
    EnabledHook>::type {
  return &LayerOps<L>::enabled;
}
template <class L> inline constexpr EnabledHook enable_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto accepts_hook(int) ->
  typename std::enable_if<
    std::is_same<decltype(std::declval<L &>().accepts(std::declval<const Event &>(),
                                                      std::declval<const Context &>())),
                 bool>::value,
    AcceptsHook>::type {
  return &LayerOps<L>::accepts;
}
template <class L> inline constexpr AcceptsHook accepts_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto event_hook(int) ->
  typename std::enable_if<
    std::is_same<decltype(std::declval<L &>().on_event(std::declval<const Event &>(),
                                                       std::declval<const Context &>())),
                 void>::value,
    EventHook>::type {
  return &LayerOps<L>::event;
}
template <class L> inline constexpr EventHook event_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto owned_hook(int) ->
  typename std::enable_if<std::is_same<decltype(std::declval<L &>().on_owned_event(
                                         std::declval<const Arc<OwnedEvent> &>())),
                                       void>::value,
                          OwnedHook>::type {
  return &LayerOps<L>::owned;
}
template <class L> inline constexpr OwnedHook owned_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto span_hook(int) ->
  typename std::enable_if<
    std::is_same<decltype(std::declval<L &>().on_new_span(std::declval<const SpanData &>())),
                 void>::value,
    SpanHook>::type {
  return &LayerOps<L>::new_span;
}
template <class L> inline constexpr SpanHook span_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto record_hook(int) ->
  typename std::enable_if<std::is_same<decltype(std::declval<L &>().on_record(
                                         std::declval<SpanId &>(), std::declval<Fields &>())),
                                       void>::value,
                          RecordHook>::type {
  return &LayerOps<L>::record;
}
template <class L> inline constexpr RecordHook record_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto enter_hook(int) ->
  typename std::enable_if<
    std::is_same<decltype(std::declval<L &>().on_enter(std::declval<SpanId &>())), void>::value,
    IdHook>::type {
  return &LayerOps<L>::enter;
}
template <class L> inline constexpr IdHook enter_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto exit_hook(int) ->
  typename std::enable_if<
    std::is_same<decltype(std::declval<L &>().on_exit(std::declval<SpanId &>())), void>::value,
    IdHook>::type {
  return &LayerOps<L>::exit;
}
template <class L> inline constexpr IdHook exit_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto close_hook(int) ->
  typename std::enable_if<
    std::is_same<decltype(std::declval<L &>().on_close(std::declval<SpanId &>())), void>::value,
    IdHook>::type {
  return &LayerOps<L>::close_span;
}
template <class L> inline constexpr IdHook close_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto runtime_hook(int) ->
  typename std::enable_if<
    std::is_same<decltype(std::declval<L &>().on_runtime(std::declval<const xTraceRecord &>())),
                 void>::value,
    RuntimeHook>::type {
  return &LayerOps<L>::runtime;
}
template <class L> inline constexpr RuntimeHook runtime_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto open_hook(int) ->
  typename std::enable_if<
    std::is_same<decltype(std::declval<L &>().open()), io::Result<void>>::value, OpenHook>::type {
  return &LayerOps<L>::open;
}
template <class L> inline constexpr OpenHook open_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto sample_hook(int) ->
  typename std::enable_if<std::is_same<decltype(std::declval<L &>().sample_rate()), double>::value,
                          SampleHook>::type {
  return &LayerOps<L>::sample;
}
template <class L> inline constexpr SampleHook sample_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto stats_hook(int) ->
  typename std::enable_if<std::is_same<decltype(std::declval<L &>().stats()), Stats>::value,
                          StatsHook>::type {
  return &LayerOps<L>::stats;
}
template <class L> inline constexpr StatsHook stats_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto flush_hook(int) ->
  typename std::enable_if<std::is_same<decltype(std::declval<L &>().flush()), Barrier>::value,
                          BarrierHook>::type {
  return &LayerOps<L>::flush_async;
}
template <class L>
inline constexpr auto flush_hook(long) ->
  typename std::enable_if<std::is_same<decltype(std::declval<L &>().flush()), void>::value,
                          BarrierHook>::type {
  return &LayerOps<L>::flush_sync;
}
template <class L> inline constexpr BarrierHook flush_hook(...) {
  return nullptr;
}

template <class L>
inline constexpr auto close_barrier_hook(int) ->
  typename std::enable_if<std::is_same<decltype(std::declval<L &>().close()), Barrier>::value,
                          BarrierHook>::type {
  return &LayerOps<L>::close_async;
}
template <class L>
inline constexpr auto close_barrier_hook(long) ->
  typename std::enable_if<std::is_same<decltype(std::declval<L &>().close()), void>::value,
                          BarrierHook>::type {
  return &LayerOps<L>::close_sync;
}
template <class L> inline constexpr BarrierHook close_barrier_hook(...) {
  return nullptr;
}

template <class L> inline constexpr bool has_consumer() {
  return event_hook<L>(0) != nullptr || owned_hook<L>(0) != nullptr || span_hook<L>(0) != nullptr ||
         record_hook<L>(0) != nullptr || enter_hook<L>(0) != nullptr ||
         exit_hook<L>(0) != nullptr || close_hook<L>(0) != nullptr ||
         runtime_hook<L>(0) != nullptr || RecorderBinding<L>::hook != nullptr;
}

struct Table {
  bool        events;
  bool        spans;
  bool        runtime;
  EnabledHook enabled;
  AcceptsHook accepts;
  EventHook   event;
  OwnedHook   owned;
  SpanHook    new_span;
  RecordHook  record;
  IdHook      enter;
  IdHook      exit;
  IdHook      close_span;
  RuntimeHook runtime_record;
  RecorderHook recorder;
  OpenHook    open;
  SampleHook  sample;
  StatsHook   stats;
  BarrierHook flush;
  BarrierHook close_barrier;
  ReleaseHook release;
};

template <class L> inline const Table *table() noexcept {
  static const Table value = {
    event_hook<L>(0) != nullptr || owned_hook<L>(0) != nullptr,
    span_hook<L>(0) != nullptr || record_hook<L>(0) != nullptr || enter_hook<L>(0) != nullptr ||
      exit_hook<L>(0) != nullptr || close_hook<L>(0) != nullptr,
    runtime_hook<L>(0) != nullptr,
    enable_hook<L>(0),
    accepts_hook<L>(0),
    event_hook<L>(0),
    owned_hook<L>(0),
    span_hook<L>(0),
    record_hook<L>(0),
    enter_hook<L>(0),
    exit_hook<L>(0),
    close_hook<L>(0),
    runtime_hook<L>(0),
    RecorderBinding<L>::hook,
    open_hook<L>(0),
    sample_hook<L>(0),
    stats_hook<L>(0),
    flush_hook<L>(0),
    close_barrier_hook<L>(0),
    &LayerOps<L>::release,
  };
  return &value;
}

class Layer {
public:
  Layer() noexcept
      : m_table(nullptr), m_object(nullptr), m_sample_rate(1.0), m_callback_errors(0) {}

  ~Layer() noexcept {
    reset();
  }

  Layer(Layer &&other) noexcept
      : m_table(other.m_table), m_object(other.m_object), m_sample_rate(other.m_sample_rate),
        m_callback_errors(other.m_callback_errors.load(std::memory_order_relaxed)) {
    other.m_table       = nullptr;
    other.m_object      = nullptr;
    other.m_sample_rate = 1.0;
    other.m_callback_errors.store(0, std::memory_order_relaxed);
  }

  Layer &operator=(Layer &&other) noexcept {
    if (this != &other) {
      reset();
      m_table       = other.m_table;
      m_object      = other.m_object;
      m_sample_rate = other.m_sample_rate;
      m_callback_errors.store(other.m_callback_errors.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
      other.m_table       = nullptr;
      other.m_object      = nullptr;
      other.m_sample_rate = 1.0;
      other.m_callback_errors.store(0, std::memory_order_relaxed);
    }
    return *this;
  }

  Layer(const Layer &)            = delete;
  Layer &operator=(const Layer &) = delete;

  template <class L, class... Args> static Layer make(Args &&...args) {
    typedef typename std::decay<L>::type Target;
    static_assert(has_consumer<Target>(),
                  "tracing layer requires a valid event, span lifecycle, or runtime callback");

    const Table *ops    = table<Target>();
    Target      *object = xpp::_::promise::allocate<Target>(nullptr, std::forward<Args>(args)...);
    Layer        result;
    result.m_table  = ops;
    result.m_object = object;
    return result;
  }

  explicit operator bool() const noexcept {
    return m_table != nullptr;
  }

  void *identity() const noexcept {
    return m_object;
  }

  bool events() const noexcept {
    return m_table && m_table->events;
  }

  bool spans() const noexcept {
    return m_table && m_table->spans;
  }

  bool runtime() const noexcept {
    return m_table && m_table->runtime;
  }

  RecorderHook recorder() const noexcept {
    return m_table ? m_table->recorder : nullptr;
  }

  bool enabled(const Metadata &metadata) noexcept {
    if (!m_table || !m_table->enabled) return true;
    ActiveLayer guard(m_object);
    if (!guard) return false;
    XPP_TRY {
      return m_table->enabled(m_object, metadata);
    }
    XPP_CATCH(...) {
      callback_error();
      return false;
    }
  }

  void event(const Event &event, const Context &context, Option<Arc<OwnedEvent>> &shared) noexcept {
    if (!m_table || (!m_table->event && !m_table->owned)) return;

    ActiveLayer guard(m_object);
    if (!guard) return;

    XPP_TRY {
      if (m_table->accepts && !m_table->accepts(m_object, event, context)) return;
      if (m_table->event) {
        m_table->event(m_object, event, context);
        return;
      }
      if (shared.is_none()) {
        auto snapshot = Arc<OwnedEvent>::make(event, context);
        if (!snapshot->valid()) return callback_error();
        shared = std::move(snapshot);
      }
      Option<Arc<OwnedEvent>> borrowed(shared);
      m_table->owned(m_object, std::move(borrowed).unwrap_unchecked());
    }
    XPP_CATCH(...) {
      callback_error();
    }
  }

  void new_span(const SpanData &span) noexcept {
    if (!m_table || !m_table->new_span) return;
    ActiveLayer guard(m_object);
    if (!guard) return;
    XPP_TRY {
      m_table->new_span(m_object, span);
    }
    XPP_CATCH(...) {
      callback_error();
    }
  }

  void record(SpanId id, Fields fields, uint64_t revision = 0) noexcept {
    if (!m_table || !m_table->record) return;
    ActiveLayer guard(m_object);
    if (!guard) return;
    XPP_TRY {
      m_table->record(m_object, id, fields, revision);
    }
    XPP_CATCH(...) {
      callback_error();
    }
  }

  void enter(SpanId id) noexcept {
    if (!m_table || !m_table->enter) return;
    ActiveLayer guard(m_object);
    if (!guard) return;
    XPP_TRY {
      m_table->enter(m_object, id);
    }
    XPP_CATCH(...) {
      callback_error();
    }
  }

  void exit(SpanId id) noexcept {
    if (!m_table || !m_table->exit) return;
    ActiveLayer guard(m_object);
    if (!guard) return;
    XPP_TRY {
      m_table->exit(m_object, id);
    }
    XPP_CATCH(...) {
      callback_error();
    }
  }

  void close_span(SpanId id) noexcept {
    if (!m_table || !m_table->close_span) return;
    ActiveLayer guard(m_object);
    if (!guard) return;
    XPP_TRY {
      m_table->close_span(m_object, id);
    }
    XPP_CATCH(...) {
      callback_error();
    }
  }

  void runtime_record(const xTraceRecord &record) noexcept {
    if (!m_table || !m_table->runtime_record) return;
    ActiveLayer guard(m_object);
    if (!guard) return;
    XPP_TRY {
      m_table->runtime_record(m_object, record);
    }
    XPP_CATCH(...) {
      callback_error();
    }
  }

  io::Result<void> open() noexcept {
    m_sample_rate = 1.0;
    if (!m_table) return io::Result<void>(xpp::ok);

    ActiveLayer guard(m_object);
    if (!guard) return io::Result<void>(xpp::err, io::Error(io::ErrorKind::Other));

    if (m_table->open) {
      XPP_TRY {
        io::Result<void> result = m_table->open(m_object);
        if (result.is_err()) return result;
      }
      XPP_CATCH(...) {
        callback_error();
        return io::Result<void>(xpp::err, io::Error(io::ErrorKind::Other));
      }
    }

    if (m_table->sample) {
      double rate = 1.0;
      XPP_TRY {
        rate = m_table->sample(m_object);
      }
      XPP_CATCH(...) {
        callback_error();
        return io::Result<void>(xpp::err, io::Error(io::ErrorKind::Other));
      }
      if (!std::isfinite(rate) || rate < 0.0 || rate > 1.0) {
        return io::Result<void>(xpp::err, io::Error(io::ErrorKind::InvalidInput));
      }
      m_sample_rate = rate;
    }
    return io::Result<void>(xpp::ok);
  }

  double sample_rate() const noexcept {
    return m_sample_rate;
  }

  Barrier barrier(bool close) {
    if (!m_table) return ready_ok();

    ActiveLayer guard(m_object);
    if (!guard) return ready_ok();

    if (close) {
      if (m_table->close_barrier) return invoke_barrier(m_table->close_barrier);
      if (m_table->flush) return invoke_barrier(m_table->flush);
      return ready_ok();
    }

    if (m_table->flush) return invoke_barrier(m_table->flush);
    return ready_ok();
  }

  Stats stats() noexcept {
    if (!m_table) return ::xpp::tracing::Stats();

    ActiveLayer guard(m_object);
    if (!guard || !m_table->stats) return own_stats();

    ::xpp::tracing::Stats result;
    XPP_TRY {
      result = m_table->stats(m_object);
    }
    XPP_CATCH(...) {
      callback_error();
      return own_stats();
    }
    result.callback_errors += own_stats().callback_errors;
    return result;
  }

private:
  void reset() noexcept {
    if (!m_table) return;
    XPP_TRY {
      m_table->release(m_object);
    }
    XPP_CATCH(...) {}
    m_table       = nullptr;
    m_object      = nullptr;
    m_sample_rate = 1.0;
    m_callback_errors.store(0, std::memory_order_relaxed);
  }

  void callback_error() noexcept {
    m_callback_errors.fetch_add(1, std::memory_order_relaxed);
  }

  ::xpp::tracing::Stats own_stats() const noexcept {
    ::xpp::tracing::Stats result;
    result.callback_errors = m_callback_errors.load(std::memory_order_relaxed);
    return result;
  }

  Barrier invoke_barrier(BarrierHook hook) noexcept {
    XPP_TRY {
      return hook(m_object);
    }
    XPP_CATCH(...) {
      callback_error();
      return ready_error(io::ErrorKind::Other);
    }
  }

  const Table          *m_table;
  void                 *m_object;
  double                m_sample_rate;
  std::atomic<uint64_t> m_callback_errors;
};

} // namespace _
} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_LAYER_H
