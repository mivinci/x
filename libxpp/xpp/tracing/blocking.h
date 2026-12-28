/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_BLOCKING_H
#define XPP_TRACING_BLOCKING_H

#if X_TRACING
#include <cstdint>
#include <utility>

#include <xpp/scheduler.h>
#include <xpp/tracing/context.h>

#include <x/base/trace.h>

namespace xpp {
namespace _ {

class BlockingTrace {
public:
  BlockingTrace() noexcept                        = default;
  BlockingTrace(BlockingTrace &&) noexcept        = default;
  BlockingTrace(const BlockingTrace &)            = delete;
  BlockingTrace &operator=(const BlockingTrace &) = delete;

  // Capture before handing the job to the pool. The snapshot owns the span
  // and the subscriber backing the native sink through publication.
  void submit(const RuntimeTrace *runtime) noexcept {
    m_snapshot = tracing::_::snapshot();
    if (!m_snapshot.subscriber)
      m_snapshot.subscriber = runtime ? runtime->subscriber() : tracing::current();
    if (!m_snapshot.subscriber) return;

    const auto span = m_snapshot.span.context();
    m_native        = tracing::_::native_context(m_snapshot.subscriber, span.trace_id, span.span_id,
                                                 xTraceCurrent().task_id);
    if (!m_native.sink) return;
    m_subject = xTraceNextId();
    emit(xTraceKind_WorkSubmit);
  }

  // Keep the job alive and release pool locks before entering or leaving
  // the span. Layer callbacks can submit more work.
  template <class Func> auto run(Func &&fn) const -> decltype(std::forward<Func>(fn)()) {
    if (!m_snapshot.subscriber) return std::forward<Func>(fn)();
    tracing::_::TaskActivation activation(&m_snapshot, m_native);
    emit(xTraceKind_WorkBegin);
    struct End {
      const BlockingTrace &trace;
      ~End() {
        trace.emit(xTraceKind_WorkEnd);
      }
    } end{*this};
    return std::forward<Func>(fn)();
  }

  // Queued cancellation and rejection skip run and publish from the caller.
  void publish(uint64_t value = 0) const noexcept {
    emit(xTraceKind_WorkPublish, value);
  }

private:
  void emit(xTraceKind kind, uint64_t value = 0) const noexcept {
    X_TRACE_AT(m_native, kind, m_subject, value);
  }

  tracing::_::Snapshot m_snapshot;
  xTraceContext        m_native  = {};
  uint64_t             m_subject = 0;
};

} // namespace _
} // namespace xpp
#endif // X_TRACING

#endif // XPP_TRACING_BLOCKING_H
