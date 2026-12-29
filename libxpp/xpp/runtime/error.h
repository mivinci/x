/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RUNTIME_ERROR_H
#define XPP_RUNTIME_ERROR_H

#include <cstdint>

namespace xpp {

/// Runtime startup failures. A failed build releases all started workers
/// before returning the error to the caller.
enum class RuntimeError : uint8_t {
  InvalidArgument,
  CapacityOverflow,
  OutOfMemory,
  ThreadStartFailed,
  EventLoopFailed
};

inline const char *runtime_error_message(RuntimeError error) noexcept {
  switch (error) {
  case RuntimeError::InvalidArgument:
    return "runtime worker and queue limits must be positive";
  case RuntimeError::CapacityOverflow:
    return "runtime worker or queue limit exceeds storage capacity";
  case RuntimeError::OutOfMemory:
    return "runtime allocation failed";
  case RuntimeError::ThreadStartFailed:
    return "runtime worker startup failed";
  case RuntimeError::EventLoopFailed:
    return "runtime event loop setup failed";
  }
  return "unknown runtime startup error";
}

} // namespace xpp

#endif // XPP_RUNTIME_ERROR_H
