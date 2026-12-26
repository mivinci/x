/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_SPAN_VALUE_H
#define XPP_TRACING_SPAN_VALUE_H

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <utility>

#include <xpp/arc.h>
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
  Text                    name() const noexcept;
  Span                    parent() const noexcept;
  Subscriber              subscriber() const noexcept;
  void                    record(Text, Value);
  void                    record(std::initializer_list<Field>);
  OwnedFields             fields() const;
  template <class F> auto in_scope(F &&fn) const -> decltype(std::forward<F>(fn)());

  static Span create(const Subscriber &subscriber, const Span &parent, const Metadata &metadata,
                     Text name, Fields fields);

  void enter() const noexcept;
  void exit() const noexcept;

private:
#if X_TRACING
  explicit Span(Arc<_::SpanState> state) noexcept;
  explicit Span(Option<Arc<_::SpanState>> state) noexcept;

  Option<Arc<_::SpanState>> m_state;

  friend class _::Activation;
  friend class _::TaskActivation;
#endif
};

#if X_TRACING

namespace _ {

class SpanState {
public:
  SpanState(const Subscriber &subscriber_, Option<Arc<SpanState>> parent_, Context context_,
            Vec<uint8_t> name, Option<OwnedFields> fields)
      : subscriber(subscriber_), parent(std::move(parent_)), context(context_), route(),
        m_name(std::move(name)), m_fields(std::move(fields)) {}

  ~SpanState() noexcept {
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

  Text name_text() const noexcept {
    return Text(reinterpret_cast<const char *>(m_name.data()), m_name.len());
  }

  OwnedFields fields_snapshot() const {
    auto                       guard   = m_fields.lock();
    const Option<OwnedFields> &current = *guard;
    if (!current) return OwnedFields(Fields());
    return OwnedFields(current.unwrap().view());
  }

  void record(Fields incoming) {
    if (incoming.empty()) return;
    {
      auto                 guard   = m_fields.lock();
      Option<OwnedFields> &current = *guard;
      Vec<Field>           merged;
      if (current) {
        const Fields existing = current.unwrap().view();
        for (size_t i = 0; i < existing.size(); ++i) {
          bool replaced = false;
          for (size_t j = 0; j < incoming.size(); ++j) {
            if (existing[i].key == incoming[j].key) {
              replaced = true;
              break;
            }
          }
          if (!replaced && !check_allocation(merged.try_push(existing[i]).is_ok())) return;
        }
      }
      for (size_t i = 0; i < incoming.size(); ++i) {
        bool shadowed = false;
        for (size_t j = i + 1; j < incoming.size(); ++j) {
          if (incoming[i].key == incoming[j].key) {
            shadowed = true;
            break;
          }
        }
        if (!shadowed && !check_allocation(merged.try_push(incoming[i]).is_ok())) return;
      }
      Option<OwnedFields> next;
      if (!merged.empty()) {
        next = OwnedFields(Fields(merged.data(), merged.len()));
        if (!next.unwrap().valid()) return;
      }
      current = std::move(next);
    }
    route.record(context.span_id, incoming);
  }

  void enter() const noexcept {
    route.enter(context.span_id);
  }

  void exit() const noexcept {
    route.exit(context.span_id);
  }

  Subscriber             subscriber;
  Option<Arc<SpanState>> parent;
  Context                context;
  _::SpanRoute           route;

private:
  Vec<uint8_t>                            m_name;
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
                         Text name, Fields fields) {
  if (!subscriber) return Span();

  const SpanId              span_id   = xTraceNextId();
  TraceId                   trace_id  = span_id;
  SpanId                    parent_id = 0;
  Option<Arc<_::SpanState>> parent_arc;
  const _::SpanRoute       *parent_route = nullptr;
  const _::SpanState       *candidate    = parent.m_state.as_deref();
  if (candidate && candidate->subscriber_ref().id() == subscriber.id()) {
    parent_arc                       = parent.m_state;
    const _::SpanState *parent_state = parent_arc.as_deref();
    trace_id     = parent_state->context.trace_id != 0 ? parent_state->context.trace_id : span_id;
    parent_id    = parent_state->context.span_id;
    parent_route = &parent_state->route;
  }

  const Context context(trace_id, span_id, parent_id);

  const uint64_t started_ns = xMonoNs();
  Vec<uint8_t>   owned_name;
  if (!_::check_allocation(_::try_copy_text(owned_name, name))) return Span();
  Option<OwnedFields> owned_fields;
  if (!fields.empty()) {
    owned_fields = OwnedFields(fields);
    if (!owned_fields.unwrap().valid()) return Span();
  }
  auto           state = Arc<_::SpanState>::make(subscriber, std::move(parent_arc), context,
                                                 std::move(owned_name), std::move(owned_fields));
  const SpanData data(context, state->name_text(), fields, started_ns);
  _::SpanRoute   route = subscriber.new_span(data, metadata, parent_route);
  state->assign_route(std::move(route));
  return Span(std::move(state));
}

inline void Span::enter() const noexcept {
  if (!m_state) return;
  Option<Arc<_::SpanState>> keep = m_state;
  keep.as_deref()->enter();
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

inline Span Span::create(const Subscriber &, const Span &, const Metadata &, Text, Fields) {
  return Span();
}

inline void Span::enter() const noexcept {}

inline void Span::exit() const noexcept {}

#endif

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_SPAN_VALUE_H
