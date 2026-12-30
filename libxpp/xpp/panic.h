/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * panic.h - Fatal-error mechanism for libx++.
 *
 * Provides XPP_PANIC / XPP_ASSERT / XPP_DEBUG_ASSERT macros for reporting
 * unrecoverable contract violations (e.g. unwrap() on a None Option).
 *
 * Panics print the message to stderr and terminate the process. For
 * recoverable errors, use Result<T, E> instead — panics are for bugs,
 * not for runtime conditions the caller is expected to handle.
 *
 * C++11-compatible.
 */

#ifndef XPP_PANIC_H
#define XPP_PANIC_H

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <utility>

#include <xpp/compiler.h>

#if XPP_HAS_EXCEPTIONS
// XPP_THROW_AS instantiates the standard error types only in this mode.
#include <exception>
#include <stdexcept>
#endif

#if defined(XPP_USE_XLOG) && XPP_USE_XLOG
#include <x/base/log.h>
#endif

namespace xpp {

/// A terminal handler for unchecked xpp errors. The message is borrowed
/// for this call. A handler can run on any thread and must not return.
using ThrowHandler = void (*)(const char *message, const char *file, int line);

namespace _ {

inline std::atomic<ThrowHandler> &throw_handler() noexcept {
  static std::atomic<ThrowHandler> handler{nullptr};
  return handler;
}

inline void notify_throw(const char *message, const char *file, int line) noexcept {
  if (auto handler = throw_handler().load(std::memory_order_acquire)) {
    handler(message, file, line);
    std::abort();
  }
}

/**
 * @brief Dispatch a panic message and terminate the process.
 *
 * Pass the file name and stringified condition as data, so even a modulo
 * expression in an assertion cannot become a printf format directive.
 * The runtime target enables libx's fatal logger and backtrace.
 *
 * Prefer the XPP_PANIC / XPP_ASSERT macros over calling this directly.
 * The printf-format attribute (where supported) lets the compiler
 * type-check the fmt/args pairing at every macro use site.
 */
XPP_NORETURN
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 4, 5)))
#endif
inline void
do_panic(const char *file, int line, const char *condition, const char *fmt, ...) {
#if defined(XPP_USE_XLOG) && XPP_USE_XLOG
  char message[XLOG_BUF_SIZE] = {};
#else
  char message[512] = {};
#endif
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(message, sizeof(message), fmt, ap);
  va_end(ap);
  notify_throw(message, file, line);
#if defined(XPP_USE_XLOG) && XPP_USE_XLOG
  if (condition)
    xLog(true, "panic at %s:%d: assertion failed: %s — %s", file, line, condition, message);
  else
    xLog(true, "panic at %s:%d: %s", file, line, message);
#else
  if (condition)
    std::fprintf(stderr, "panic at %s:%d: assertion failed: %s — %s\n", file, line, condition,
                 message);
  else
    std::fprintf(stderr, "panic at %s:%d: %s\n", file, line, message);
  std::fflush(stderr);
#endif
  std::abort();
}

XPP_NORETURN inline void unhandled_error(const char *message, const char *file, int line) {
  do_panic(file, line, nullptr, "%s", message);
}

#if XPP_HAS_EXCEPTIONS
template <class Error>
XPP_NORETURN inline void throw_error(Error &&error, const char *file, int line) {
  notify_throw(error.what(), file, line);
  throw std::forward<Error>(error);
}
#endif

} // namespace _

/// Replace the process-wide handler and return the previous one. Passing
/// nullptr restores typed throws when enabled and a panic otherwise.
inline ThrowHandler set_throw_handler(ThrowHandler handler) noexcept {
  return _::throw_handler().exchange(handler, std::memory_order_acq_rel);
}

} // namespace xpp

// Keep exception constructors and their allocations out of the default
// build, including on the terminal error path.
#if XPP_HAS_EXCEPTIONS
#define XPP_THROW(error, message) ::xpp::_::throw_error((error), __FILE__, __LINE__)
#else
#define XPP_THROW(error, message) ::xpp::_::unhandled_error((message), __FILE__, __LINE__)
#endif
#define XPP_THROW_AS(type, message) XPP_THROW(type(message), message)

/**
 * @brief Unconditionally panic with a printf-style message.
 *
 * The format string is prefixed with "panic at <file>:<line>: " at the
 * call site, so the final output looks like:
 *   panic at foo.cpp:42: idx 7 out of range (size=4)
 *
 * Usage:
 *   if (bad_state) XPP_PANIC("invariant X violated");
 *   XPP_PANIC("idx %zu out of range (size=%zu)", idx, size);
 */
#define XPP_PANIC(...) ::xpp::_::do_panic(__FILE__, __LINE__, nullptr, __VA_ARGS__)

/**
 * @brief Runtime assertion. Panics if @p cond is false.
 *
 * Always evaluated, even in release builds. Use for public-API contract
 * checks whose failure must not be silently ignored (e.g. Option::unwrap).
 *
 * Accepts printf-style fmt + args; the expanded message includes the
 * stringified condition, so panic output looks like:
 *   panic at foo.cpp:42: assertion failed: idx < size — idx=7 size=4
 *
 * Usage:
 *   XPP_ASSERT(idx < size, "index out of range");
 *   XPP_ASSERT(idx < size, "idx=%zu size=%zu", idx, size);
 */
#define XPP_ASSERT(cond, ...)                                                              \
  do {                                                                                     \
    if (XPP_UNLIKELY(!(cond))) ::xpp::_::do_panic(__FILE__, __LINE__, #cond, __VA_ARGS__); \
  } while (0)

/**
 * @brief Debug-only assertion. Compiled out when XPP_DEBUG is 0.
 *
 * Use for internal invariants on hot paths, or for *Unchecked() APIs
 * where the caller has already promised the precondition.
 *
 * Usage:
 *   XPP_DEBUG_ASSERT(m_has_value, "internal: Option storage uninitialized");
 *   XPP_DEBUG_ASSERT(idx < size, "idx=%zu size=%zu", idx, size);
 */
#if XPP_DEBUG
#define XPP_DEBUG_ASSERT(cond, ...) XPP_ASSERT(cond, __VA_ARGS__)
#else
#define XPP_DEBUG_ASSERT(cond, ...) ((void)0)
#endif

#endif // XPP_PANIC_H
