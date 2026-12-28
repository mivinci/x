/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SERVICE_ERROR_H
#define XPP_SERVICE_ERROR_H

#include <cstdint>
#include <utility>

#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/result.h>
#include <xpp/void.h>

namespace xpp {

// The numeric values also identify failures in service.end trace records.
enum class ServiceErrorKind : uint8_t {
  Handler     = 1,
  Overloaded  = 2,
  TimedOut    = 3,
  RateLimited = 4,
  CircuitOpen = 5
};

/// A policy rejection or the original application error. Runtime failures
/// propagate through the promise and can be caught with into_result().
template <class E = void> class ServiceError {
public:
  explicit ServiceError(ServiceErrorKind kind) : m_kind(kind) {
    XPP_ASSERT(kind != ServiceErrorKind::Handler, "a handler error requires a cause");
  }

  static ServiceError handler(E error) {
    return ServiceError(err, std::move(error));
  }

  ServiceErrorKind kind() const noexcept {
    return m_kind;
  }

  /// Requires kind() == ServiceErrorKind::Handler.
  const E &cause() const & {
    return m_error.unwrap();
  }

  E &&cause() && {
    return std::move(m_error).unwrap();
  }

private:
  ServiceError(Err, E &&error) : m_kind(ServiceErrorKind::Handler), m_error(std::move(error)) {}

  ServiceErrorKind m_kind;
  Option<E>        m_error;
};

template <> class ServiceError<void> {
public:
  explicit ServiceError(ServiceErrorKind kind) : m_kind(kind) {
    XPP_ASSERT(kind != ServiceErrorKind::Handler, "a handler error requires a cause");
  }

  ServiceErrorKind kind() const noexcept {
    return m_kind;
  }

private:
  ServiceErrorKind m_kind;
};

template <class T, class E = void> using ServiceResult = Result<T, ServiceError<E>>;

namespace _ {

template <class T> struct ServiceOutput {
  using Type = ServiceResult<T>;
  static Type convert(T &&value) {
    return Type(ok, std::move(value));
  }
};

template <> struct ServiceOutput<void> {
  using Type = ServiceResult<void>;
  static Type convert(Void) {
    return Type(ok);
  }
};

template <class T, class E> struct ServiceOutput<Result<T, E>> {
  using Type = ServiceResult<T, E>;
  static Type convert(Result<T, E> &&value) {
    return std::move(value).map_err(&ServiceError<E>::handler);
  }
};

// A service can itself be an endpoint. Preserve its policy errors and
// application error type across the outer boundary.
template <class T, class E> struct ServiceOutput<ServiceResult<T, E>> {
  using Type = ServiceResult<T, E>;
  static Type convert(Type &&value) {
    return std::move(value);
  }
};

} // namespace _
} // namespace xpp

#endif // XPP_SERVICE_ERROR_H
