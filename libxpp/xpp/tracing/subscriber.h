/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_SUBSCRIBER_H
#define XPP_TRACING_SUBSCRIBER_H

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/compiler.h>
#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/layer.h>
#include <xpp/tracing/registry_state.h>
#include <xpp/vec.h>

#include <x/base/trace.h>

namespace xpp {
namespace tracing {

class Subscriber;
class Registry;

/// Restart at a public ingress to ignore client-supplied IDs and sampling.
enum class RemoteParent {
  Continue,
  Restart
};

Registry registry();

namespace _ {

inline uint64_t next_subscriber_id() noexcept {
  static std::atomic<uint64_t> counter{0};
  uint64_t                     value = counter.fetch_add(1, std::memory_order_relaxed) + 1;
  if (value == 0) value = counter.fetch_add(1, std::memory_order_relaxed) + 1;
  return value;
}

inline int lowest_bit(uint64_t bits) noexcept {
#if defined(_MSC_VER)
  unsigned long index = 0;
  _BitScanForward64(&index, bits);
  return static_cast<int>(index);
#else
  return __builtin_ctzll(bits);
#endif
}

inline uint64_t pack_filter(uint64_t version, Level level) noexcept {
  return (version << 8) | static_cast<uint64_t>(level);
}

inline uint64_t filter_version(uint64_t packed) noexcept {
  return packed >> 8;
}

inline Level filter_level(uint64_t packed) noexcept {
  return static_cast<Level>(packed & 0xff);
}

inline bool valid_level(Level level) noexcept {
  return static_cast<uint8_t>(level) <= static_cast<uint8_t>(Level::Error);
}

inline bool valid_rate(double rate) noexcept {
  return std::isfinite(rate) && rate >= 0.0 && rate <= 1.0;
}

class Mask {
public:
  Mask() noexcept : m_inline(0) {}
  Mask(const Mask &)                = delete;
  Mask &operator=(const Mask &)     = delete;
  Mask(Mask &&) noexcept            = default;
  Mask &operator=(Mask &&) noexcept = default;

  bool any() const noexcept {
    return m_inline != 0 || !m_overflow.empty();
  }
  bool copy_from(const Mask &other) {
    m_inline = other.m_inline;
    m_overflow.clear();
    return m_overflow.try_extend_from_slice(other.m_overflow.as_span()).is_ok();
  }
  void clear() noexcept {
    m_inline = 0;
    m_overflow.clear();
  }

  bool prepare(size_t layer_count) {
    clear();
    if (layer_count <= 64) return true;
    const size_t words = (layer_count - 64 + 63) / 64;
    if (m_overflow.try_reserve(words).is_err()) return false;
    return true;
  }

  bool set(size_t index) {
    if (index < 64) {
      m_inline |= uint64_t{1} << index;
      return true;
    }
    const size_t word = (index >> 6) - 1;
    if (word >= m_overflow.len() && m_overflow.try_resize(word + 1, 0).is_err()) return false;
    m_overflow[word] |= uint64_t{1} << (index & 63);
    return true;
  }

  size_t next(size_t index, size_t limit) const noexcept {
    if (index < 64) {
      const uint64_t pending = m_inline & (~uint64_t{0} << index);
      if (pending != 0) {
        const size_t found = static_cast<size_t>(lowest_bit(pending));
        return found < limit ? found : limit;
      }
      index = 64;
    }
    size_t word = (index >> 6) - 1;
    while (word < m_overflow.len()) {
      const uint64_t pending = m_overflow[word] & (~uint64_t{0} << (index & 63));
      if (pending != 0) {
        const size_t found = (word << 6) + 64 + static_cast<size_t>(lowest_bit(pending));
        return found < limit ? found : limit;
      }
      ++word;
      index = word << 6;
    }
    return limit;
  }

private:
  uint64_t      m_inline;
  Vec<uint64_t> m_overflow;
};

class EnteredRegistry {
public:
  explicit EnteredRegistry(Arc<_::RegistryState> registry, bool completing = false) noexcept
      : m_registry(std::move(registry)), m_active(m_registry->enter(completing)) {}
  ~EnteredRegistry() noexcept {
    if (m_active) m_registry.operator->()->leave();
  }
  explicit operator bool() const noexcept {
    return m_active;
  }
  EnteredRegistry(const EnteredRegistry &)            = delete;
  EnteredRegistry &operator=(const EnteredRegistry &) = delete;

private:
  Arc<_::RegistryState> m_registry;
  bool                  m_active;
};

struct SubscriberState {
  SubscriberState(Arc<_::RegistryState> registry_, uint64_t id_, double rate_, Level level_,
                  RemoteParent remote_ = RemoteParent::Continue)
      : registry(std::move(registry_)), id(id_), registry_rate(rate_), remote(remote_),
        filter(pack_filter(1, level_)) {}

  uint64_t load_filter() const noexcept {
    return filter.load(std::memory_order_acquire);
  }

  void reload() const noexcept {
    filter.fetch_add(256, std::memory_order_acq_rel);
  }

  void set_level(Level level) const noexcept {
    uint64_t current = filter.load(std::memory_order_acquire);
    while (!filter.compare_exchange_weak(current, pack_filter(filter_version(current) + 1, level),
                                         std::memory_order_acq_rel, std::memory_order_acquire)) {}
  }

  Arc<_::RegistryState>         registry;
  uint64_t                      id;
  double                        registry_rate;
  RemoteParent                  remote;
  mutable std::atomic<uint64_t> filter;
};

struct CallsiteCache;
class SpanRoute;

} // namespace _

class Subscriber {
public:
  Subscriber() noexcept : m_state(none) {}
  Subscriber(const Subscriber &) noexcept            = default;
  Subscriber &operator=(const Subscriber &) noexcept = default;
  Subscriber(Subscriber &&) noexcept                 = default;
  Subscriber &operator=(Subscriber &&) noexcept      = default;

  explicit Subscriber(Arc<_::SubscriberState> state) noexcept : m_state(std::move(state)) {}

  explicit operator bool() const noexcept {
    return m_state.is_some();
  }

  uint64_t id() const noexcept {
    return m_state ? m_state.as_deref()->id : 0;
  }

  bool enabled(const Metadata &metadata) const;

  bool enabled(const Metadata &metadata, _::CallsiteCache &cache) const;

  void event(const Event &event, const Context &context = {}) const;

  void event(const Event &event, const Context &context, _::CallsiteCache &cache) const;

  _::SpanRoute new_span(const SpanData &span, const Metadata &metadata,
                        const _::SpanRoute *parent = nullptr) const;

  xTraceContext native_context() const noexcept;
  xTraceContext native_context(const Context &context, uint64_t task_id) const noexcept;
  double        native_sample_rate() const noexcept;

  double sample_rate() const noexcept {
    return m_state ? m_state.as_deref()->registry_rate : 1.0;
  }

  bool distributed() const noexcept {
    return m_state && !m_state.as_deref()->registry->service.empty() &&
           !m_state.as_deref()->registry->closed();
  }

  Text service_name() const noexcept {
    if (!m_state) return {};
    const auto &service = m_state.as_deref()->registry->service;
    return Text(service.c_str(), service.len());
  }

  bool accepts_remote_parent() const noexcept {
    return distributed() && m_state.as_deref()->remote == RemoteParent::Continue;
  }

  void reload() const noexcept {
    if (m_state) m_state.as_deref()->reload();
  }

  void set_level(Level level) const noexcept {
    if (_::valid_level(level) && m_state) m_state.as_deref()->set_level(level);
  }

  Stats stats() const noexcept {
    const Subscriber self = *this;
    if (!self.m_state) return Stats();
    XPP_TRY {
      return self.m_state.as_deref()->registry.operator->()->stats();
    }
    XPP_CATCH(...) {
      return Stats();
    }
  }

  Promise<io::Result<void>> flush() const {
    const Subscriber self = *this;
    if (!self.m_state) return _::ready_ok();
    XPP_TRY {
      return self.m_state.as_deref()->registry.operator->()->barrier(false);
    }
    XPP_CATCH(...) {
      return _::ready_error(io::ErrorKind::Other);
    }
  }

  Promise<io::Result<void>> close() const {
    const Subscriber self = *this;
    if (!self.m_state) return _::ready_ok();
    XPP_TRY {
      return self.m_state.as_deref()->registry.operator->()->barrier(true);
    }
    XPP_CATCH(...) {
      return _::ready_error(io::ErrorKind::Other);
    }
  }

  friend class _::SpanRoute;

private:
  bool enabled_cached(const Metadata &metadata, _::CallsiteCache *cache) const;
  void event_cached(const Event &event, const Context &context, _::CallsiteCache *cache) const;

  Option<Arc<_::SubscriberState>> m_state;
};

namespace _ {

class CallsiteIdentity {
public:
  CallsiteIdentity() noexcept
      : m_valid(false), m_level(Level::Trace), m_line(0), m_file_present(false) {}

  void assign(const Metadata &metadata) {
    m_valid        = false;
    m_level        = metadata.level;
    m_line         = metadata.line;
    m_file_present = metadata.file != nullptr;
    // The computed mask is usable for this call even if its key cannot be cached.
    m_valid = check_allocation(try_copy_text(m_target, metadata.target) &&
                               try_copy_text(m_file, Text(metadata.file)));
  }

  void invalidate() noexcept {
    m_valid = false;
    m_target.clear();
    m_file.clear();
  }

  bool matches(const Metadata &metadata) const noexcept {
    if (!m_valid || m_level != metadata.level || m_line != metadata.line ||
        m_file_present != (metadata.file != nullptr))
      return false;
    return equal(m_target, metadata.target) &&
           (!m_file_present || equal(m_file, Text(metadata.file)));
  }

private:
  static bool equal(const Vec<uint8_t> &stored, Text text) noexcept {
    return stored.len() == text.size() &&
           (text.empty() || std::memcmp(stored.data(), text.data(), text.size()) == 0);
  }

  bool         m_valid;
  Level        m_level;
  uint32_t     m_line;
  bool         m_file_present;
  Vec<uint8_t> m_target;
  Vec<uint8_t> m_file;
};

struct CallsiteCache {
  CallsiteCache() noexcept : id(0), version(0), busy(0) {}
  CallsiteCache(const CallsiteCache &)            = delete;
  CallsiteCache &operator=(const CallsiteCache &) = delete;

  uint64_t         id;
  uint64_t         version;
  CallsiteIdentity identity;
  Mask             mask;
  unsigned         busy;
};

class CallsiteMask {
public:
  CallsiteMask() noexcept : m_borrowed(nullptr), m_cache(nullptr) {}
  CallsiteMask(CallsiteMask &&other) noexcept
      : m_local(std::move(other.m_local)), m_borrowed(other.m_borrowed), m_cache(other.m_cache) {
    other.m_borrowed = nullptr;
    other.m_cache    = nullptr;
  }
  CallsiteMask &operator=(CallsiteMask &&other) noexcept {
    if (this != &other) {
      release();
      m_local          = std::move(other.m_local);
      m_borrowed       = other.m_borrowed;
      m_cache          = other.m_cache;
      other.m_borrowed = nullptr;
      other.m_cache    = nullptr;
    }
    return *this;
  }
  ~CallsiteMask() noexcept {
    release();
  }
  CallsiteMask(const CallsiteMask &)            = delete;
  CallsiteMask &operator=(const CallsiteMask &) = delete;

  const Mask &get() const noexcept {
    return m_borrowed ? *m_borrowed : m_local;
  }

  static CallsiteMask borrow(CallsiteCache &cache) noexcept {
    CallsiteMask result;
    result.m_borrowed = &cache.mask;
    result.m_cache    = &cache;
    cache.busy += 1;
    return result;
  }

  static CallsiteMask evaluate(Vec<Layer> &layers, const Metadata &metadata, bool events,
                               bool spans) {
    CallsiteMask result;
    for (size_t i = 0; i < layers.len(); ++i) {
      Layer &layer = layers[i];
      if ((!events || !layer.events()) && (!spans || !layer.spans())) continue;
      if (layer.enabled(metadata) && !check_allocation(result.m_local.set(i)))
        return CallsiteMask();
    }
    return result;
  }

private:
  void release() noexcept {
    if (m_cache) {
      XPP_ASSERT(m_cache->busy > 0, "CallsiteMask busy underflow");
      --m_cache->busy;
    }
  }

  Mask           m_local;
  const Mask    *m_borrowed;
  CallsiteCache *m_cache;
};

class EvaluationBusy {
public:
  explicit EvaluationBusy(CallsiteCache &cache) noexcept : m_cache(cache) {
    m_cache.busy += 1;
  }
  ~EvaluationBusy() noexcept {
    XPP_ASSERT(m_cache.busy > 0, "EvaluationBusy busy underflow");
    --m_cache.busy;
  }
  EvaluationBusy(const EvaluationBusy &)            = delete;
  EvaluationBusy &operator=(const EvaluationBusy &) = delete;

private:
  CallsiteCache &m_cache;
};

inline CallsiteMask prepare_mask(const Metadata &metadata, CallsiteCache &cache, uint64_t id,
                                 uint64_t packed_filter, Vec<Layer> &layers, bool events,
                                 bool spans) {
  const uint64_t version  = filter_version(packed_filter);
  const bool     admitted = metadata.level >= filter_level(packed_filter);
  if (cache.busy == 0 && cache.id == id && cache.version == version &&
      cache.identity.matches(metadata))
    return CallsiteMask::borrow(cache);
  if (ActiveLayer::in_callback()) {
    if (!events && !spans) return CallsiteMask();
    return CallsiteMask::evaluate(layers, metadata, events && admitted, spans && admitted);
  }
  CallsiteMask result;
  {
    EvaluationBusy busy(cache);
    if (cache.busy == 1) {
      cache.id      = 0;
      cache.version = 0;
      cache.identity.invalidate();
      if (!cache.mask.prepare(layers.len())) {
        cache.mask.clear();
        return CallsiteMask();
      }
      if ((events || spans) && !layers.empty()) {
        for (size_t i = 0; i < layers.len(); ++i) {
          Layer &layer = layers[i];
          if ((!events || !layer.events()) && (!spans || !layer.spans())) continue;
          if (admitted && layer.enabled(metadata)) {
            if (!cache.mask.set(i)) {
              cache.mask.clear();
              return CallsiteMask();
            }
          }
        }
      }
      cache.identity.assign(metadata);
      cache.id      = id;
      cache.version = version;
      return CallsiteMask::borrow(cache);
    }
    if (events || spans)
      result = CallsiteMask::evaluate(layers, metadata, events && admitted, spans && admitted);
  }
  return result;
}

inline CallsiteMask prepare_mask(const Metadata &metadata, CallsiteCache *cache, uint64_t id,
                                 uint64_t packed_filter, Vec<Layer> &layers, bool events,
                                 bool spans) {
  if (cache) return prepare_mask(metadata, *cache, id, packed_filter, layers, events, spans);
  const bool admitted = metadata.level >= filter_level(packed_filter);
  if (!events && !spans) return CallsiteMask();
  return CallsiteMask::evaluate(layers, metadata, events && admitted, spans && admitted);
}

inline bool deterministic_sample(uint64_t id, double rate) noexcept {
  if (!(rate > 0.0)) return false;
  if (rate >= 1.0) return true;
  uint64_t hash     = id + UINT64_C(0x9e3779b97f4a7c15);
  hash              = (hash ^ (hash >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  hash              = (hash ^ (hash >> 27)) * UINT64_C(0x94d049bb133111eb);
  hash              = hash ^ (hash >> 31);
  const double unit = static_cast<double>(hash >> 11) * (1.0 / 9007199254740992.0);
  return unit < rate;
}

inline bool sampled(uint64_t id, double rate) noexcept {
#if X_TRACING
  return xTraceSample(id, rate);
#else
  return deterministic_sample(id, rate);
#endif
}

inline bool sampled_event(uint64_t trace_id, const Layer &layer) noexcept {
  if (trace_id == 0) return true;
  return sampled(trace_id, layer.sample_rate());
}

inline bool sampled_span(uint64_t trace_id, double layer_rate, double registry_rate) noexcept {
  const double rate = layer_rate < registry_rate ? layer_rate : registry_rate;
  if (rate <= 0.0) return false;
  if (trace_id == 0) return true;
  return sampled(trace_id, rate);
}

} // namespace _

class Subscriber;

namespace _ {

class SpanRoute {
public:
  enum class Operation {
    Record,
    Enter,
    Exit,
    Close
  };

  SpanRoute() noexcept : m_subscriber(), m_mask(), m_valid(false) {}
  SpanRoute(Subscriber subscriber, Mask mask) noexcept
      : m_subscriber(std::move(subscriber)), m_mask(std::move(mask)), m_valid(true) {}
  SpanRoute(SpanRoute &&other) noexcept
      : m_subscriber(std::move(other.m_subscriber)), m_mask(std::move(other.m_mask)),
        m_valid(other.m_valid) {
    other.m_valid = false;
  }
  SpanRoute &operator=(SpanRoute &&other) noexcept {
    if (this != &other) {
      m_subscriber  = std::move(other.m_subscriber);
      m_mask        = std::move(other.m_mask);
      m_valid       = other.m_valid;
      other.m_valid = false;
    }
    return *this;
  }
  SpanRoute(const SpanRoute &)            = delete;
  SpanRoute &operator=(const SpanRoute &) = delete;

  explicit operator bool() const noexcept {
    return m_valid && static_cast<bool>(m_subscriber);
  }

  bool pin_finish() const noexcept {
    return m_valid && m_subscriber && m_subscriber.m_state.as_deref()->registry->enter();
  }

  void unpin_finish() const noexcept {
    m_subscriber.m_state.as_deref()->registry->leave();
  }

  // A resend belongs to the original callsite. Its borrowed target and
  // file arguments need not outlive the first attempt.
  SpanRoute restart(const SpanData &data) const {
    if (!m_valid || !m_subscriber) return {};
    const auto     &registry = m_subscriber.m_state.as_deref()->registry;
    EnteredRegistry gate(registry);
    Mask            selected;
    if (!gate || !check_allocation(selected.copy_from(m_mask))) return {};
    auto &layers = registry->layers;
    for (size_t i = selected.next(0, layers.len()); i < layers.len();
         i        = selected.next(i + 1, layers.len()))
      layers[i].new_span(data);
    return SpanRoute(m_subscriber, std::move(selected));
  }

  void record(SpanId id, Fields fields, uint64_t revision = 0,
              bool admitted = false) const noexcept {
    dispatch(id, fields, Operation::Record, admitted, revision);
  }
  bool enter(SpanId id) const noexcept {
    return dispatch(id, Fields(), Operation::Enter, false);
  }
  void exit(SpanId id, bool admitted = false) const noexcept {
    dispatch(id, Fields(), Operation::Exit, admitted);
  }
  void close(SpanId id, bool admitted = false) const noexcept {
    dispatch(id, Fields(), Operation::Close, admitted);
  }
  bool has_hooks() const noexcept {
    return m_mask.any();
  }

private:
  bool dispatch(SpanId id, Fields fields, Operation operation, bool admitted,
                uint64_t revision = 0) const noexcept {
    if (!m_valid || !m_subscriber || !m_mask.any()) return false;
    const Subscriber          self     = m_subscriber;
    const Mask               &selected = m_mask;
    const _::SubscriberState *state    = self.m_state.as_deref();
    // Finish may have sealed a span while a poll or a record callback is
    // still active. Its pin keeps the close barrier behind these final hooks.
    _::EnteredRegistry gate(state->registry, admitted);
    if (!gate) return false;
    _::RegistryState *registry = state->registry.operator->();
    size_t            index    = 0;
    while ((index = selected.next(index, registry->layers.len())) < registry->layers.len()) {
      Layer &layer = registry->layers[index];
      switch (operation) {
      case Operation::Record:
        layer.record(id, fields, revision);
        break;
      case Operation::Enter:
        layer.enter(id);
        break;
      case Operation::Exit:
        layer.exit(id);
        break;
      case Operation::Close:
        layer.close_span(id);
        break;
      }
      ++index;
    }
    return true;
  }

  friend class ::xpp::tracing::Subscriber;
  Subscriber m_subscriber;
  Mask       m_mask;
  bool       m_valid;
};

} // namespace _

inline bool Subscriber::enabled_cached(const Metadata &metadata, _::CallsiteCache *cache) const {
  if (!m_state) return false;
  const Subscriber          self  = *this;
  const _::SubscriberState *state = self.m_state.as_deref();
  _::EnteredRegistry        gate(state->registry);
  if (!gate) return false;
  _::RegistryState     *registry = state->registry.operator->();
  const _::CallsiteMask mask     = _::prepare_mask(metadata, cache, state->id, state->load_filter(),
                                                   registry->layers, true, false);
  return mask.get().any();
}

inline bool Subscriber::enabled(const Metadata &metadata, _::CallsiteCache &cache) const {
  return enabled_cached(metadata, &cache);
}

inline bool Subscriber::enabled(const Metadata &metadata) const {
  return enabled_cached(metadata, nullptr);
}

inline void Subscriber::event_cached(const Event &event_value, const Context &context,
                                     _::CallsiteCache *cache) const {
  if (!m_state) return;
  const Subscriber          self  = *this;
  const _::SubscriberState *state = self.m_state.as_deref();
  _::EnteredRegistry        gate(state->registry);
  if (!gate) return;
  _::RegistryState       *registry = state->registry.operator->();
  const _::CallsiteMask   mask     = _::prepare_mask(event_value.metadata(), cache, state->id,
                                                     state->load_filter(), registry->layers, true, false);
  const _::Mask          &selected = mask.get();
  Option<Arc<OwnedEvent>> shared;
  size_t                  index = 0;
  while ((index = selected.next(index, registry->layers.len())) < registry->layers.len()) {
    _::Layer &layer = registry->layers[index];
    if (_::sampled_event(context.trace_id, layer)) layer.event(event_value, context, shared);
    ++index;
  }
}

inline void Subscriber::event(const Event &event_value, const Context &context,
                              _::CallsiteCache &cache) const {
  event_cached(event_value, context, &cache);
}

inline void Subscriber::event(const Event &event_value, const Context &context) const {
  event_cached(event_value, context, nullptr);
}

inline xTraceContext Subscriber::native_context() const noexcept {
  if (!m_state) return xTraceContext();
  return m_state.as_deref()->registry.operator->()->native_context();
}

inline xTraceContext Subscriber::native_context(const Context &context,
                                                uint64_t       task_id) const noexcept {
  if (!m_state) return {};
  const auto   &registry = m_state.as_deref()->registry;
  xTraceContext native   = registry->native_context(context.distributed());
  native.trace_id        = context.trace_id;
  native.span_id         = context.span_id;
  native.task_id         = task_id;
  if (context.distributed()) {
    if (!context.sampled() || !_::sampled(context.trace_id, registry->native_sample_rate()))
      native.sink = nullptr;
  } else {
    const uint64_t key = context.trace_id ? context.trace_id : task_id;
    if (key && !_::sampled(key, native_sample_rate())) native.sink = nullptr;
  }
  return native;
}

inline double Subscriber::native_sample_rate() const noexcept {
  if (!m_state) return 0.0;
  const double layer_rate    = m_state.as_deref()->registry.operator->()->native_sample_rate();
  const double registry_rate = m_state.as_deref()->registry_rate;
  return layer_rate < registry_rate ? layer_rate : registry_rate;
}

inline _::SpanRoute Subscriber::new_span(const SpanData &span, const Metadata &metadata,
                                         const _::SpanRoute *parent) const {
  if (!m_state || (span.context.distributed() && !span.context.sampled())) return {};
  const Subscriber          self  = *this;
  const _::SubscriberState *state = self.m_state.as_deref();
  _::EnteredRegistry        gate(state->registry);
  if (!gate) return _::SpanRoute();
  _::RegistryState *registry = state->registry.operator->();
  const uint64_t    packed   = state->load_filter();
  _::Mask           mask;
  const bool        admitted = metadata.level >= _::filter_level(packed);
  if (admitted && !registry->layers.empty()) {
    if (!_::check_allocation(mask.prepare(registry->layers.len()))) return _::SpanRoute();
    for (size_t i = 0; i < registry->layers.len(); ++i) {
      _::Layer &layer = registry->layers[i];
      if (!layer.spans() || !layer.enabled(metadata)) continue;
      // Distributed roots have already decided for the entire trace. An
      // individual output can still opt in to a smaller local sample.
      if (!_::sampled_span(span.context.trace_id, layer.sample_rate(),
                           span.context.distributed() ? 1.0 : state->registry_rate))
        continue;
      if (!_::check_allocation(mask.set(i))) return _::SpanRoute();
    }
  }
  (void)parent;
  size_t index = 0;
  while ((index = mask.next(index, registry->layers.len())) < registry->layers.len()) {
    _::Layer &layer = registry->layers[index];
    layer.new_span(span);
    ++index;
  }
  return _::SpanRoute(self, std::move(mask));
}

class Registry {
public:
  Registry() noexcept : m_level(Level::Trace), m_sample(1.0), m_shards(8), m_per_shard(2048) {}
  Registry(const Registry &)                = delete;
  Registry &operator=(const Registry &)     = delete;
  Registry(Registry &&) noexcept            = default;
  Registry &operator=(Registry &&) noexcept = default;

  template <class T> Registry &with(T &&layer) {
    return emplace<typename std::decay<T>::type>(std::forward<T>(layer));
  }

  template <class L, class... Args> Registry &emplace(Args &&...args) {
    if (!m_allocation_failed)
      m_allocation_failed =
        m_layers.try_push(_::Layer::make<L>(std::forward<Args>(args)...)).is_err();
    return *this;
  }

  Registry &level(Level level) noexcept {
    m_level = level;
    return *this;
  }

  Registry &sample(double rate) noexcept {
    m_sample = rate;
    return *this;
  }

  /// Opt in to W3C propagation for this subscriber. The service name is
  /// copied now. With distributed tracing, sample() applies to new roots.
  Registry &distributed(Text service, RemoteParent remote = RemoteParent::Continue) {
    m_remote          = remote;
    m_invalid_service = service.empty() || !Str::from_utf8(service.data(), service.size());
    if (!m_invalid_service) {
      auto name = CString::from_bytes(service.data(), service.size());
      if (name)
        m_service = std::move(*name);
      else
        m_invalid_service = true;
    }
    return *this;
  }

  Registry &runtime_buffer(size_t shards, size_t per_shard) noexcept {
    m_shards    = shards;
    m_per_shard = per_shard;
    return *this;
  }

  io::Result<Subscriber> build() {
    if (m_allocation_failed) return fail(io::ErrorKind::OutOfMemory);
    if (m_invalid_service || !_::valid_level(m_level) || !_::valid_rate(m_sample) ||
        m_shards == 0 || m_per_shard == 0 ||
        m_shards > std::numeric_limits<size_t>::max() / m_per_shard)
      return fail(io::ErrorKind::InvalidInput);
#if !X_TRACING
    if (!m_service.empty())
      return io::Result<Subscriber>(xpp::err, io::Error::from_xerrno(xErrno_NotSupported));
#endif
    XPP_TRY {
      Arc<_::RegistryState> state =
        Arc<_::RegistryState>::make(std::move(m_layers), m_sample, std::move(m_service));
      io::Result<void>      opened = state.operator->()->open(m_shards, m_per_shard);
      if (opened.is_err()) return io::Result<Subscriber>(xpp::err, std::move(opened).unwrap_err());
      const uint64_t          id = _::next_subscriber_id();
      Arc<_::SubscriberState> subscriber_state =
        Arc<_::SubscriberState>::make(std::move(state), id, m_sample, m_level, m_remote);
      return io::Result<Subscriber>(xpp::ok, Subscriber(std::move(subscriber_state)));
    }
#if XPP_HAS_EXCEPTIONS
    catch (const std::bad_alloc &) {
      return fail(io::ErrorKind::OutOfMemory);
    }
#endif
    XPP_CATCH(...) {
      return fail(io::ErrorKind::Other);
    }
  }

private:
  static io::Result<Subscriber> fail(io::ErrorKind kind) {
    return io::Result<Subscriber>(xpp::err, io::Error(kind));
  }

  Vec<_::Layer> m_layers;
  Level         m_level;
  double        m_sample;
  size_t        m_shards;
  size_t        m_per_shard;
  bool          m_allocation_failed = false;
  bool          m_invalid_service   = false;
  RemoteParent  m_remote            = RemoteParent::Continue;
  CString       m_service;
};

inline Registry registry() {
  return Registry();
}

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_SUBSCRIBER_H
