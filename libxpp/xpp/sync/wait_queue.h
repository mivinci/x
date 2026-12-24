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

#include <utility>

#include <xpp/option.h>
#include <xpp/promise_waker.h>

#include <x/base/list.h>

namespace xpp {
namespace sync {
namespace _ {

/// Base of a queued operation. Its address stays fixed while it is linked.
struct Waiter : xList {
  Waiter()                          = default;
  Waiter(const Waiter &)            = delete;
  Waiter &operator=(const Waiter &) = delete;

  Option<PromiseWaker> waker; // Present exactly while linked.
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
    if (!replaced) xListAddTail(&m_list, &entry);
    entry.waker = std::move(waker);
    return replaced;
  }

  /// Unlink a waiter and return its waker, or none if it already left.
  Option<PromiseWaker> take(W &entry) {
    if (!entry.waker) return none;
    xListDel(&entry);
    return entry.waker.take();
  }

private:
  xList m_list;
};

} // namespace _
} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_WAIT_QUEUE_H
