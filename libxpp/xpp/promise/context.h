/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/context.h - PromiseContext (Rust's Context)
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

#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise/error.h>
#include <xpp/promise/waker.h>
#include <xpp/sys/internal.h>

#if XPP_FIBER
#include <x/base/fiber.h>
#endif
#include <x/base/task.h>
#include <x/base/trace.h>

namespace xpp {

namespace task {
template <class T> class JoinSet;
}

namespace _ {
inline const char *blocking_await_message() noexcept {
  return "await() requires a synchronous caller or an xpp fiber. "
         "Return the promise, chain then(), or use co_await inside async code.";
}
} // namespace _

#if XPP_HAS_EXCEPTIONS
/// A synchronous wait would reenter a callback or block its own event loop.
struct BlockingAwaitError : std::logic_error {
  BlockingAwaitError() : std::logic_error(_::blocking_await_message()) {}
  explicit BlockingAwaitError(const char *message) : std::logic_error(message) {}
};
#endif

namespace _ {

template <class Node> class LoopBoundNode;
template <class T, class Outer> class ChainPromiseNode;
template <class T> class CheckedNode;
template <class T> class CoroutinePromiseNode;
template <class T> class JoinWait;
class RacePoll;
class StreamBudget;

// The main stack and each xpp fiber can drive one promise at a time.
// Keep the flag on the stack's owner so parking one fiber never prevents
// another from waiting. A C callback may rebind the loop during dispatch.
class AwaitGuard {
public:
  static void check_block_on() {
    if (xEventLoopRunDepth() || active_wait())
      XPP_THROW_AS(BlockingAwaitError, _::blocking_await_message());
  }

  AwaitGuard() : m_active(active_wait()) {
    if (m_active) XPP_THROW_AS(BlockingAwaitError, _::blocking_await_message());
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
        if (owner->stopping()) XPP_THROW(TaskCancelled(), "xpp task cancelled");
        XPP_THROW_AS(BlockingAwaitError, _::blocking_await_message());
      }
      if (depth != (*current)->run_depth)
        XPP_THROW_AS(BlockingAwaitError, _::blocking_await_message());
      return (*current)->awaiting;
    }
#endif
    // A worker waiting for another job on the same bounded pool can
    // starve it. Cover the C submission paths as well as xpp::work.
    if (depth || xTaskIsWorker()) XPP_THROW_AS(BlockingAwaitError, _::blocking_await_message());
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
 * @brief Non-cloneable poll context. Provides the wake handle for this poll.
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

  /// A failed poll returns None and needs no wake. The nearest checked
  /// consumer or task driver takes the failure before the next poll.
  None fail(_::Failure failure) const {
#if XPP_HAS_EXCEPTIONS
    std::rethrow_exception(failure);
#else
    if (!m_failure) m_failure = failure;
    return none;
#endif
  }

  None cancel() const {
#if XPP_HAS_EXCEPTIONS
    throw TaskCancelled();
#else
    return fail(_::async_failure(AsyncError::Cancelled));
#endif
  }

  bool failed() const noexcept {
#if XPP_HAS_EXCEPTIONS
    return false;
#else
    return static_cast<bool>(m_failure);
#endif
  }

  _::Failure take_failure() const noexcept {
#if XPP_HAS_EXCEPTIONS
    return nullptr;
#else
    auto failure = m_failure;
    m_failure    = nullptr;
    return failure;
#endif
  }

  /** @brief The wake handle for this poll. Clone to store. */
  const PromiseWaker &waker() const {
    if (auto *ready = available_waker()) return *ready;
    m_waker = m_route ? m_route->install() : PromiseWaker::create();
    return m_waker;
  }

  /// Request another poll after the scheduler gets a turn. Call before
  /// returning Pending when a run of immediately ready work uses its budget.
  void reschedule() const {
    m_reschedule = true;
    // A shared poll returns xPoll_Yield, which already requeues the task.
    // A nested relay still needs the wake to mark its branch runnable.
    if (m_route && m_route->target) return;
    if (!m_blocking || !xEventLoopCurrent()) waker().wake();
  }

  /// Check before a side effect. Pending operations leave their credit
  /// available for another branch in the same turn.
  bool has_budget() const {
    if (failed()) return false;
    if (m_remaining) return true;
#if X_TRACING
    if (!m_reschedule) {
      const auto trace = xTraceCurrent();
      X_TRACE_AT(trace, xTraceKind_TaskBudgetExhausted, trace.task_id, 0);
    }
#endif
    reschedule();
    return false;
  }

  bool consume_budget() const {
    if (!has_budget()) return false;
    --m_remaining;
    return true;
  }

  unsigned remaining_budget() const {
    return m_remaining;
  }

  // Count a completed operation once, even if the underlying channel or
  // transfer already consumed part of the turn.
  void completed(unsigned before) const {
    if (before && before == m_remaining) --m_remaining;
  }

  /** @brief Park until waker().wake() is called. */
  void park() const {
    _::AwaitGuard guard;
    const auto   &state = *waker().state();
    if (auto *owner = state.loop.as_deref()) {
      if (owner->stopping()) XPP_THROW(TaskCancelled(), "xpp task cancelled");
      if (!owner->is_current_loop()) XPP_THROW_AS(BlockingAwaitError, _::blocking_await_message());
    }
#if XPP_FIBER
    auto *current = _::fiber::current_waker();
    if (current) {
      if (current->get() != &state) XPP_THROW_AS(BlockingAwaitError, _::blocking_await_message());
      if (!park_waiter()) XPP_THROW(TaskCancelled(), "xpp task cancelled");
      return;
    }
#endif
    // A task waker schedules its driver and cannot wake a blocking caller.
    if (state.resume || (!state.loop && !state.waiter))
      XPP_THROW_AS(BlockingAwaitError, _::blocking_await_message());
    park_waiter();
  }

  /** @brief Construct a PromiseContext bound to the current event loop / fiber. */
  PromiseContext() = default;

  /**
   * @brief Construct a PromiseContext with an externally-provided waker.
   * Used by an executor that supplies its own wake target for each poll.
   */
  explicit PromiseContext(const PromiseWaker &w) : m_waker(w) {
    if (!w) XPP_THROW_AS(std::invalid_argument, "PromiseContext requires a live waker");
  }

  // An operation that still has to touch its loop (e.g. retry a syscall)
  // must check the binding even after its readiness promise has resolved.
  // A blocking caller can restore the scope and retry. A scheduled task
  // cannot choose the loop for its next poll, so fail on a mismatch.
  bool require_loop(xEventLoop owner) const {
    if (owner == xEventLoopCurrent()) return true;
    if (!m_blocking) XPP_THROW_AS(std::logic_error, "operation requires its owning event loop");
    m_undriven = true;
    return false;
  }

private:
  template <class T> friend class Promise;
  template <class T> friend class PromiseAwaiter;
  template <class T> friend class task::JoinSet;
  template <class Node> friend class _::LoopBoundNode;
  template <class T, class Outer> friend class _::ChainPromiseNode;
  template <class T> friend class _::CheckedNode;
  template <class T> friend class _::CoroutinePromiseNode;
  template <class T> friend class _::JoinWait;
  friend class _::RacePoll;
  friend class _::StreamBudget;
  friend struct _::WaitRelay;
  template <class T, class Output> friend struct _::SpawnState;
  // False means the waiting fiber was cancelled by its owner.
  bool park_waiter() const;

  void pending_on(const _::LoopState &owner) const {
    m_loop_pending = true;
    if (owner.is_owner() && !owner.is_current_loop()) m_undriven = true;
  }

  struct Route {
    virtual PromiseWaker install() = 0;
    const PromiseWaker  *target    = nullptr;
  };
  // A shared driver holds its wake reference through the whole poll.
  // Only a registration that outlives the poll needs a copy.
  struct TaskRoute final : Route {
    explicit TaskRoute(const PromiseWaker &waker) {
      target = &waker;
    }
    PromiseWaker install() override {
      return *target;
    }
  };

  const PromiseWaker *available_waker() const {
    if (m_route && m_route->target) return m_route->target;
    return m_waker ? &m_waker : nullptr;
  }

  mutable Route *m_route = nullptr;
  // A C++11 driver can poll a promise created in a coroutine-enabled
  // translation unit. Keep the producer identity in their common context.
  mutable const void *m_producer = nullptr;
#if !XPP_HAS_EXCEPTIONS
  mutable _::Failure m_failure;
#endif
  static constexpr uint8_t kPollBudget = 128;
  mutable unsigned         m_remaining = kPollBudget;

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

inline bool PromiseContext::park_waiter() const {
  m_stream_turn = 0;
  m_remaining   = kPollBudget;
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
      if (s->aborted.load(std::memory_order_acquire) || s->loop.as_deref()->stopping())
        return false;
      s->parked = true;
      xFiberSwitch(s->resumer);
      if (s->aborted.load(std::memory_order_acquire) || s->loop.as_deref()->stopping())
        return false;
    }
    return true;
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
      return true;
    }
    // A loop-bound result needs a dispatch. Only give an independent
    // producer a short handoff when this loop has no work or deadline.
    if (!m_loop_pending && !loop->shared() && xEventLoopNextTimeout(xEventLoopCurrent()) < 0) {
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
    m_reschedule = false;
    sys::_::Lock lock(s->waiter->mutex);
    while (s->notification.exchange(State::Idle, std::memory_order_acq_rel) != State::Notified)
      s->waiter->changed.wait(lock);
  }
  return true;
}

} // namespace xpp

#endif // XPP_PROMISE_CONTEXT_H
