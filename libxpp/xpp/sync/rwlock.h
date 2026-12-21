/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * rwlock.h - An asynchronous FIFO reader-writer lock.
 */

#ifndef XPP_SYNC_RWLOCK_H
#define XPP_SYNC_RWLOCK_H

#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/promise.h>
#include <xpp/sys/internal.h>

#include <x/base/list.h>

namespace xpp {
namespace sync {

/// Copies share the protected value and the queue. Consecutive readers
/// may run together, but cannot pass a writer that has already queued.
template <class T> class RwLock {
  struct Waiter : xList {
    explicit Waiter(bool exclusive) : exclusive(exclusive) {}
    const bool           exclusive;
    bool                 granted = false;
    Option<PromiseWaker> waker;
  };

  struct State {
    template <class... Args> explicit State(Args &&...args) : value(std::forward<Args>(args)...) {
      xListInit(&waiting);
    }

    bool available(bool exclusive) const {
      return !writer && (!exclusive || !readers);
    }

    void reserve(bool exclusive) {
      if (exclusive)
        writer = true;
      else
        ++readers;
    }

    bool try_acquire(bool exclusive) {
      if (!xListEmpty(&waiting) || !available(exclusive)) return false;
      reserve(exclusive);
      return true;
    }

    // A grant counts as ownership even before the selected task polls.
    // Detach one waker at a time. Cancellation can destroy any of the
    // waiter nodes while the mutex is unlocked.
    void grant_waiters(sys::_::Lock &lock) {
      while (!xListEmpty(&waiting)) {
        auto *next = static_cast<Waiter *>(waiting.next);
        if (!available(next->exclusive)) return;
        reserve(next->exclusive);
        xListDel(next);
        next->granted   = true;
        auto       wake = next->waker.take();
        const bool more = !writer && !xListEmpty(&waiting);
        lock.unlock();
        wake.unwrap().wake();
        if (!more) return;
        lock.lock();
      }
    }

    // A dropped acquisition either removes a queue entry or returns an
    // already granted reservation, just like dropping the resulting guard.
    void release(bool exclusive, Waiter *cancelled = nullptr) {
      sys::_::Lock lock(mutex);
      if (cancelled && !cancelled->granted) {
        if (!cancelled->waker) return;
        xListDel(cancelled);
      } else if (exclusive) {
        writer = false;
      } else {
        --readers;
      }
      grant_waiters(lock);
    }

    sys::_::Mutex mutex;
    xList         waiting;
    size_t        readers = 0;
    bool          writer  = false;
    T             value;
  };

  template <bool Exclusive> class Guard {
    using Value = typename std::conditional<Exclusive, T, const T>::type;

  public:
    Guard(Guard &&) noexcept = default;
    Guard &operator=(Guard &&other) noexcept {
      if (this != &other) {
        Guard old(std::move(*this));
        m_state = std::move(other.m_state);
      }
      return *this;
    }
    Guard(const Guard &)            = delete;
    Guard &operator=(const Guard &) = delete;
    ~Guard() {
      if (m_state) m_state->release(Exclusive);
    }

    Value *operator->() const noexcept {
      return std::addressof(m_state->value);
    }
    Value &operator*() const noexcept {
      return m_state->value;
    }

  private:
    friend class RwLock;
    explicit Guard(Arc<State> state) : m_state(std::move(state)) {}
    Arc<State> m_state;
  };

  template <bool Exclusive> struct Acquire final : xpp::_::PromiseNode<Guard<Exclusive>>, Waiter {
    explicit Acquire(const Arc<State> &state) : Waiter(Exclusive), state(state) {}

    ~Acquire() {
      if (state) state->release(Exclusive, this);
    }

    Option<Guard<Exclusive>> poll(const PromiseContext &cx) override {
      sys::_::Lock lock(state->mutex);
      if (!this->granted && !state->try_acquire(Exclusive)) {
        const auto &wake = cx.waker();
        if (!this->waker) xListAddTail(&state->waiting, this);
        this->waker = wake;
        return none;
      }
      return Guard<Exclusive>(std::move(state));
    }

    Arc<State> state;
  };

  template <bool Exclusive> Promise<Guard<Exclusive>> acquire() const {
    auto *node = xpp::_::promise::allocate<Acquire<Exclusive>>(nullptr, m_state);
    return Promise<Guard<Exclusive>>(xpp::_::OwnPromiseNode<Guard<Exclusive>>(node));
  }

  template <bool Exclusive> Option<Guard<Exclusive>> try_acquire() const {
    sys::_::Lock lock(m_state->mutex);
    if (!m_state->try_acquire(Exclusive)) return none;
    return Guard<Exclusive>(m_state);
  }

public:
  using ReadGuard  = Guard<false>;
  using WriteGuard = Guard<true>;

  RwLock() : m_state(Arc<State>::make()) {}

  template <class First, class... Rest,
            class = typename std::enable_if<
              !std::is_same<typename std::decay<First>::type, RwLock>::value &&
              std::is_constructible<T, First, Rest...>::value>::type>
  explicit RwLock(First &&first, Rest &&...rest)
      : m_state(Arc<State>::make_in(GlobalAllocator{}, std::forward<First>(first),
                                    std::forward<Rest>(rest)...)) {}

  /// First poll takes a shared slot or joins the FIFO.
  Promise<ReadGuard> read() const {
    return acquire<false>();
  }

  /// First poll takes exclusive ownership or joins the FIFO.
  Promise<WriteGuard> write() const {
    return acquire<true>();
  }

  Option<ReadGuard> try_read() const {
    return try_acquire<false>();
  }

  Option<WriteGuard> try_write() const {
    return try_acquire<true>();
  }

private:
  Arc<State> m_state;
};

} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_RWLOCK_H
