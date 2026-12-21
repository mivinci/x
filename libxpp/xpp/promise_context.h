/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise_context.h - PromiseContext (Rust's Context)
 *
 * PromiseContext is the non-cloneable handle passed to PromiseNode::poll().
 * A synchronous waiter creates a context for its poll loop. A scheduled
 * task supplies its own waker for each poll. Store a copy of cx.waker()
 * if the operation needs to notify its caller after returning pending.
 *
 * PromiseContext also provides park() — the await-side wait mechanism.
 * A notification delivered before park() is consumed on entry. Fibers
 * switch back to their resumer until the owner runs their ready entry.
 * An ordinary loop waiter drives X_RUN_WAIT, which can sleep even on an
 * idle loop. A thread with no bound loop waits on a condition variable.
 *
 * C++11-compatible.
 */

#ifndef XPP_PROMISE_CONTEXT_H
#define XPP_PROMISE_CONTEXT_H

#include <cstddef>
#include <cstdint>
#include <stdexcept>

#include <xpp/event.h>
#include <xpp/panic.h>
#include <xpp/promise_waker.h>
#include <xpp/sys/internal.h>

#if XPP_FIBER
#include <x/base/fiber.h>
#endif
#include <x/base/task.h>

namespace xpp {

/// A synchronous wait would reenter a callback or block its own event loop.
struct BlockingAwaitError : std::logic_error {
  BlockingAwaitError()
      : std::logic_error("await() requires a synchronous caller or an xpp fiber. "
                         "Return the promise, chain then(), or use co_await inside async code.") {}
  explicit BlockingAwaitError(const char *message) : std::logic_error(message) {}
};

namespace _ {

template <class Node> class LoopBoundNode;
class RacePoll;
class StreamBudget;

// The main stack and each xpp fiber can drive one promise at a time.
// Keep the flag on the stack's owner so parking one fiber never prevents
// another from waiting. A C callback may rebind the loop during dispatch.
class AwaitGuard {
public:
  AwaitGuard() : m_active(active_wait()) {
    if (m_active) throw BlockingAwaitError();
    m_active = true;
  }

  ~AwaitGuard() {
    m_active = false;
  }
  AwaitGuard(const AwaitGuard &)            = delete;
  AwaitGuard &operator=(const AwaitGuard &) = delete;

private:
  static bool &active_wait() {
    const unsigned depth = xEventLoopRunDepth();
#if XPP_FIBER
    auto *current = fiber::current_waker();
    if (current && (*current)->fiber == xFiberCurrent()) {
      auto *owner = (*current)->loop.as_deref();
      if (!owner->is_current_loop()) {
        if (owner->stopping()) throw TaskCancelled();
        throw BlockingAwaitError();
      }
      if (depth != (*current)->run_depth) throw BlockingAwaitError();
      return (*current)->awaiting;
    }
#endif
    // A worker waiting for another job on the same bounded pool can
    // starve it. Cover the C submission paths as well as xpp::work.
    if (depth || xTaskIsWorker()) throw BlockingAwaitError();
    static thread_local bool active = false;
    return active;
  }

  bool &m_active;
};

} // namespace _

/* ═══════════════════════════════════════════════════════════════════════
 *  PromiseContext — declaration
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * @brief Non-cloneable poll context. Owns a PromiseWaker.
 *
 * Passed by const reference to PromiseNode::poll().  Callers who need
 * a storable wake handle must extract it explicitly:
 *
 *   void poll(const PromiseContext &cx) {
 *     s.atomic_waker.register_by_ref(cx.waker());  // borrow + store copy
 *   }
 *
 * The copy constructor is deleted so PromiseContext cannot be accidentally
 * stored — it only lives for the duration of a poll() call.
 */
class PromiseContext {
public:
  PromiseContext(const PromiseContext &)            = delete;
  PromiseContext &operator=(const PromiseContext &) = delete;

  /** @brief The wake handle for this poll. Clone to store. */
  const PromiseWaker &waker() const {
    if (!m_waker) m_waker = PromiseWaker::create();
    return m_waker;
  }

  /// Request another poll after the scheduler gets a turn. Call before
  /// returning Pending when a run of immediately ready work uses its budget.
  void reschedule() const {
    if (m_blocking && xEventLoopCurrent())
      m_reschedule = true;
    else
      waker().wake();
  }

  /** @brief Park until waker().wake() is called. */
  void park() const {
    _::AwaitGuard guard;
    const auto   &state = *waker().state();
    if (auto *owner = state.loop.as_deref()) {
      if (owner->stopping()) throw TaskCancelled();
      if (!owner->is_current_loop()) throw BlockingAwaitError();
    }
#if XPP_FIBER
    auto *current = _::fiber::current_waker();
    if (current) {
      if (current->get() != &state) throw BlockingAwaitError();
      return park_waiter();
    }
#endif
    // A task waker schedules its driver and cannot wake a blocking caller.
    if (state.resume) throw BlockingAwaitError();
    park_waiter();
  }

  /** @brief Construct a PromiseContext bound to the current event loop / fiber. */
  PromiseContext() = default;

  /**
   * @brief Construct a PromiseContext with an externally-provided waker.
   * Used by an executor that supplies its own wake target for each poll.
   */
  explicit PromiseContext(const PromiseWaker &w) : m_waker(w) {
    if (!w) throw std::invalid_argument("PromiseContext requires a live waker");
  }

  // An operation that still has to touch its loop (e.g. retry a syscall)
  // must check the binding even after its readiness promise has resolved.
  // A blocking caller can restore the scope and retry. A scheduled task
  // stays on its executor and cannot make that transition.
  bool require_loop(xEventLoop owner) const {
    if (owner == xEventLoopCurrent()) return true;
    if (!m_blocking) throw std::logic_error("operation requires its owning event loop");
    m_undriven = true;
    return false;
  }

private:
  template <class T> friend class Promise;
  template <class T> friend class PromiseAwaiter;
  template <class T> friend class JoinSet;
  template <class Node> friend class _::LoopBoundNode;
  friend class _::RacePoll;
  friend class _::StreamBudget;
  void park_waiter() const;

  // Only a blocking await checks this flag. A task can yield to a caller
  // that drives several loops. A race needs just one runnable branch.
  bool         m_blocking     = false;
  mutable bool m_undriven     = false;
  mutable bool m_loop_pending = false;
  mutable bool m_reschedule   = false;

  // A coroutine can pull many items in one poll. A scheduled task gets
  // a fresh context per turn, while a blocking await reuses this one.
  mutable uint64_t m_stream_turn = 0;

  // An immediately ready poll never asks for a waker.
  mutable PromiseWaker m_waker;
};

/* ═══════════════════════════════════════════════════════════════════════
 *  PromiseContext — implementation
 * ═══════════════════════════════════════════════════════════════════════ */

inline void PromiseContext::park_waiter() const {
  m_stream_turn = 0;
  using State   = _::WakeState;
  auto *s       = waker().state();
#if XPP_FIBER
  if (s->fiber) {
    XPP_ASSERT(xFiberCurrent() == s->fiber, "park() on a fiber waker from another context");
    // Queue the fiber only once the entire parent poll has returned Pending.
    if (m_reschedule) waker().wake();
    while (m_reschedule ||
           s->notification.exchange(State::Idle, std::memory_order_acq_rel) != State::Notified) {
      m_reschedule = false;
      if (s->loop.as_deref()->stopping()) throw TaskCancelled();
      s->parked = true;
      xFiberSwitch(s->resumer);
      if (s->loop.as_deref()->stopping()) throw TaskCancelled();
    }
    return;
  }
#endif
  if (auto *loop = s->loop.as_deref()) {
    if (m_reschedule) {
      // A normal self-wake would be consumed without dispatching anything.
      // Wake the backend so one WAIT step can run without sleeping or
      // consuming a stop intended for the next outer run.
      m_reschedule   = false;
      m_loop_pending = false;
      xEventLoopWake(xEventLoopCurrent());
      loop->wait();
      return;
    }
    // A loop-bound result needs a dispatch. Only give an independent
    // producer a short handoff when this loop has no work or deadline.
    if (!m_loop_pending && xEventLoopNextTimeout(xEventLoopCurrent()) < 0) {
      constexpr int handoff_checks = 256;
      for (int i = 0; i < handoff_checks; ++i) {
        if (s->notification.load(std::memory_order_relaxed) == State::Notified) break;
      }
    }
    m_loop_pending = false;
    // Either the producer published first, or it will observe Armed and
    // wake the backend. Keep the waiter armed across unrelated events.
    auto expected = State::Idle;
    if (s->notification.compare_exchange_strong(expected, State::Armed,
                                                std::memory_order_acq_rel)) {
      while (s->notification.load(std::memory_order_acquire) == State::Armed)
        loop->wait();
    }
    s->notification.exchange(State::Idle, std::memory_order_acq_rel);
  } else {
    sys::_::Lock lock(s->waiter->mutex);
    while (s->notification.exchange(State::Idle, std::memory_order_acq_rel) != State::Notified)
      s->waiter->changed.wait(lock);
  }
}

} // namespace xpp

#endif // XPP_PROMISE_CONTEXT_H
