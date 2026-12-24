/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * mutex.h - An asynchronous FIFO mutex that owns its protected value.
 */

#ifndef XPP_SYNC_MUTEX_H
#define XPP_SYNC_MUTEX_H

#include <type_traits>
#include <utility>

#include <xpp/sync/condvar.h>
#include <xpp/sync/rwlock.h>

namespace xpp {
namespace sync {

/// Copies share a value constructed in place. Use the exclusive path of
/// RwLock for the same queuing, handoff and cancellation rules.
template <class T> class Mutex {
  using State  = _::MutexState<T>;
  using Access = _::MutexAccess<T>;

public:
  using Guard = typename Access::Guard;

  Mutex() : m_state(Arc<State>::make()) {}

  template <
    class First, class... Rest,
    class = typename std::enable_if<!std::is_same<typename std::decay<First>::type, Mutex>::value &&
                                    std::is_constructible<T, First, Rest...>::value>::type>
  explicit Mutex(First &&first, Rest &&...rest)
      : m_state(Arc<State>::make_in(GlobalAllocator{}, std::forward<First>(first),
                                    std::forward<Rest>(rest)...)) {}

  /// Wait for exclusive access in first-poll order.
  Promise<Guard> lock() const {
    return Access::acquire(m_state);
  }

  /// Return none if another guard or a selected waiter owns the lock.
  Option<Guard> try_lock() const {
    return Access::try_acquire(m_state);
  }

  /// Wait for the lock, then call fn(T &) synchronously. The lock is released
  /// before the result or exception reaches the caller. fn returns void or an
  /// owned value, never a reference or a promise.
  template <class Func>
  auto with_lock(Func &&fn) const -> Promise<typename Access::template Output<Func>> {
    return Access::with(m_state, std::forward<Func>(fn));
  }

  /// Create a condition on the protected value. The predicate runs on every
  /// unlock while the condition has waiters. It may read only the value and
  /// immutable configuration captured by value: a change to anything else
  /// does not wake waiters. Keep adjustable settings in the value itself.
  template <class Func> Condvar<T> condvar(Func &&predicate) const {
    static_assert(_::IsWakePredicate<T, typename std::decay<Func>::type>::value,
                  "a condition needs `bool` or `Wake` operator()(const T &) const noexcept");
    return Condvar<T>::make(m_state, std::forward<Func>(predicate));
  }

private:
  Arc<State> m_state;
};

} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_MUTEX_H
