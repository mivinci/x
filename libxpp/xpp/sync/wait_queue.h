/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * wait_queue.h - Internal FIFO of suspended operations.
 *
 * The queue borrows nodes embedded in pending promises. The primitive that
 * owns the queue supplies the thread lock around every call and decides who
 * gets the resource. Wakers leave the queue by value: wake or drop them
 * after unlocking, since either can run foreign code.
 */

#ifndef XPP_SYNC_WAIT_QUEUE_H
#define XPP_SYNC_WAIT_QUEUE_H

#include <cstdint>
#include <utility>

#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise/waker.h>

#include <x/base/list.h>

#ifndef X_TRACING
#define X_TRACING 0
#endif

#if X_TRACING
#include <x/base/trace.h>
#endif

namespace xpp {
namespace sync {
namespace _ {

/// Base of a queued operation. Its address stays fixed while it is linked.
struct Waiter : xList {
  Waiter()                                       = default;
  Waiter(const Waiter &)                         = delete;
  Waiter              &operator=(const Waiter &) = delete;
  Option<PromiseWaker> waker; // Present exactly while linked.
#if X_TRACING
  ~Waiter() {
    clear_trace();
  }

  xTraceContext trace         = {};
  uint64_t      trace_subject = 0;

  void start_trace() {
    XPP_ASSERT(!trace.sink, "wait trace slots must be empty before registration");
    trace = xTraceCurrent();
    if (!trace.sink) return;
    trace_subject = xTraceNextId();
    xTraceRetain(trace);
    X_TRACE_AT(trace, xTraceKind_SyncWait, trace_subject, 0);
  }

  bool stop_trace(xTraceKind kind) {
    if (!trace.sink) return false;
    X_TRACE_AT(trace, kind, trace_subject, 0);
    clear_trace();
    return true;
  }

  void clear_trace() {
    if (trace.sink) xTraceRelease(trace);
    trace         = xTraceContext{};
    trace_subject = 0;
  }
#endif
};

/// W derives from Waiter. All members require the primitive's thread lock.
template <class W> class WaitQueue {
public:
  WaitQueue() {
    xListInit(&m_list);
  }
  WaitQueue(const WaitQueue &)            = delete;
  WaitQueue &operator=(const WaitQueue &) = delete;

  bool empty() {
    return xListEmpty(&m_list);
  }

  /// The oldest waiter, or null. Valid only until the lock is released.
  W *front() {
    return empty() ? nullptr : static_cast<W *>(m_list.next);
  }

  /// The last arrival still waiting, for a barrier released by a departure.
  W *back() {
    return empty() ? nullptr : static_cast<W *>(m_list.prev);
  }

  /// Link a new waiter at the tail, or replace the waker of a linked one in
  /// place. Returns the replaced waker.
  Option<PromiseWaker> register_or_update(W &entry, PromiseWaker waker) {
    auto replaced = entry.waker.take();
    if (!replaced) {
      xListAddTail(&m_list, &entry);
#if X_TRACING
      entry.start_trace();
#endif
    }
    entry.waker = std::move(waker);
    return replaced;
  }

  /// Replace the waker of a waiter already linked in this queue without
  /// changing its position or waiting trace.
  Option<PromiseWaker> refresh(W &entry, PromiseWaker waker) {
    XPP_ASSERT(entry.waker, "refresh requires a linked waiter");
    auto replaced = entry.waker.take();
    entry.waker   = std::move(waker);
    return replaced;
  }

  /// Link a waiter moved from another queue without starting a new wait.
  /// Its original trace, including an empty one, stays unchanged.
  void register_transfer(W &entry, PromiseWaker waker) {
    XPP_ASSERT(!entry.waker, "transfer requires an unlinked waiter");
    xListAddTail(&m_list, &entry);
    entry.waker = std::move(waker);
  }

  /// Unlink a granted waiter, recording its admission before the waker is
  /// invoked on the current, possibly different, thread.
  Option<PromiseWaker> wake(W &entry) {
    auto waker = unlink(entry);
#if X_TRACING
    if (waker) entry.stop_trace(xTraceKind_SyncWake);
#endif
    return waker;
  }

  /// Unlink a pending waiter and release its saved trace before any waker
  /// destructor can execute user code.
  Option<PromiseWaker> cancel(W &entry) {
    auto waker = unlink(entry);
#if X_TRACING
    if (waker) entry.stop_trace(xTraceKind_SyncCancel);
#endif
    return waker;
  }

  /// Transfer a waiter to another queue without changing its wait identity.
  Option<PromiseWaker> transfer(W &entry) {
    return unlink(entry);
  }

private:
  Option<PromiseWaker> unlink(W &entry) {
    if (!entry.waker) return none;
    xListDel(&entry);
    return entry.waker.take();
  }

  xList m_list;
};

} // namespace _
} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_WAIT_QUEUE_H
