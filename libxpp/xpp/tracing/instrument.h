/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * instrument.h - Per-poll Promise tracing activation and defaults.
 */

#ifndef XPP_TRACING_INSTRUMENT_H
#define XPP_TRACING_INSTRUMENT_H

#include <utility>

#include <xpp/promise/core.h>
#include <xpp/tracing/span.h>

#if !X_TRACING
#include <xpp/task/local.h>
#endif

namespace xpp {
namespace _ {

// Span and Subscriber both have copy semantics. Holding any other small
// activation argument in this wrapper must not silently slice or copy an
// unexpected type; use the overloads below as the supported public surface.
template <class T, class Active> class TracedPromiseNode final : public PromiseNode<T> {
public:
  TracedPromiseNode(Active active, Promise<T> promise, const char *error)
      : m_active(std::move(active)), m_body(_extract_node(std::move(promise), error)) {}

  ~TracedPromiseNode() override {
    tracing::_::Activation activation(m_active);
    m_body.reset();
  }

  Option<typename PromiseNode<T>::ValueType> poll(const PromiseContext &cx) override {
    tracing::_::Activation activation(m_active);
    return m_body->poll(cx);
  }

private:
  Active            m_active;
  OwnPromiseNode<T> m_body;
};

} // namespace _

namespace tracing {
template <class T> Promise<T> with_default(const Subscriber &subscriber, Promise<T> promise);
} // namespace tracing

template <class T> Promise<T> Promise<T>::instrument(const tracing::Span &span) && {
#if X_TRACING
  if (!span) return std::move(*this);
  return Promise<T>(
    _::OwnPromiseNode<T>(_::promise::allocate<_::TracedPromiseNode<T, tracing::Span>>(
      nullptr, span, std::move(*this), "instrument on empty promise")));
#else
  (void)span;
  return std::move(*this);
#endif
}

namespace tracing {

/// Explicit Promise overload binds the default around child construction,
/// poll and final destruction, including a moved or cancelled operation.
template <class T> Promise<T> with_default(const Subscriber &subscriber, Promise<T> promise) {
#if X_TRACING
  if (!subscriber) return promise;
  return Promise<T>(
    xpp::_::OwnPromiseNode<T>(xpp::_::promise::allocate<xpp::_::TracedPromiseNode<T, Subscriber>>(
      nullptr, subscriber, std::move(promise), "with_default on empty promise")));
#else
  if (!subscriber) return promise;
  auto binding = xpp::Arc<xpp::_::Binding>::make(_::subscriber_key(), subscriber,
                                                 xpp::_::TaskContext::snapshot());
  return xpp::_::bind_task(std::move(binding), std::move(promise));
#endif
}

/// Callable form uses the actual lazy Promise type, so `ValueType` is Void
/// for Promise<void> and nested Promise results are flattened exactly once.
template <class F>
auto with_default(const Subscriber &subscriber,
                  F               &&fn) -> decltype(xpp::lazy(std::forward<F>(fn))) {
  return tracing::with_default(subscriber, xpp::lazy(std::forward<F>(fn)));
}

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_INSTRUMENT_H
