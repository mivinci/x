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

#include <xpp/sync/rwlock.h>

namespace xpp {
namespace sync {

/// Copies share a value constructed in place. Use the exclusive path of
/// RwLock for the same queuing, handoff and cancellation rules.
template <class T> class Mutex {
public:
  using Guard = typename RwLock<T>::WriteGuard;

  Mutex() = default;

  template <
    class First, class... Rest,
    class = typename std::enable_if<!std::is_same<typename std::decay<First>::type, Mutex>::value &&
                                    std::is_constructible<T, First, Rest...>::value>::type>
  explicit Mutex(First &&first, Rest &&...rest)
      : m_lock(std::forward<First>(first), std::forward<Rest>(rest)...) {}

  /// Wait for exclusive access in first-poll order.
  Promise<Guard> lock() const {
    return m_lock.write();
  }

  /// Return none if another guard or a selected waiter owns the lock.
  Option<Guard> try_lock() const {
    return m_lock.try_write();
  }

private:
  RwLock<T> m_lock;
};

} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_MUTEX_H
