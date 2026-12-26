/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_WORK_CONTEXT_H
#define XPP_TRACING_WORK_CONTEXT_H

#if X_TRACING
#include <xpp/own.h>

namespace xpp {
namespace tracing {
namespace _ {

// A worker captures its tracing scope without seeing Subscriber or Promise.
struct WorkContext {
  virtual ~WorkContext()                              = default;
  virtual void invoke(void (*run)(void *), void *arg) = 0;
};

using CaptureWork = Own<WorkContext> (*)();

// Once installed by a tracing scope this remains cheap to query. Capture
// still returns null when no explicit scope is active on this thread.
inline CaptureWork &work_capture() {
  static thread_local CaptureWork hook = nullptr;
  return hook;
}

inline Own<WorkContext> capture_work_context();

} // namespace _
} // namespace tracing
} // namespace xpp
#endif

#endif // XPP_TRACING_WORK_CONTEXT_H
