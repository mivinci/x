/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * error.h - Failures reported by the async runtime.
 */

#ifndef XPP_PROMISE_ERROR_H
#define XPP_PROMISE_ERROR_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

#include <xpp/compiler.h>
#include <xpp/panic.h>

namespace xpp {

/// Runtime failures exposed by Promise::into_result(). A domain error
/// returned by the operation remains part of the successful payload.
enum class AsyncError : uint8_t {
  Cancelled,
  ExecutorClosed,
  WorkPoolFull,
  OutOfMemory,
  SubmissionFailed
};

#if XPP_HAS_EXCEPTIONS
/// A task was aborted or its owning loop shut down before completion.
struct TaskCancelled : std::exception {
  const char *what() const noexcept override {
    return "xpp task cancelled";
  }
};

/// The target executor had stopped accepting submissions.
struct ExecutorClosed : std::exception {
  const char *what() const noexcept override {
    return "xpp executor closed";
  }
};

/// All worker slots and the bounded waiting queue are occupied.
struct WorkPoolFull : std::exception {
  const char *what() const noexcept override {
    return "xpp work pool full";
  }
};
#endif

namespace _ {

#if XPP_HAS_EXCEPTIONS

// Task groups distinguish their own deadline and an aborted join from
// a user reporting TaskCancelled.
struct CancelledJoin final : TaskCancelled {};
struct ScopeExpired  final : TaskCancelled {};

using Failure = std::exception_ptr;

struct SubmissionFailed final : std::runtime_error {
  using std::runtime_error::runtime_error;
};

inline Failure current_failure() noexcept {
  return std::current_exception();
}

inline Failure submission_failure(const char *message) {
  return std::make_exception_ptr(SubmissionFailed(message));
}

inline Failure contract_failure(const char *message) {
  return std::make_exception_ptr(std::logic_error(message));
}

inline Failure cancelled_join() {
  return std::make_exception_ptr(CancelledJoin());
}

inline Failure scope_expired() {
  return std::make_exception_ptr(ScopeExpired());
}

inline bool is_cancelled_join(const Failure &failure) {
  try {
    std::rethrow_exception(failure);
  } catch (const CancelledJoin &) {
    return true;
  } catch (...) {
    return false;
  }
}

inline Failure async_failure(AsyncError code) {
  switch (code) {
  case AsyncError::Cancelled:
    return std::make_exception_ptr(TaskCancelled());
  case AsyncError::ExecutorClosed:
    return std::make_exception_ptr(ExecutorClosed());
  case AsyncError::WorkPoolFull:
    return std::make_exception_ptr(WorkPoolFull());
  case AsyncError::OutOfMemory:
    return std::make_exception_ptr(std::bad_alloc());
  case AsyncError::SubmissionFailed:
    return submission_failure("xpp submission failed");
  }
  XPP_UNREACHABLE();
}

#else

// Only static diagnostics are stored. A rejection can outlive its producer,
// and cancelling a whole task tree must not allocate exception objects.
struct Failure {
  enum Origin : uint8_t {
    Async,
    Join,
    Deadline,
    // Only the enclosing operation that requested termination may consume
    // this failure. A checked child must not resume its continuation.
    Stop,
    Contract
  };

  Failure(std::nullptr_t = nullptr) noexcept : identity(0) {}
  Failure(AsyncError code, const char *message, Origin origin = Async) noexcept
      : message(message), code(code), origin(origin),
        identity(origin == Join ? 0 : next_identity()) {}

  explicit operator bool() const noexcept {
    return message != nullptr;
  }

  bool operator!=(const Failure &other) const noexcept {
    return identity != other.identity || message != other.message;
  }

  // Copies through successive joins represent one failure. A separate
  // rejection with the same diagnostic still needs its own report. Aborted
  // joins bypass failure selection and need no identifier.
  static uint64_t next_identity() noexcept {
    static std::atomic<uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
  }

  const char *message = nullptr;
  AsyncError  code    = AsyncError::Cancelled;
  Origin      origin  = Async;
  uint64_t    identity : 48; // Keep the failure in two words on 64-bit targets.
};

inline Failure current_failure() noexcept {
  // Only catch blocks and coroutine unhandled_exception() call this.
  XPP_PANIC("unexpected exception in a build without exception handling");
}

inline Failure submission_failure(const char *message) noexcept {
  return {AsyncError::SubmissionFailed, message};
}

inline Failure contract_failure(const char *message) noexcept {
  return {AsyncError::SubmissionFailed, message, Failure::Contract};
}

inline Failure cancelled_join() noexcept {
  return {AsyncError::Cancelled, "xpp task cancelled", Failure::Join};
}

inline Failure scope_expired() noexcept {
  return {AsyncError::Cancelled, "xpp scope deadline expired", Failure::Deadline};
}

inline bool is_cancelled_join(const Failure &failure) noexcept {
  return failure.origin == Failure::Join;
}

inline Failure async_failure(AsyncError code) noexcept {
  switch (code) {
  case AsyncError::Cancelled:
    return {code, "xpp task cancelled"};
  case AsyncError::ExecutorClosed:
    return {code, "xpp executor closed"};
  case AsyncError::WorkPoolFull:
    return {code, "xpp work pool full"};
  case AsyncError::OutOfMemory:
    return {code, "xpp out of memory"};
  case AsyncError::SubmissionFailed:
    return submission_failure("xpp submission failed");
  }
  XPP_UNREACHABLE();
}

#endif

} // namespace _
} // namespace xpp

#endif // XPP_PROMISE_ERROR_H
