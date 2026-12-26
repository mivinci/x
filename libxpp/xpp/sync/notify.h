/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * notify.h - xpp::sync::Notify: reusable multi-waiter notification primitive.
 *
 * Use for waking coroutines that are waiting on some condition. Unlike
 * oneshot, Notify can be reused.
 *
 * When a notify arrives before a waiter is registered (as in the
 * cross-thread case where a worker notifies before the event-loop
 * coroutine calls notified()), the notification is accumulated as a
 * pending count. A subsequent call to notified() will consume it and
 * resolve immediately without registering a waiter.
 *
 * Mirrors tokio::sync::Notify: AtomicUsize(state|count) outside the
 * mutex with Mutex<WaitList> protecting only the waiter list.
 */

#ifndef XPP_SYNC_NOTIFY_H
#define XPP_SYNC_NOTIFY_H

#include <cstddef>
#include <new>
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/sys/internal.h>
#include <xpp/sys/mutex.h>
#include <xpp/vec.h>

#include <x/base/list.h>

namespace xpp {
namespace sync {

namespace _ {

// Channel readiness lives in the channel itself (a cursor or a version).
// Register while still holding the channel lock. Updates wake every current
// listener without accumulating permits for future receives.
class WaitList {
public:
  WaitList() {
    xListInit(&m_list);
  }

  struct Listener : xList {
    Listener()                            = default;
    Listener(const Listener &)            = delete;
    Listener &operator=(const Listener &) = delete;

    ~Listener() {
      if (!owner) return;
      sys::_::Lock guard(owner->m_mutex);
      if (waker) xListDel(this);
    }

    WaitList            *owner = nullptr;
    Option<PromiseWaker> waker;
  };

  void listen(Listener &listener, const PromiseContext &cx) {
    const auto   &waker = cx.waker();
    sys::_::Lock  guard(m_mutex);
    listener.owner = this;
    if (!listener.waker) xListAddTail(&m_list, &listener);
    listener.waker = waker;
  }

  void wake_all() {
    Vec<PromiseWaker> wakes;
    {
      sys::_::Lock guard(m_mutex);
      // Allocate before unlinking anything so a failed allocation leaves
      // every listener registered. Cancellation can free it after unlock.
      size_t count = 0;
      xList *item;
      xListForEach(item, &m_list) {
        ++count;
      }
      if (wakes.try_reserve(count).is_err()) XPP_THROW(std::bad_alloc(), "xpp out of memory");
      while (!xListEmpty(&m_list)) {
        auto *listener = static_cast<Listener *>(m_list.next);
        xListDel(listener);
        wakes.push_unchecked(listener->waker.take().unwrap());
      }
    }
    for (auto &waker : wakes)
      waker.wake();
  }

private:
  sys::_::Mutex  m_mutex;
  xList          m_list;
};

// Poll the same predicate again after every wake. The callable keeps the
// channel alive until its listener has unlinked, including on cancellation.
template <class T, class Check> Promise<T> wait_for(Check check) {
  struct Node final : xpp::_::PromiseNode<T> {
    explicit Node(Check &&fn) : check(std::move(fn)) {}
    Option<typename FixVoid<T>::Type> poll(const PromiseContext &cx) override {
      if (!cx.has_budget()) return none;
      unsigned before = cx.remaining_budget();
      auto     result = check(listener, cx);
      if (result) cx.completed(before);
      return result;
    }
    Check              check;
    WaitList::Listener listener;
  };
  return Promise<T>(
    xpp::_::OwnPromiseNode<T>(xpp::_::promise::allocate<Node>(nullptr, std::move(check))));
}

} // namespace _

/**
 * @brief Reusable, multi-waiter notification primitive.
 *
 * A low-level synchronization primitive used to wake one or more
 * coroutines waiting on a condition. Notify accumulates pending
 * notifications when no waiters are registered, so a subsequent
 * notified() call will resolve immediately.
 *
 * Mirrors the design of tokio::sync::Notify: an AtomicUsize for
 * the pending count and a Mutex-protected wait list.
 *
 */
class Notify {
public:
  Notify() = default;

  /**
   * @brief Wait for the next notification, or return immediately if
   *        a pending notification already exists.
   */
  xpp::Promise<void> notified() {
    // Fast path: consume a pending notification without taking the lock.
    if (try_consume()) return xpp::resolve();

    auto g = m_waiters.lock();
    // Re-check under lock. A concurrent notify may have arrived between
    // the fast-path check and acquiring the mutex.
    if (try_consume()) return xpp::resolve();
    discard_cancelled(*g);
    auto pending = xpp::async<void>();
    if (g->try_push(std::move(pending.second)).is_err())
      XPP_THROW(std::bad_alloc(), "xpp out of memory");
    return std::move(pending.first);
  }

  /**
   * @brief Wake exactly one waiting coroutine, or accumulate a pending
   *        notification if none are waiting.
   *
   * At most one waiter is released. If no waiters are registered, the
   * notification is stored as a pending count so the next notified()
   * caller resolves immediately.
   */
  void notify_one() {
    xpp::PromiseResolver<void> r;
    {
      auto g = m_waiters.lock();
      discard_cancelled(*g);
      if (g->empty()) {
        /* Accumulate under the lock: "empty → pending++" must be atomic
         * with notified()'s "re-check pending → register waiter" on the
         * other side of this mutex. Incrementing outside the lock left a
         * window where a concurrently-registering waiter re-checked
         * pending (relaxed, no ordering), saw 0, parked — and the
         * notification sat unconsumed forever (lost wakeup). */
        m_pending.fetch_add(1, std::memory_order_release);
        return;
      }
      r = g->pop().unwrap();
    } // lock released
    r.resolve();
  }

  /**
   * @brief Wake all currently waiting coroutines.
   *
   * Every registered waiter is released. If no waiters are registered,
   * a pending notification is accumulated instead so the next
   * notified() call resolves immediately.
   */
  void notify_waiters() {
    Vec<PromiseResolver<void>> waiters;
    {
      auto g = m_waiters.lock();
      discard_cancelled(*g);
      if (g->empty()) {
        // Same reasoning as notify_one: the accumulate decision and the
        // waiter registration must be ordered by the same mutex.
        m_pending.fetch_add(1, std::memory_order_release);
      } else {
        waiters = std::move(*g);
      }
    }
    for (auto &w : waiters) {
      w.resolve();
    }
  }

private:
  static void discard_cancelled(Vec<PromiseResolver<void>> &waiters) {
    while (!waiters.empty() && !waiters.last().unwrap().is_pending())
      waiters.truncate(waiters.len() - 1);
  }

  // Another thread may also consume without the mutex. Claim exactly one
  // outstanding notification, even during the recheck under the lock.
  bool try_consume() {
    size_t pending = m_pending.load(std::memory_order_relaxed);
    while (pending) {
      if (m_pending.compare_exchange_weak(pending, pending - 1, std::memory_order_acquire,
                                          std::memory_order_relaxed))
        return true;
    }
    return false;
  }

  // TODO: replace with a lock-free linked list, and fold m_pending into
  // a single AtomicUsize with state bits, matching tokio's pattern.
  sys::Mutex<Vec<PromiseResolver<void>>> m_waiters;
  sys::_::Atomic<size_t>                 m_pending{0};
};

} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_NOTIFY_H
