/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * semaphore.h - A fixed limit on concurrent asynchronous operations.
 *
 * An uncontended acquisition or release is one atomic update of the free
 * count. Contended operations queue under a short thread lock.
 */

#ifndef XPP_SYNC_SEMAPHORE_H
#define XPP_SYNC_SEMAPHORE_H

#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/sync/wait_queue.h>
#include <xpp/sys/internal.h>
#include <xpp/sys/mutex.h>

namespace xpp {
namespace sync {

/// Copies share a fixed pool. Pending acquisitions queue in first-poll order.
class Semaphore {
  enum class Admission {
    Pending,
    Granted,
    Full
  };

  struct Waiter : _::Waiter {
    bool                 polled = false; // Poll owner only.
    sys::_::Atomic<bool> granted{false};
  };

  // One word holds the free permits, or Queued while waiters exist. Waiters
  // imply that nothing is free, so no count is lost. In a pool of SIZE_MAX
  // permits the same value also means that all are free. The queue lock
  // tells the two apart, and only its holder sets or clears Queued.
  struct State {
    explicit State(size_t permits) : available(permits), ambiguous(permits == Queued) {
      if (!permits) XPP_THROW_AS(std::invalid_argument, "Semaphore requires at least one permit");
    }

    size_t count() {
      const size_t free = available.load(std::memory_order_acquire);
      if (free != Queued) return free;
      if (!ambiguous) return 0;
      auto queue = waiting.lock();
      return queue->empty() ? available.load(std::memory_order_acquire) : 0;
    }

    bool try_acquire() {
      size_t free = available.load(std::memory_order_relaxed);
      while (free && free != Queued) {
        if (take_one(free)) return true;
      }
      if (!free || !ambiguous) return false;
      auto queue = waiting.lock();
      if (!queue->empty()) return false;
      free = available.load(std::memory_order_relaxed);
      while (free) {
        if (take_one(free)) return true;
      }
      return false;
    }

    /// Poll an acquisition. The first poll takes a permit or joins the FIFO.
    /// Later polls find the grant or refresh the waker in place.
    Admission acquire(Waiter &entry, const PromiseContext &cx, size_t limit = SIZE_MAX) {
      if (entry.granted.load(std::memory_order_acquire)) return Admission::Granted;
      if (!entry.polled) {
        entry.polled = true;
        if (try_acquire()) return Admission::Granted;
        if (!limit) return Admission::Full;
      }
      const auto          &waker = cx.waker(); // Can throw, so nothing is published yet.
      Option<PromiseWaker> replaced;           // Dropped after unlocking.
      auto                 queue = waiting.lock();
      if (entry.granted.load(std::memory_order_relaxed)) return Admission::Granted;
      if (queue->empty()) {
        // Take a permit returned since the first attempt, or mark the queue
        // in the same step. A later release waits for this critical section.
        size_t free = available.load(std::memory_order_relaxed);
        while (!available.compare_exchange_weak(
          free, free ? free - 1 : Queued, std::memory_order_acq_rel, std::memory_order_relaxed)) {}
        if (free) return Admission::Granted;
      }
      // Bound the queue at its insertion point. A refresh keeps its place,
      // and an assigned permit no longer counts against the waiting limit.
      if (!entry.waker) {
        if (queued >= limit) return Admission::Full;
        ++queued;
      }
      replaced = queue->register_or_update(entry, waker);
      return Admission::Pending;
    }

    /// A wake that fails here would strand its waiter, so it terminates.
    void release() noexcept {
      // The caller's permit is not free, so SIZE_MAX can only mean Queued.
      size_t free = available.load(std::memory_order_relaxed);
      while (free != Queued) {
        if (available.compare_exchange_weak(free, free + 1, std::memory_order_release,
                                            std::memory_order_relaxed))
          return;
      }
      Option<PromiseWaker> waker;
      {
        auto  queue = waiting.lock();
        auto *next  = queue->front();
        if (!next) {
          available.fetch_add(1, std::memory_order_release);
          return;
        }
        // Reserve the slot before waking. A new arrival cannot take it
        // between notification and the selected task's next poll.
        waker = queue->wake(*next);
        --queued;
        if (queue->empty()) available.store(0, std::memory_order_relaxed);
        // The waiter may consume the grant and destroy its node from here on.
        next->granted.store(true, std::memory_order_release);
      }
      waker.unwrap().wake();
    }

    /// Abandon an undelivered acquisition from its poll owner.
    void cancel(Waiter &entry) noexcept {
      if (!entry.polled) return;
      Option<PromiseWaker> removed;
      {
        auto queue = waiting.lock();
        removed    = queue->cancel(entry);
        if (removed) {
          --queued;
          if (queue->empty()) available.store(0, std::memory_order_relaxed);
        }
      }
      if (!removed && entry.granted.load(std::memory_order_relaxed)) release();
    }

  private:
    static constexpr size_t Queued = std::numeric_limits<size_t>::max();

    bool take_one(size_t &free) {
      return available.compare_exchange_weak(free, free - 1, std::memory_order_acquire,
                                             std::memory_order_relaxed);
    }

    sys::_::Atomic<size_t>           available;
    const bool                       ambiguous;
    sys::Mutex<_::WaitQueue<Waiter>> waiting;
    size_t                           queued = 0; // Protected by waiting.
  };

public:
  /// A move-only slot. Destruction releases it, including on cancellation.
  class Permit {
  public:
    Permit(Permit &&) noexcept = default;
    Permit &operator=(Permit &&other) noexcept {
      if (this != &other) {
        Permit old(std::move(*this));
        m_state = std::move(other.m_state);
      }
      return *this;
    }

    ~Permit() {
      if (m_state) m_state->release();
    }

  private:
    friend class Semaphore;
    explicit Permit(Arc<State> state) : m_state(std::move(state)) {}
    Arc<State> m_state;
  };

  explicit Semaphore(size_t permits) : m_state(Arc<State>::make(permits)) {}

  size_t available_permits() const {
    return m_state->count();
  }

  Option<Permit> try_acquire() const {
    if (!m_state->try_acquire()) return none;
    return Permit(m_state);
  }

  /// The first poll takes an available slot or joins the FIFO.
  Promise<Permit> acquire() const {
    return Promise<Permit>(
      xpp::_::OwnPromiseNode<Permit>(xpp::_::promise::allocate<Acquire>(nullptr, m_state)));
  }

  /// On first poll, take a permit or join the FIFO if fewer than max_waiters
  /// are waiting. Return None immediately when neither is possible.
  Promise<Option<Permit>> acquire_bounded(size_t max_waiters) const {
    auto *node = xpp::_::promise::allocate<BoundedAcquire>(nullptr, m_state, max_waiters);
    return Promise<Option<Permit>>(xpp::_::OwnPromiseNode<Option<Permit>>(node));
  }

  /// Start fn on admission. Keep the permit through the returned promise,
  /// then release it before the next continuation, also on failure or drop.
  template <class Func>
  auto with_permit(Func &&fn) const -> decltype(xpp::lazy(std::forward<Func>(fn))) {
    using T = typename xpp::_::ReducePromise<xpp::_::StoredResult<Func>>::Type;
    static_assert(!std::is_reference<T>::value, "with_permit requires an owned result");
    auto *node =
      xpp::_::promise::allocate<Guarded<T>>(nullptr, m_state, xpp::lazy(std::forward<Func>(fn)));
    return Promise<T>(xpp::_::OwnPromiseNode<T>(node));
  }

private:
  struct Reservation : Waiter {
    explicit Reservation(const Arc<State> &state) : state(state) {}

    ~Reservation() {
      if (state) state->cancel(*this);
    }

    Arc<State> state; // Empty once a permit owns the slot.
  };

  struct Acquire final : xpp::_::PromiseNode<Permit>, Reservation {
    using Reservation::Reservation;

    Option<Permit> poll(const PromiseContext &cx) override {
      if (!cx.has_budget() || state->acquire(*this, cx) != Admission::Granted) return none;
      cx.consume_budget();
      return Permit(std::move(state));
    }
  };

  struct BoundedAcquire final : xpp::_::PromiseNode<Option<Permit>>, Reservation {
    BoundedAcquire(const Arc<State> &state, size_t limit) : Reservation(state), limit(limit) {}

    Option<Option<Permit>> poll(const PromiseContext &cx) override {
      if (!cx.has_budget()) return none;
      auto admission = state->acquire(*this, cx, limit);
      if (admission == Admission::Pending) return none;
      cx.consume_budget();
      if (admission == Admission::Full) {
        polled = false; // This waiter was never linked.
        return Option<Permit>(none);
      }
      return Option<Permit>(Permit(std::move(state)));
    }

    size_t limit;
  };

  template <class T> struct Guarded final : xpp::_::PromiseNode<T> {
    Guarded(const Arc<State> &state, Promise<T> operation)
        : acquire(state), child(xpp::_::_extract_node(std::move(operation))) {}

    Option<typename FixVoid<T>::Type> poll(const PromiseContext &cx) override {
      if (!permit) {
        permit = acquire.poll(cx);
        if (!permit) return none;
      }
      auto result = child->poll(cx);
      if (result) {
        child.reset();
        permit = none;
      }
      return result;
    }

    // On cancellation destroy the operation before handing off its slot.
    Acquire                   acquire;
    Option<Permit>            permit;
    xpp::_::OwnPromiseNode<T> child;
  };

  Arc<State> m_state;
};

} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_SEMAPHORE_H
