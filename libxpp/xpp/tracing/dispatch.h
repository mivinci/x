/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_DISPATCH_H
#define XPP_TRACING_DISPATCH_H

#include <cstdint>
#include <initializer_list>
#include <type_traits>
#include <utility>

#include <xpp/tracing/span.h>

#include <x/base/time.h>

namespace xpp {
namespace tracing {

inline void event(const Metadata &metadata, Text message,
                  std::initializer_list<Field> fields = {}) {
  const Subscriber subscriber = current();
  if (!subscriber) return;
  const Event record(metadata, message, tracing::fields(fields), xWallMs() * 1000000);
  subscriber.event(record, current_context());
}

inline void trace(Text message, std::initializer_list<Field> fields = {}) {
  event(Metadata(Level::Trace), message, fields);
}

inline void debug(Text message, std::initializer_list<Field> fields = {}) {
  event(Metadata(Level::Debug), message, fields);
}

inline void info(Text message, std::initializer_list<Field> fields = {}) {
  event(Metadata(Level::Info), message, fields);
}

inline void warn(Text message, std::initializer_list<Field> fields = {}) {
  event(Metadata(Level::Warn), message, fields);
}

inline void error(Text message, std::initializer_list<Field> fields = {}) {
  event(Metadata(Level::Error), message, fields);
}

inline bool enabled(const Metadata &metadata) {
  const Subscriber subscriber = current();
  return subscriber && subscriber.enabled(metadata);
}

namespace _ {

inline CallsiteCache &callsite_cache(const void *key) noexcept {
  static thread_local CallsiteCache caches[16];
  const uintptr_t                   address = reinterpret_cast<uintptr_t>(key);
  const size_t index = static_cast<size_t>((address >> 4) ^ (address >> 9)) & 15u;
  return caches[index];
}

inline void emit_cached(const Subscriber &subscriber, const Metadata &metadata,
                        CallsiteCache &cache, Text message,
                        std::initializer_list<Field> fields = {}) {
  const Event record(metadata, message, tracing::fields(fields), xWallMs() * 1000000);
  subscriber.event(record, current_context(), cache);
}

} // namespace _

/// A stable event source with a thread-local filter and delivery route.
/// Metadata text is borrowed and must outlive this object.
class Callsite {
public:
  explicit Callsite(Level level, const char *file = nullptr, uint32_t line = 0,
                    Text target = Text()) noexcept
      : m_metadata(level, target, file, line) {}

  bool enabled() const {
    const Subscriber subscriber = current();
    return subscriber && subscriber.enabled(m_metadata, _::callsite_cache(this));
  }

  void emit(Text message, std::initializer_list<Field> fields = {}) const {
    const Subscriber subscriber = current();
    if (!subscriber) return;
    _::emit_cached(subscriber, m_metadata, _::callsite_cache(this), message, fields);
  }

  template <class F> auto if_enabled(F &&fn) -> decltype(std::forward<F>(fn)(*this)) {
    static_assert(!std::is_reference<decltype(std::forward<F>(fn)(*this))>::value,
                  "Callsite::if_enabled requires a value return type");
    if (enabled()) return std::forward<F>(fn)(*this);
    return decltype(std::forward<F>(fn)(*this))();
  }

  template <class F> auto if_enabled(F &&fn) const -> decltype(std::forward<F>(fn)(*this)) {
    static_assert(!std::is_reference<decltype(std::forward<F>(fn)(*this))>::value,
                  "Callsite::if_enabled requires a value return type");
    if (enabled()) return std::forward<F>(fn)(*this);
    return decltype(std::forward<F>(fn)(*this))();
  }

  const Metadata &metadata() const noexcept {
    return m_metadata;
  }
  Level level() const noexcept {
    return m_metadata.level;
  }
  Text target() const noexcept {
    return m_metadata.target;
  }
  const char *file() const noexcept {
    return m_metadata.file;
  }
  uint32_t line() const noexcept {
    return m_metadata.line;
  }

private:
  Metadata m_metadata;
};

} // namespace tracing
} // namespace xpp

#define XPP_TRACING_DETAIL_LOG(level, ...)                                                         \
  do {                                                                                             \
    static const ::xpp::tracing::Metadata xpp_tracing_detail_metadata((level), nullptr, __FILE__,  \
                                                                      __LINE__);                   \
    static thread_local ::xpp::tracing::_::CallsiteCache xpp_tracing_detail_cache;                 \
    const ::xpp::tracing::Subscriber xpp_tracing_detail_subscriber = ::xpp::tracing::current();    \
    if (xpp_tracing_detail_subscriber && xpp_tracing_detail_subscriber.enabled(                    \
                                           xpp_tracing_detail_metadata, xpp_tracing_detail_cache)) \
      ::xpp::tracing::_::emit_cached(xpp_tracing_detail_subscriber, xpp_tracing_detail_metadata,   \
                                     xpp_tracing_detail_cache, __VA_ARGS__);                       \
  } while (false)

#define XPP_LOG_TRACE(...) XPP_TRACING_DETAIL_LOG(::xpp::tracing::Level::Trace, __VA_ARGS__)
#define XPP_LOG_DEBUG(...) XPP_TRACING_DETAIL_LOG(::xpp::tracing::Level::Debug, __VA_ARGS__)
#define XPP_LOG_INFO(...)  XPP_TRACING_DETAIL_LOG(::xpp::tracing::Level::Info, __VA_ARGS__)
#define XPP_LOG_WARN(...)  XPP_TRACING_DETAIL_LOG(::xpp::tracing::Level::Warn, __VA_ARGS__)
#define XPP_LOG_ERROR(...) XPP_TRACING_DETAIL_LOG(::xpp::tracing::Level::Error, __VA_ARGS__)

#if X_TRACING
#define XPP_SPAN(...) ::xpp::tracing::span(__VA_ARGS__)
#else
#define XPP_SPAN(...) ::xpp::tracing::Span()
#endif

#endif // XPP_TRACING_DISPATCH_H
