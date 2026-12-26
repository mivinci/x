/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_WORK_CONTEXT_H
#define XPP_TRACING_WORK_CONTEXT_H

#include <memory>

#if X_TRACING
namespace xpp {
namespace tracing {
namespace _ {

// A worker captures its tracing scope without seeing Subscriber or Promise.
struct WorkContext {
  virtual ~WorkContext()                              = default;
  virtual void invoke(void (*run)(void *), void *arg) = 0;
};

using CaptureWork = std::unique_ptr<WorkContext> (*)();

// Once installed by a tracing scope this remains cheap to query. Capture
// still returns null when no explicit scope is active on this thread.
inline CaptureWork &work_capture() {
  static thread_local CaptureWork hook = nullptr;
  return hook;
}

inline std::unique_ptr<WorkContext> capture_work_context();

} // namespace _
} // namespace tracing
} // namespace xpp
#endif

#endif // XPP_TRACING_WORK_CONTEXT_H
