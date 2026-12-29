/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_SPAN_VALUE_H
#define XPP_TRACING_SPAN_VALUE_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/option.h>
#include <xpp/sys/mutex.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/subscriber.h>
#include <xpp/vec.h>

#if X_TRACING
#include <x/base/time.h>
#include <x/base/trace.h>
#endif

namespace xpp {
namespace tracing {

#if X_TRACING
namespace _ {
class SpanState;
class Activation;
class TaskActivation;
} // namespace _
#endif

class Span {
public:
  Span() noexcept                        = default;
  Span(const Span &) noexcept            = default;
  Span &operator=(const Span &) noexcept = default;
  Span(Span &&) noexcept                 = default;
  Span &operator=(Span &&) noexcept      = default;

  explicit                operator bool() const noexcept;
  SpanId                  id() const noexcept;
  Context                 context() const noexcept;
  /// Borrow the validated W3C state while this span remains alive.
  Text                    tracestate() const noexcept;
  Text                    name() const noexcept;
  Span                    parent() const noexcept;
  Subscriber              subscriber() const noexcept;
  void                    record(Text, Value);
  void                    record(std::initializer_list<Field>);
  OwnedFields             fields() const;
  template <class F> auto in_scope(F &&fn) const -> decltype(std::forward<F>(fn)());

  static Span create(const Subscriber &subscriber, const Span &parent, const Metadata &metadata,
                     Text name, Fields fields, SpanRole role = SpanRole::Internal);

  /// Start a local server operation. Invalid or untrusted parents start a fresh trace.
  static Span from_remote(const Subscriber &subscriber, TraceContext parent, Text tracestate,
                          Text name, Fields fields = {}, SpanRole role = SpanRole::Internal);
  /// Start a sibling attempt sharing the same trace and sampling decision.
  Span restart(Fields fields) const;
  /// Finish a distributed operation once, even when a task retains its context.
  void finish(uint64_t status = 0) const noexcept;

  /// Low-level lifecycle hooks. Pair a successful enter with exactly one exit.
  /// Prefer in_scope() for automatic pairing and context restoration.
  bool enter() const noexcept;
  void exit() const noexcept;

private:
#if X_TRACING
  explicit Span(Arc<_::SpanState> state) noexcept;
  explicit Span(Option<Arc<_::SpanState>> state) noexcept;
  static Span make(const Subscriber &subscriber, const Span &parent, const Context &context,
                   const Metadata &metadata, Text name, Fields fields, Bytes tracestate,
                   const _::SpanRoute *retry = nullptr);

  Option<Arc<_::SpanState>> m_state;

  friend class _::Activation;
  friend class _::TaskActivation;
#endif
};

#if X_TRACING

namespace _ {

inline Context distributed_context(const Subscriber &subscriber, TraceContext parent, TraceId local,
                                   bool remote, SpanRole role) noexcept {
  const bool root = !parent.valid();
  uint64_t   trace[2];
  const auto id = xTraceNewSpanId(root ? trace : nullptr);
  if (!id) return {};
  if (root) {
    const bool selected = sampled(trace[1] ? trace[1] : trace[0], subscriber.sample_rate());
    parent              = TraceContext(trace[0], trace[1], 0, selected ? 1 : 0);
  }
  const auto previous = parent.span_id;
  parent.span_id      = id;
  return Context(local ? local : id, parent, previous, !root && remote, role);
}

class SpanState {
public:
  SpanState(const Subscriber &subscriber_, Option<Arc<SpanState>> parent_, Context context_,
            Option<OwnedFields> fields, Bytes state)
      : subscriber(subscriber_), parent(std::move(parent_)), context(context_), route(),
        tracestate(std::move(state)), m_fields(std::move(fields)) {}

  ~SpanState() noexcept {
    if (context.distributed())
      finish(0);
    else
      route.close(context.span_id);
  }

  SpanState(const SpanState &)            = delete;
  SpanState &operator=(const SpanState &) = delete;

  void assign_route(_::SpanRoute &&route_) noexcept {
    route = std::move(route_);
  }

  const Subscriber &subscriber_ref() const noexcept {
    return subscriber;
  }

  // Automatic HTTP and RPC names fit in the span's own allocation. Long
  // application names still own all bytes, including embedded NULs.
  bool set_name(Text name) {
    if (name.size() > sizeof(m_short_name)) return try_copy_text(m_long_name, name);
    if (!name.empty()) std::memcpy(m_short_name, name.data(), name.size());
    m_short_size = static_cast<uint8_t>(name.size());
    return true;
  }

  Text name_text() const noexcept {
    if (m_long_name.empty()) return Text(m_short_name, m_short_size);
    return Text(reinterpret_cast<const char *>(m_long_name.data()), m_long_name.len());
  }

  void begin(Fields fields) const noexcept {
    const auto native = subscriber.native_context(context, xTraceCurrent().task_id);
    if (!native.sink) return;
    const auto wire = context.trace_context();
    X_TRACE_AT(native, xTraceKind_TraceBind, wire.trace_id_high, wire.trace_id_low);
    Text label = name_text();
    Text path;
    for (const auto &field : fields) {
      if (field.value.kind() != Kind::String) continue;
      if (context.role() == SpanRole::GrpcServer || context.role() == SpanRole::GrpcClient) {
        if (field.key == "rpc.method") label = field.value.as_string();
      } else if (context.role() == SpanRole::HttpServer || context.role() == SpanRole::HttpClient) {
        if (field.key == "http.request.method") label = field.value.as_string();
        if (field.key == "http.route") path = field.value.as_string();
      }
    }
    char operation[256];
    if (!path.empty() && label.size() < sizeof(operation) - 1) {
      size_t n = label.size();
      if (n) std::memcpy(operation, label.data(), n);
      operation[n++]    = ' ';
      const auto length = path.size() < sizeof(operation) - n ? path.size() : sizeof(operation) - n;
      std::memcpy(operation + n, path.data(), length);
      label = Text(operation, n + length);
    }
    xTraceSpanBegin(native, context.parent_id, static_cast<uint64_t>(context.role()), label.data(),
                    label.size());
  }

  void finish(uint64_t status) const noexcept {
    if (!context.sampled()) return;
    auto previous = m_active.load(std::memory_order_relaxed);
    if ((previous & 1u) || !route.pin_finish()) return;
    // Seal admission and count this call as a final writer. The last
    // writer or entered scope releases the registry after on_close.
    while (!m_active.compare_exchange_weak(previous, previous + 3u, std::memory_order_acq_rel,
                                           std::memory_order_relaxed)) {
      if (previous & 1u) {
        route.unpin_finish();
        return;
      }
    }
    const auto native = subscriber.native_context(context, xTraceCurrent().task_id);
    X_TRACE_AT(native, xTraceKind_SpanEnd, 0, status);
    release();
  }

  OwnedFields fields_snapshot() const {
    auto                       guard   = m_fields.lock();
    const Option<OwnedFields> &current = *guard;
    if (!current) return OwnedFields(Fields());
    return OwnedFields(current.unwrap().view());
  }

  void record(Fields incoming) {
    if (incoming.empty() || !acquire()) return;
    struct Release {
      const SpanState *state;
      ~Release() {
        state->release();
      }
    } update{this};
    uint64_t revision;
    {
      auto                 guard   = m_fields.lock();
      Option<OwnedFields> &current = *guard;
      const Fields         existing = current ? current.unwrap().view() : Fields();
      // Most HTTP and RPC completions add one status to one or two
      // attributes. Only larger spans need temporary heap storage.
      Field        small[4];
      Vec<Field>   storage;
      Field       *merged   = small;
      const size_t capacity = add_size(existing.size(), incoming.size());
      if (capacity > sizeof(small) / sizeof(small[0])) {
        if (!check_allocation(storage.try_resize(capacity, Field{}).is_ok())) return;
        merged = storage.data();
      }
      size_t count = 0;
      for (const auto &field : existing) {
        if (!contains_key(incoming, field.key)) merged[count++] = field;
      }
      for (size_t i = 0; i < incoming.size(); ++i) {
        if (!contains_key(incoming.subspan(i + 1), incoming[i].key)) merged[count++] = incoming[i];
      }
      OwnedFields next(Fields(merged, count));
      if (!next.valid()) return;
      current = std::move(next);
      // Layers run unlocked and may see concurrent updates in either
      // order. Preserve the field commit order for asynchronous export.
      revision = ++m_revision;
    }
    route.record(context.span_id, incoming, revision, context.distributed());
  }

  bool enter() const noexcept {
    if (!route.has_hooks() || !acquire()) return false;
    if (route.enter(context.span_id)) return true;
    release();
    return false;
  }

  void exit() const noexcept {
    if (context.distributed() && m_active.load(std::memory_order_relaxed) < 2u) return;
    route.exit(context.span_id, context.distributed());
    release();
  }

  Subscriber             subscriber;
  Option<Arc<SpanState>> parent;
  Context                context;
  _::SpanRoute           route;
  const Bytes            tracestate;

private:
  static bool contains_key(Fields fields, Text key) noexcept {
    for (const auto &field : fields)
      if (field.key == key) return true;
    return false;
  }

  // The low bit closes admission, all higher bits count outstanding
  // enter/exit pairs and record calls. Local spans close on last release.
  bool acquire() const noexcept {
    if (!context.distributed()) return true;
    // Only writers admitted before close may finish while the registry
    // drains a different span. A retained Context can still propagate IDs.
    if (!context.sampled() || !subscriber.distributed()) return false;
    auto value = m_active.load(std::memory_order_relaxed);
    while (!(value & 1u)) {
      if (m_active.compare_exchange_weak(value, value + 2, std::memory_order_acquire,
                                         std::memory_order_relaxed))
        return true;
    }
    return false;
  }

  void release() const noexcept {
    if (context.distributed() && m_active.fetch_sub(2u, std::memory_order_acq_rel) == 3u) {
      route.close(context.span_id, true);
      route.unpin_finish();
    }
  }

  uint64_t                                m_revision = 0;
  mutable std::atomic<size_t>             m_active{0};
  char                                    m_short_name[15];
  uint8_t                                 m_short_size = 0;
  Vec<uint8_t>                            m_long_name;
  mutable sys::Mutex<Option<OwnedFields>> m_fields;
};

} // namespace _

inline Span::Span(Arc<_::SpanState> state) noexcept : m_state(std::move(state)) {}

inline Span::Span(Option<Arc<_::SpanState>> state) noexcept : m_state(std::move(state)) {}

inline Span::operator bool() const noexcept {
  return static_cast<bool>(m_state);
}

inline SpanId Span::id() const noexcept {
  const _::SpanState *state = m_state.as_deref();
  return state ? state->context.span_id : 0;
}

inline Context Span::context() const noexcept {
  const _::SpanState *state = m_state.as_deref();
  return state ? state->context : Context();
}

inline Text Span::tracestate() const noexcept {
  const auto *state = m_state.as_deref();
  if (!state || state->tracestate.empty()) return {};
  return Text(reinterpret_cast<const char *>(state->tracestate.data()), state->tracestate.size());
}

inline Text Span::name() const noexcept {
  const _::SpanState *state = m_state.as_deref();
  return state ? state->name_text() : Text();
}

inline Span Span::parent() const noexcept {
  const _::SpanState *state = m_state.as_deref();
  return state ? Span(state->parent) : Span();
}

inline Subscriber Span::subscriber() const noexcept {
  const _::SpanState *state = m_state.as_deref();
  return state ? state->subscriber_ref() : Subscriber();
}

inline void Span::record(Text key, Value value) {
  if (!m_state) return;
  Option<Arc<_::SpanState>> keep = m_state;
  Field                     field(key, value);
  keep.as_deref()->record(Fields(&field, 1));
}

inline void Span::record(std::initializer_list<Field> list) {
  if (!m_state || list.size() == 0) return;
  Option<Arc<_::SpanState>> keep = m_state;
  keep.as_deref()->record(Fields(list.begin(), list.size()));
}

inline OwnedFields Span::fields() const {
  const _::SpanState *state = m_state.as_deref();
  return state ? state->fields_snapshot() : OwnedFields(Fields());
}

inline Span Span::create(const Subscriber &subscriber, const Span &parent, const Metadata &metadata,
                         Text name, Fields fields, SpanRole role) {
  if (!subscriber) return {};
  const auto   *candidate = parent.m_state.as_deref();
  const bool    inherit   = candidate && candidate->subscriber_ref().id() == subscriber.id();
  const Context ancestor  = inherit ? candidate->context : Context();
  if (!subscriber.service_name().empty()) {
    if (!subscriber.distributed()) return {};
    const auto context =
      _::distributed_context(subscriber, ancestor.trace_context(), ancestor.trace_id, false, role);
    return make(subscriber, inherit ? parent : Span(), context, metadata, name, fields,
                inherit ? candidate->tracestate : Bytes());
  }
  const auto id = xTraceNextId();
  return make(subscriber, inherit ? parent : Span(),
              Context(ancestor.trace_id ? ancestor.trace_id : id, id, ancestor.span_id), metadata,
              name, fields, {});
}

inline Span Span::from_remote(const Subscriber &subscriber, TraceContext remote, Text state,
                              Text name, Fields fields, SpanRole role) {
  if (!subscriber.distributed()) return {};
  if (!subscriber.accepts_remote_parent()) remote = {};
  Bytes owned;
  if (remote.valid() && !state.empty() && valid_tracestate(state))
    owned = Bytes::from(state.data(), state.size());
  const Context context = _::distributed_context(subscriber, remote, 0, true, role);
  return make(subscriber, {}, context, Metadata(Level::Info), name, fields, std::move(owned));
}

inline Span Span::restart(Fields fields) const {
  auto        keep     = m_state;
  const auto *previous = keep.as_deref();
  if (!previous || !previous->context.distributed() || !previous->subscriber.distributed())
    return {};
  auto context    = previous->context;
  context.span_id = xTraceNewSpanId(nullptr);
  if (!context.span_id) return {};
  return make(previous->subscriber, Span(previous->parent), context, Metadata(Level::Info),
              previous->name_text(), fields, previous->tracestate, &previous->route);
}

inline Span Span::make(const Subscriber &subscriber, const Span &parent, const Context &context,
                       const Metadata &metadata, Text name, Fields fields, Bytes tracestate,
                       const _::SpanRoute *retry) {
  if (!context.span_id) return {};
  const bool          record     = !context.distributed() || context.sampled();
  const uint64_t      started_ns = record ? xMonoNs() : 0;
  Option<OwnedFields> owned_fields;
  if (record && !fields.empty()) {
    owned_fields = OwnedFields(fields);
    if (!owned_fields.unwrap().valid()) return Span();
  }
  auto state = Arc<_::SpanState>::make(subscriber, parent.m_state, context, std::move(owned_fields),
                                       std::move(tracestate));
  if (!_::check_allocation(state->set_name(name))) return {};
  if (!record) return Span(std::move(state));
  if (context.distributed()) state->begin(fields);
  const auto    &saved = state->tracestate;
  const SpanData data(context, state->name_text(), fields, started_ns, subscriber.service_name(),
                      Text(reinterpret_cast<const char *>(saved.data()), saved.size()));
  const auto    *ancestor = parent.m_state.as_deref();
  _::SpanRoute   route =
    retry ? retry->restart(data)
            : subscriber.new_span(data, metadata, ancestor ? &ancestor->route : nullptr);
  state->assign_route(std::move(route));
  return Span(std::move(state));
}

inline void Span::finish(uint64_t status) const noexcept {
  auto keep = m_state;
  if (keep) keep.as_deref()->finish(status);
}

inline bool Span::enter() const noexcept {
  if (!m_state) return false;
  Option<Arc<_::SpanState>> keep = m_state;
  return keep.as_deref()->enter();
}

inline void Span::exit() const noexcept {
  if (!m_state) return;
  Option<Arc<_::SpanState>> keep = m_state;
  keep.as_deref()->exit();
}

#else

inline Span::operator bool() const noexcept {
  return false;
}

inline SpanId Span::id() const noexcept {
  return 0;
}

inline Context Span::context() const noexcept {
  return Context();
}

inline Text Span::tracestate() const noexcept {
  return {};
}

inline Text Span::name() const noexcept {
  return Text();
}

inline Span Span::parent() const noexcept {
  return Span();
}

inline Subscriber Span::subscriber() const noexcept {
  return Subscriber();
}

inline void Span::record(Text, Value) {}

inline void Span::record(std::initializer_list<Field>) {}

inline OwnedFields Span::fields() const {
  return OwnedFields(Fields());
}

inline Span Span::create(const Subscriber &, const Span &, const Metadata &, Text, Fields,
                         SpanRole) {
  return Span();
}

inline Span Span::from_remote(const Subscriber &, TraceContext, Text, Text, Fields, SpanRole) {
  return {};
}
inline Span Span::restart(Fields) const {
  return {};
}
inline void Span::finish(uint64_t) const noexcept {}
inline bool Span::enter() const noexcept {
  return false;
}

inline void Span::exit() const noexcept {}

#endif

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_SPAN_VALUE_H
