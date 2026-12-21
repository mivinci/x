/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * xpp::sys::Mutex<T> owns a value and protects it with a thread mutex.
 * Both lock() and a successful try_lock() give access through a guard.
 *
 *   Mutex<int> m(0);
 *   {
 *     auto g = m.lock();
 *     *g = 42;          // access through guard
 *   }                    // guard drops, mutex unlocked
 *
 * Keep the guard scoped to the shared state transition. Release it
 * before polling another operation or calling user code.
 */

#ifndef XPP_SYS_MUTEX_H
#define XPP_SYS_MUTEX_H

#include <utility>

#include <xpp/option.h>
#include <xpp/sys/internal.h>

namespace xpp {
namespace sys {

/**
 * @brief RAII guard returned by Mutex<T>::lock() and successful try_lock() calls.
 *
 * Provides operator* and operator-> to access the protected data.
 * When the guard is destroyed, the mutex is unlocked.
 */
template <typename T> class MutexGuard {
public:
  MutexGuard(MutexGuard &&) noexcept            = default;
  MutexGuard &operator=(MutexGuard &&) noexcept = default;
  MutexGuard(const MutexGuard &)                = delete;
  MutexGuard &operator=(const MutexGuard &)     = delete;

  T *operator->() noexcept {
    return m_data;
  }
  const T *operator->() const noexcept {
    return m_data;
  }
  T &operator*() noexcept {
    return *m_data;
  }
  const T &operator*() const noexcept {
    return *m_data;
  }

private:
  template <typename U> friend class Mutex;
  T      *m_data;
  _::Lock m_lock;

  MutexGuard(T *data, _::Lock lock) : m_data(data), m_lock(std::move(lock)) {}
};

/**
 * @brief A mutual exclusion primitive that owns its data.
 *
 * @tparam T The protected data, constructed in place. Moving a guard
 *           transfers the lock and leaves T in place.
 *
 * @see MutexGuard
 */
template <typename T> class Mutex {
public:
  template <typename... Args>
  explicit Mutex(Args &&...args) : m_data(std::forward<Args>(args)...) {}

  /**
   * @brief Acquire the mutex, blocking the calling thread on contention.
   * Release the guard before suspending an asynchronous task.
   * @return A MutexGuard providing access to the protected data.
   */
  MutexGuard<T> lock() {
    return MutexGuard<T>(&m_data, _::Lock(m_mutex));
  }

  /**
   * @brief Try to acquire the mutex without blocking.
   * @return Some(guard) if acquired, none otherwise.
   */
  xpp::Option<MutexGuard<T>> try_lock() {
    _::Lock lock(m_mutex, std::try_to_lock);
    if (!lock) return xpp::none;
    return xpp::some(MutexGuard<T>(&m_data, std::move(lock)));
  }

private:
  T        m_data;
  _::Mutex m_mutex;
};

} // namespace sys
} // namespace xpp

#endif // XPP_SYS_MUTEX_H
