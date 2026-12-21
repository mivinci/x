/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * semaphore.h - A fixed limit on concurrent asynchronous operations.
 */

#ifndef XPP_SYNC_SEMAPHORE_H
#define XPP_SYNC_SEMAPHORE_H

#include <cstddef>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <xpp/loom/internal.h>
#include <xpp/promise.h>

#include <x/base/list.h>

namespace xpp {
namespace sync {

/// Copies share a fixed pool. Pending acquisitions queue in first-poll order.
class Semaphore {
  struct Waiter : xList {
    Option<PromiseWaker> waker;
    bool                 granted = false;
  };

  struct State {
    explicit State(size_t permits) : available(permits) {
      if (!permits) throw std::invalid_argument("Semaphore requires at least one permit");
      xListInit(&waiting);
    }

    void release() {
      Option<PromiseWaker> wake;
      {
        loom::_::Lock lock(mutex);
        if (xListEmpty(&waiting)) {
          ++available;
          return;
        }
        // Reserve the slot before waking. A new arrival cannot take it
        // between notification and the selected task's next poll.
        auto *next = static_cast<Waiter *>(waiting.next);
        xListDel(next);
        next->granted = true;
        wake          = std::move(next->waker);
      }
      wake.unwrap().wake();
    }

    loom::_::Mutex mutex;
    size_t         available;
    xList          waiting;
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
    loom::_::Lock lock(m_state->mutex);
    return m_state->available;
  }

  Option<Permit> try_acquire() const {
    loom::_::Lock lock(m_state->mutex);
    if (!m_state->available) return none;
    --m_state->available;
    return Permit(m_state);
  }

  /// The first poll takes an available slot or joins the FIFO.
  Promise<Permit> acquire() const {
    return Promise<Permit>(
      xpp::_::OwnPromiseNode<Permit>(xpp::_::promise::allocate<Acquire>(nullptr, m_state)));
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
  struct Acquire final : xpp::_::PromiseNode<Permit>, Waiter {
    explicit Acquire(const Arc<State> &state) : state(state) {}

    ~Acquire() {
      if (!state) return; // ownership passed to a Permit
      {
        loom::_::Lock lock(state->mutex);
        if (waker) xListDel(this);
        if (!granted) return;
      }
      // Cancelled after selection, before the next poll.
      state->release();
    }

    Option<Permit> poll(const PromiseContext &cx) override {
      loom::_::Lock lock(state->mutex);
      if (!granted && !state->available) {
        const auto &wake = cx.waker();
        if (!waker) xListAddTail(&state->waiting, this);
        waker = wake;
        return none;
      }
      if (!granted) --state->available;
      return Permit(std::move(state));
    }

    Arc<State> state;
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
