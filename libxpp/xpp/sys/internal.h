/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * Thread primitives shared by the runtime, channels and sys::Mutex<T>.
 * The mutex blocks the calling thread. Keep critical sections short and
 * release locks before polling a promise or calling user code.
 */

#ifndef XPP_SYS_INTERNAL_H
#define XPP_SYS_INTERNAL_H

#ifndef _WIN32
#include <sched.h>
#endif

#include <atomic>

#include <xpp/panic.h>

#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#include <x/base/thread.h>
#undef NOMINMAX
#else
#include <x/base/thread.h>
#endif

namespace xpp {
namespace sys {
namespace _ {

class ThreadId {
public:
  ThreadId() noexcept = default;

  bool is_current() const noexcept {
#ifdef _WIN32
    return m_id == GetCurrentThreadId();
#else
    return pthread_equal(m_id, pthread_self()) != 0;
#endif
  }

private:
#ifdef _WIN32
  DWORD m_id = GetCurrentThreadId();
#else
  pthread_t m_id = pthread_self();
#endif
};

inline void yield_thread() noexcept {
#ifdef _WIN32
  SwitchToThread();
#else
  sched_yield();
#endif
}

template <typename T> using Atomic = std::atomic<T>;

class Mutex {
public:
  Mutex() noexcept {
    xMutexInit(&m_mutex);
  }
  ~Mutex() {
    xMutexDestroy(&m_mutex);
  }
  Mutex(const Mutex &)            = delete;
  Mutex &operator=(const Mutex &) = delete;

  void lock() noexcept {
    xMutexLock(&m_mutex);
#ifdef _WIN32
    XPP_ASSERT(!m_locked, "recursive mutex lock");
    m_locked = true;
#endif
  }

  bool try_lock() noexcept {
    if (xMutexTryLock(&m_mutex) != 0) return false;
#ifdef _WIN32
    if (m_locked) {
      xMutexUnlock(&m_mutex);
      return false;
    }
    m_locked = true;
#endif
    return true;
  }

  void unlock() noexcept {
#ifdef _WIN32
    m_locked = false;
#endif
    xMutexUnlock(&m_mutex);
  }

private:
  friend class Condvar;

  void wait(xCond &cond) noexcept {
#ifdef _WIN32
    m_locked = false;
#endif
    xCondWait(&cond, &m_mutex);
#ifdef _WIN32
    m_locked = true;
#endif
  }

  xMutex m_mutex;
#ifdef _WIN32
  // CRITICAL_SECTION permits recursive entry. Track ownership under the
  // native lock so try_lock cannot grant a second guard on the same data.
  bool m_locked = false;
#endif
};

// For bounded pointer handoffs only. Never wait, allocate or call user
// code while holding the gate.
class SpinMutex {
public:
  void lock() noexcept {
    while (m_held.exchange(true, std::memory_order_acquire)) {
      while (m_held.load(std::memory_order_relaxed))
        yield_thread();
    }
  }
  void unlock() noexcept {
    m_held.store(false, std::memory_order_release);
  }

private:
  std::atomic<bool> m_held{false};
};

template <class M> class BasicLock {
public:
  BasicLock() noexcept = default;
  explicit BasicLock(M &mutex) noexcept : m_mutex(&mutex), m_owns(true) {
    mutex.lock();
  }
  ~BasicLock() {
    if (m_owns) m_mutex->unlock();
  }
  BasicLock(const BasicLock &)            = delete;
  BasicLock &operator=(const BasicLock &) = delete;
  BasicLock(BasicLock &&other) noexcept {
    take(other);
  }
  BasicLock &operator=(BasicLock &&other) noexcept {
    if (this != &other) {
      if (m_owns) m_mutex->unlock();
      take(other);
    }
    return *this;
  }

  static BasicLock try_lock(M &mutex) noexcept {
    BasicLock lock;
    lock.m_mutex = &mutex;
    lock.m_owns  = mutex.try_lock();
    return lock;
  }

  void lock() noexcept {
    XPP_ASSERT(m_mutex && !m_owns, "lock requires an unowned mutex");
    m_mutex->lock();
    m_owns = true;
  }
  void unlock() noexcept {
    XPP_ASSERT(m_owns, "unlock requires an owned mutex");
    m_mutex->unlock();
    m_owns = false;
  }
  bool owns_lock() const noexcept {
    return m_owns;
  }
  explicit operator bool() const noexcept {
    return m_owns;
  }
  M *mutex() const noexcept {
    return m_mutex;
  }

private:
  void take(BasicLock &other) noexcept {
    m_mutex       = other.m_mutex;
    m_owns        = other.m_owns;
    other.m_mutex = nullptr;
    other.m_owns  = false;
  }

  M   *m_mutex = nullptr;
  bool m_owns  = false;
};

using Lock     = BasicLock<Mutex>;
using SpinLock = BasicLock<SpinMutex>;

class Condvar {
public:
  Condvar() noexcept {
    xCondInit(&m_cond);
  }
  ~Condvar() {
    xCondDestroy(&m_cond);
  }
  Condvar(const Condvar &)            = delete;
  Condvar &operator=(const Condvar &) = delete;

  void wait(Lock &lock) noexcept {
    XPP_ASSERT(lock.owns_lock(), "wait requires an owned mutex");
    lock.mutex()->wait(m_cond);
  }
  template <class Predicate> void wait(Lock &lock, Predicate ready) {
    while (!ready())
      wait(lock);
  }
  void notify_one() noexcept {
    xCondSignal(&m_cond);
  }
  void notify_all() noexcept {
    xCondBroadcast(&m_cond);
  }

private:
  xCond m_cond;
};

} // namespace _
} // namespace sys
} // namespace xpp

#endif // XPP_SYS_INTERNAL_H
