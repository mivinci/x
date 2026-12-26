/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_SPAN_H
#define XPP_TRACING_SPAN_H

#include <utility>

#include <xpp/tracing/context.h>

namespace xpp {
namespace tracing {

#if X_TRACING

inline Span span(const Metadata &metadata, Text name, std::initializer_list<Field> fields = {}) {
  return Span::create(current(), current_span(), metadata, name, tracing::fields(fields));
}

inline Span span(Text name, std::initializer_list<Field> fields = {}) {
  return span(Metadata(Level::Info), name, fields);
}

template <class F> inline auto Span::in_scope(F &&fn) const -> decltype(std::forward<F>(fn)()) {
  if (!*this) return std::forward<F>(fn)();
  _::Activation guard(*this);
  return std::forward<F>(fn)();
}

template <class F>
inline auto in_scope(const Subscriber &subscriber, F &&fn) -> decltype(std::forward<F>(fn)()) {
  _::Activation guard(subscriber);
  return std::forward<F>(fn)();
}

#else

inline Span span(const Metadata &, Text, std::initializer_list<Field> = {}) {
  return Span();
}

inline Span span(Text, std::initializer_list<Field> = {}) {
  return Span();
}

template <class F> inline auto Span::in_scope(F &&fn) const -> decltype(std::forward<F>(fn)()) {
  return std::forward<F>(fn)();
}

template <class F>
inline auto in_scope(const Subscriber &subscriber, F &&fn) -> decltype(std::forward<F>(fn)()) {
  _::Activation guard(subscriber);
  return std::forward<F>(fn)();
}

#endif

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_SPAN_H
