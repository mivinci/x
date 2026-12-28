/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_CONTEXT_H
#define XPP_TRACING_CONTEXT_H

#include <atomic>
#include <cstdint>
#include <new>
#include <utility>

#include <xpp/arc.h>
#include <xpp/io/error.h>
#include <xpp/task/local.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/span_value.h>
#include <xpp/tracing/subscriber.h>

#include <x/base/event.h>
#include <x/base/trace.h>

#if X_TRACING
#include <xpp/tracing/work_context.h>
#endif

namespace xpp {
namespace tracing {
namespace _ {

struct ActivationFrame;

inline ActivationFrame *&active() noexcept {
  static thread_local ActivationFrame *top = nullptr;
  return top;
}

#if X_TRACING
inline xTraceSink default_loop_sink() noexcept;
#endif

// Explicit activations own their handles. A task can also lend the frame
// its immutable subscriber for the duration of a poll or publication.
struct ActivationFrame {
  ActivationFrame *previous = nullptr;
  Subscriber       subscriber;
  Span             span;
  unsigned         depth = 0;
#if X_TRACING
  const Subscriber *borrowed            = nullptr;
  xTraceContext   previous_native     = xTraceContext();
  xTraceLoopScope previous_loop_scope = xTraceLoopScope{nullptr, false};
#endif

  const Subscriber &binding() const noexcept {
#if X_TRACING
    if (borrowed) return *borrowed;
#endif
    return subscriber;
  }

  void push() noexcept {
    depth    = xEventLoopRunDepth();
    previous = active();
    active() = this;
#if X_TRACING
    if (!previous)
      previous_loop_scope = xTraceSwapLoopScope(xTraceLoopScope{default_loop_sink(), true});
#endif
  }

  void pop() noexcept {
#if X_TRACING
    xTraceSwap(previous_native);
    if (!previous) xTraceSwapLoopScope(previous_loop_scope);
#endif
    active() = previous;
  }
};

struct Snapshot {
  Subscriber subscriber;
  Span       span;
};

inline const Arc<xpp::_::LocalKey> &subscriber_key() {
  static const Arc<xpp::_::LocalKey> key = Arc<xpp::_::LocalKey>::make();
  return key;
}

inline xTraceContext native_context(const Subscriber &subscriber, uint64_t trace_id,
                                    uint64_t span_id, uint64_t task_id) noexcept {
  xTraceContext result = xTraceContext();
#if X_TRACING
  result                   = subscriber.native_context();
  result.trace_id          = trace_id;
  result.span_id           = span_id;
  result.task_id           = task_id;
  const uint64_t sample_id = trace_id ? trace_id : task_id;
  if (sample_id != 0 && !xTraceSample(sample_id, subscriber.native_sample_rate()))
    result.sink = nullptr;
#else
  (void)subscriber;
  (void)trace_id;
  (void)span_id;
  (void)task_id;
#endif
  return result;
}

inline std::atomic<Subscriber *> &global_default_slot() noexcept {
  // Once installed, both the slot and its Subscriber live until process exit.
  // This keeps lock-free lookups valid during module and thread destruction.
  static std::atomic<Subscriber *> slot{nullptr};
  return slot;
}

class RuntimeDefault;

inline RuntimeDefault *&runtime_top() noexcept {
  static thread_local RuntimeDefault *top = nullptr;
  return top;
}

inline io::Result<void> install_global_default(Subscriber subscriber) {
  Subscriber *value = new (std::nothrow) Subscriber(std::move(subscriber));
  if (!check_allocation(value != nullptr))
    return io::Result<void>(xpp::err, io::Error(io::ErrorKind::OutOfMemory));
  Subscriber *expected = nullptr;
  if (global_default_slot().compare_exchange_strong(expected, value, std::memory_order_acq_rel,
                                                    std::memory_order_acquire))
    return io::Result<void>(xpp::ok);
  delete value;
  return io::Result<void>(xpp::err, io::Error(io::ErrorKind::AlreadyExists));
}

} // namespace _

inline bool set_global_default(Subscriber subscriber) {
  return subscriber && _::install_global_default(std::move(subscriber)).is_ok();
}

inline Subscriber global_default() noexcept {
  Subscriber *value = _::global_default_slot().load(std::memory_order_acquire);
  return value ? *value : Subscriber();
}

namespace _ {

class RuntimeDefault {
public:
  explicit RuntimeDefault(const Subscriber &subscriber) noexcept
      : m_subscriber(subscriber ? subscriber : global_default()), m_previous(runtime_top()),
        m_previous_active(active()) {
    runtime_top() = this;
    // Worker defaults do not inherit a submitting task's explicit scopes.
    active() = nullptr;
#if X_TRACING
    m_previous_loop_scope = xTraceSwapLoopScope(xTraceLoopScope{nullptr, false});
    m_previous_native     = xTraceSwap(native_context(m_subscriber, 0, 0, 0));
    if (m_subscriber) work_capture() = &capture_work_context;
#endif
  }

  ~RuntimeDefault() noexcept {
#if X_TRACING
    xTraceSwap(m_previous_native);
    xTraceSwapLoopScope(m_previous_loop_scope);
#endif
    active()      = m_previous_active;
    runtime_top() = m_previous;
  }

  RuntimeDefault(const RuntimeDefault &)            = delete;
  RuntimeDefault &operator=(const RuntimeDefault &) = delete;

private:
  Subscriber       m_subscriber;
  RuntimeDefault  *m_previous        = nullptr;
  ActivationFrame *m_previous_active = nullptr;
#if X_TRACING
  xTraceContext   m_previous_native     = xTraceContext();
  xTraceLoopScope m_previous_loop_scope = xTraceLoopScope{nullptr, false};
#endif

  friend Subscriber runtime_default();
#if X_TRACING
  friend xTraceSink default_loop_sink() noexcept;
#endif
};

#if X_TRACING
inline xTraceSink default_loop_sink() noexcept {
  if (RuntimeDefault *top = runtime_top()) {
    if (top->m_subscriber) return top->m_subscriber.native_context().sink;
  }
  Subscriber *value = global_default_slot().load(std::memory_order_acquire);
  if (value && *value) return value->native_context().sink;
  return nullptr;
}
#endif

inline Subscriber runtime_default() {
  return runtime_top() ? runtime_top()->m_subscriber : Subscriber();
}

// Only the active frame at the current depth is visible. A depth mismatch,
// such as a callback in a nested event loop, isolates older frames instead
// of letting the chain leak an enclosing scope.
inline const ActivationFrame *visible_frame() noexcept {
  const ActivationFrame *frame = active();
  return frame && frame->depth == xEventLoopRunDepth() ? frame : nullptr;
}

inline Snapshot snapshot() {
  Snapshot               result;
  const ActivationFrame *frame = visible_frame();
  if (frame) {
    result.subscriber = frame->binding();
    result.span       = frame->span;
    return result;
  }
#if !X_TRACING
  const Arc<xpp::_::LocalKey> &key = subscriber_key();

  for (const xpp::_::Binding *entry = xpp::_::TaskContext::binding(); entry;
       entry                        = entry->outer.as_deref()) {
    if (entry->key.get() == key.get()) {
      result.subscriber = *static_cast<const Subscriber *>(entry->value);
      break;
    }
  }
#endif
  return result;
}

#if X_TRACING
inline void install_native(ActivationFrame &frame, const Subscriber &subscriber, uint64_t trace_id,
                           uint64_t span_id, uint64_t task_id) noexcept {
  frame.previous_native = xTraceSwap(native_context(subscriber, trace_id, span_id, task_id));
}
#endif

class Activation {
public:
  explicit Activation(const Span &span) noexcept {
    if (!span) return;
    m_frame.span       = span;
    m_frame.subscriber = span.subscriber();
    m_engaged          = true;
    m_frame.push();
#if X_TRACING
    const Context context = m_frame.span.context();
    install_native(m_frame, m_frame.subscriber, context.trace_id, context.span_id,
                   xTraceCurrent().task_id);
    work_capture() = &capture_work_context;
#endif
    m_frame.span.enter();
  }

  explicit Activation(const Subscriber &subscriber) noexcept : m_engaged(true) {
    m_frame.subscriber = subscriber;
    m_frame.push();
#if X_TRACING
    install_native(m_frame, subscriber, 0, 0, xTraceCurrent().task_id);
    work_capture() = &capture_work_context;
#endif
  }

  ~Activation() noexcept {
    if (!m_engaged) return;
    m_frame.pop();
    // Restore lookup and native state before user layer callbacks.
    m_frame.span.exit();
  }

  Activation(const Activation &)            = delete;
  Activation &operator=(const Activation &) = delete;

private:
  ActivationFrame m_frame;
  bool            m_engaged = false;
};

class TaskActivation {
public:
  TaskActivation(const Snapshot &snapshot, uint64_t task_id) noexcept {
    enter(snapshot, task_id);
  }

#if X_TRACING
  // The driver must outlive this frame. Reuse the admission-time sampling
  // decision and avoid contending on the same subscriber refcount from
  // every worker. Spans and late-bound defaults still use normal activation.
  TaskActivation(const Snapshot *bound, xTraceContext native) noexcept {
    if (!bound->subscriber || bound->span) {
      enter(*bound, native.task_id);
      return;
    }
    m_frame.borrowed = &bound->subscriber;
    m_frame.push();
    if (native.sink && !bound->subscriber.native_context().sink) native.sink = nullptr;
    m_frame.previous_native = xTraceSwap(native);
    work_capture()          = &capture_work_context;
  }
#endif

  ~TaskActivation() noexcept {
    m_frame.pop();
    m_frame.span.exit();
  }

  TaskActivation(const TaskActivation &)            = delete;
  TaskActivation &operator=(const TaskActivation &) = delete;

private:
  void enter(const Snapshot &snapshot, uint64_t task_id) noexcept {
    m_frame.span = snapshot.span;
    if (m_frame.span) {
      m_frame.subscriber = m_frame.span.subscriber();
    } else {
      m_frame.subscriber = snapshot.subscriber;
      if (!m_frame.subscriber) m_frame.subscriber = runtime_default();
      if (!m_frame.subscriber) m_frame.subscriber = global_default();
    }
    m_frame.push();
#if X_TRACING
    uint64_t trace_id = 0;
    uint64_t span_id  = 0;
    if (m_frame.span) {
      const Context context = m_frame.span.context();
      trace_id              = context.trace_id;
      span_id               = context.span_id;
    }
    install_native(m_frame, m_frame.subscriber, trace_id, span_id, task_id);
    work_capture() = &capture_work_context;
#else
    (void)task_id;
#endif
    m_frame.span.enter();
  }

  ActivationFrame m_frame;
};

} // namespace _

inline Subscriber current() {
  const _::ActivationFrame *frame = _::visible_frame();
  if (frame) return frame->binding();
#if !X_TRACING
  const Arc<xpp::_::LocalKey> &key = _::subscriber_key();

  for (const xpp::_::Binding *entry = xpp::_::TaskContext::binding(); entry;
       entry                        = entry->outer.as_deref()) {
    if (entry->key.get() == key.get()) return *static_cast<const Subscriber *>(entry->value);
  }
#endif
  Subscriber subscriber = _::runtime_default();
  return subscriber ? subscriber : global_default();
}

inline Span current_span() {
#if X_TRACING
  const _::ActivationFrame *frame = _::visible_frame();
  return frame ? frame->span : Span();
#else
  return Span();
#endif
}

inline Context current_context() {
#if X_TRACING
  const _::ActivationFrame *frame = _::visible_frame();
  return frame ? frame->span.context() : Context();
#else
  return Context();
#endif
}

} // namespace tracing
} // namespace xpp

#if X_TRACING
#include <xpp/tracing/work_capture.h>
#endif

#endif // XPP_TRACING_CONTEXT_H
