/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_WORK_CAPTURE_H
#define XPP_TRACING_WORK_CAPTURE_H

#if X_TRACING
#include <cstdint>
#include <new>
#include <utility>

#include <xpp/own.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/span.h>
#include <xpp/tracing/work_context.h>

#include <x/base/trace.h>

namespace xpp {
namespace tracing {
namespace _ {

class WorkContextImpl final : public WorkContext {
public:
  WorkContextImpl(Snapshot snapshot, uint64_t task_id)
      : m_snapshot(std::move(snapshot)), m_task_id(task_id) {}

  void invoke(void (*run)(void *), void *arg) override {
    TaskActivation activation(m_snapshot, m_task_id);
    run(arg);
  }

private:
  Snapshot m_snapshot;
  uint64_t m_task_id;
};

inline Own<WorkContext> capture_work_context() {
  Snapshot trace = snapshot();
  if (!trace.subscriber && !trace.span) trace.subscriber = current();
  if (!trace.subscriber && !trace.span) return nullptr;
  auto *context = new (std::nothrow) WorkContextImpl(std::move(trace), xTraceCurrent().task_id);
  if (!check_allocation(context != nullptr)) return nullptr;
  return Own<WorkContext>(context);
}

} // namespace _
} // namespace tracing
} // namespace xpp
#endif

#endif // XPP_TRACING_WORK_CAPTURE_H
