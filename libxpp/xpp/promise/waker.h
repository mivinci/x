/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/waker.h - Thread-safe notification for blocking waiters, fibers
 * and poll-driven tasks. A shared task forwards notifications to libx.
 */

#ifndef XPP_PROMISE_WAKER_H
#define XPP_PROMISE_WAKER_H

#include <atomic>
#include <cstdint>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/scheduler.h>
#include <xpp/sys/internal.h>

#if XPP_FIBER
#include <x/base/fiber.h>
#endif
#include <x/base/scheduler.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

namespace xpp {

namespace task {
template <class T> class JoinHandle;
template <class T> class JoinSet;
} // namespace task

class PromiseContext; // forward — friend declaration

/* ═══════════════════════════════════════════════════════════════════════
 *  _::WakeState — inner waker state (shared via Arc)
 * ═══════════════════════════════════════════════════════════════════════ */

namespace _ {

template <class T, class Output> struct SpawnState;
class TaskState;
struct WaitRelay;
struct LocalRoot;

// Arc releases a control block by its static layout. A task can have
// variable-sized storage after that block, so remember the actual size.
struct WakeAllocator {
  Result<Span<uint8_t>, AllocError> allocate(Layout layout) {
    bytes = layout.size;
    return PoolWorker::allocate(layout);
  }

  void deallocate(void *ptr, Layout layout) const noexcept {
    layout.size = bytes;
    PoolWorker::deallocate(ptr, layout);
  }

  size_t bytes = 0;
};

struct WakeState;
using WakeRef     = Arc<WakeState, WakeAllocator>;
using WeakWakeRef = ArcWeak<WakeState, WakeAllocator>;

// Allocated only for a wait on a thread without an event loop.
struct ThreadWait {
  sys::_::Mutex   mutex;
  sys::_::Condvar changed;
};

struct WakeState : ReadyTask {
  Option<LoopRef> loop;
  Own<ThreadWait> waiter;
  // A loop waiter arms only when it may enter a blocking poll. Publication
  // before arming is consumed directly, without a redundant kernel wake.
  enum Notification : uint8_t {
    Idle,
    Armed,
    Notified
  };

  // A single embedded queue entry holds a strong reference from publication
  // until pop. Only the owner reads or clears target after publication.
  void (*resume)(void *)           = nullptr;
  void                     *target = nullptr;
  Option<WakeRef>           queued_ref;
  std::atomic<Notification> notification{Idle};
  std::atomic<bool>         queued{false};
  std::atomic<bool>         aborted{false};
#if X_SIMULATION
  uint64_t first_poll = 0;
#endif

  // A shared root can move between loops. Synchronize promotion with
  // cancellation on the stable waker. Hold this only for the pointer
  // handoff or to acquire a strong reference, never to send a wake.
  std::atomic<bool>      stop_requested{false};
  bool                   local_abort = false;
  // Blocking jobs register a callback waker for immediate queue withdrawal.
  // Set before admission and immutable for the lifetime of the waker.
  bool                   blocking = false;
  sys::_::SpinMutex      root_gate;
  TaskState             *local_root = nullptr;
  std::atomic<xRunnable> runnable{nullptr};

  WakeState() = default;

  // The owned reference from xSchedulerSubmitInPlace belongs to this waker.
  // The first poll may run before Submit returns. Both sides publish the
  // same pointer and the submitter keeps this state alive through bind.
  void bind(xRunnable task) {
    if (runnable.load(std::memory_order_acquire)) return;
    // Pair with abort_task's exchange and load so neither misses the other.
    runnable.store(task);
    if (aborted.load()) xRunnableAbort(task);
  }

  explicit WakeState(xEventLoop handle) {
    if (handle)
      loop = LoopState::get(handle);
    else
      waiter.reset(new_object<ThreadWait>());
  }

  WakeState(const LoopRef &owner, void (*fn)(void *), void *arg)
      : loop(owner), resume(fn), target(arg) {
    dispatch = &dequeue;
  }

  void detach() {
    // Close the queue slot permanently. Late aborts and stale copies of the
    // waker cannot schedule another turn for a completed task.
    target = nullptr;
    queued.store(true, std::memory_order_release);
  }

  static void dequeue(ReadyTask *task, bool closing) {
    auto *s          = static_cast<WakeState *>(task);
    auto  keep_alive = s->queued_ref.take();
    if (closing || !s->target) return;
    // Reopen the slot before running user code. Acquire all coalesced
    // wakes, including one racing with the pop above.
    s->queued.exchange(false, std::memory_order_acq_rel);
    s->resume(s->target);
  }

  // Public callback wakers preserve one invocation per wake, as well as
  // the existing retain/release handoff to each callback.
  void (*wake_cb)(void *)      = nullptr;
  void (*wake_retain)(void *)  = nullptr;
  void (*wake_release)(void *) = nullptr;
  void *wake_arg               = nullptr;

  ~WakeState() {
    if (auto task = runnable.load(std::memory_order_relaxed)) xRunnableRelease(task);
    if (wake_release) wake_release(wake_arg);
  }

#if XPP_FIBER
  xFiber   fiber     = nullptr;
  xFiber   resumer   = nullptr;
  bool     parked    = false;
  bool     awaiting  = false;
  unsigned run_depth = 0;
#endif
};

struct CallbackTask : ReadyTask {
  explicit CallbackTask(Option<WakeRef> state) : waker(std::move(state).unwrap()) {
    dispatch = &invoke;
    if (waker->wake_retain) waker->wake_retain(waker->wake_arg);
  }

  static void invoke(ReadyTask *task, bool closing) {
    Own<CallbackTask> entry(static_cast<CallbackTask *>(task));
    auto             &s = *entry->waker;
    if (closing) {
      if (s.wake_release) s.wake_release(s.wake_arg);
      return;
    }
    XPP_TRY {
      s.wake_cb(s.wake_arg);
    }
    XPP_CATCH(...) {
      LoopDispatch::callback_failed();
    }
  }

  WakeRef waker;
};

#if XPP_FIBER
namespace fiber {
// Never interpret the opaque proc argument of a foreign C fiber.
inline WakeRef *&current_waker() {
  static thread_local WakeRef *current = nullptr;
  return current;
}
} // namespace fiber
#endif

} // namespace _

/* ═══════════════════════════════════════════════════════════════════════
 *  PromiseWaker — declaration
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * @brief Cloneable wake handle. Wraps _::WakeRef.
 *
 * Copies share the same inner state via atomic refcount (one fetch_add
 * per clone).  PromiseWaker is what resolvers store and fire;
 * PromiseContext is what awaiters construct and park on (PromiseContext
 * owns a PromiseWaker, exposes it via waker()).
 *
 * In fiber mode, PromiseWaker::create() reuses the per-fiber Arc allocated
 * by xpp::fiber() — 0 heap alloc per await(), just 1 fetch_add clone.
 */
class PromiseWaker {
public:
  PromiseWaker(const PromiseWaker &) noexcept            = default;
  PromiseWaker &operator=(const PromiseWaker &) noexcept = default;
  PromiseWaker(PromiseWaker &&) noexcept                 = default;
  PromiseWaker &operator=(PromiseWaker &&) noexcept      = default;

  /** @brief Notify the waiter that the promise may be ready. */
  void wake() const;
  /** @brief True when this handle owns a wake state. */
  explicit operator bool() const noexcept {
    return static_cast<bool>(m_state);
  }

  /**
   * @brief Create a wake handle for the current fiber, event loop or
   *        blocking thread, in that order.
   *
   * In fiber mode, reuses the per-fiber Arc if called from inside a
   * fiber created by xpp::fiber().  Otherwise allocates a fresh Arc.
   */
  static PromiseWaker create();

  /**
   * @brief Queue @p cb on the current loop for every wake, in addition
   *        to notifying a caller of PromiseContext::park().
   */
  static PromiseWaker create_with_wake_cb(void (*cb)(void *), void *arg);

  /**
   * @brief Attach an owned callback argument before sharing this waker.
   *
   * Takes over @p arg: this waker holds one reference (released when the
   * last copy of the shared WakeState dies, via @p release), and every
   * posted callback invocation holds one (@p retain is taken before each
   * post, the callback releases when done). The scheduler releases the
   * callback's share if shutdown prevents delivery.
   */
  void attach_wake_arg(void *arg, void (*retain)(void *), void (*release)(void *)) {
    auto *s = state();
    if (!s) XPP_THROW_AS(std::logic_error, "cannot attach an argument to an empty waker");
    s->wake_retain  = retain;
    s->wake_release = release;
    s->wake_arg     = arg;
    retain(arg); // the waker's own ownership reference
  }

  /** @brief Drop this handle's share of the shared state (keeps copies). */
  void reset() noexcept {
    m_state = none;
  }

private:
  PromiseWaker() = default;
  explicit PromiseWaker(_::WakeRef state) : m_state(std::move(state)) {}
  _::WakeState *state() const noexcept {
    return m_state.as_deref();
  }

  void abort_task() const {
    auto *s = state();
    if (!s || s->aborted.exchange(true)) return;
    if (s->resume)
      wake();
    else if (auto task = s->runnable.load())
      xRunnableAbort(task);
  }

  void stop_task(bool force) const {
    const bool blocking = state()->blocking;
    if (force) abort_task();
    if (blocking) wake();
  }

  // Option retains Arc's one-word layout and supports copying a reset handle.
  // A const wake handle can still notify the shared state.
  mutable Option<_::WakeRef> m_state;

  template <class T, class Output> friend struct _::SpawnState;
  friend class _::TaskState;
  friend struct _::WaitRelay;
  friend struct _::LocalRoot;
  template <class T> friend class task::JoinHandle;
  template <class T> friend class task::JoinSet;

  friend class PromiseContext;
  friend class AtomicPromiseWaker;
};

/* ═══════════════════════════════════════════════════════════════════════
 *  PromiseWaker — implementation
 * ═══════════════════════════════════════════════════════════════════════ */

inline PromiseWaker PromiseWaker::create_with_wake_cb(void (*cb)(void *), void *arg) {
  auto s      = _::WakeRef::make(xEventLoopCurrent());
  s->wake_cb  = cb;
  s->wake_arg = arg;
  return PromiseWaker(std::move(s));
}

inline PromiseWaker PromiseWaker::create() {
#if XPP_FIBER
  auto *current = _::fiber::current_waker();
  if (current && (*current)->fiber == xFiberCurrent()) return PromiseWaker(*current);
#endif
  return PromiseWaker(_::WakeRef::make(xEventLoopCurrent()));
}

inline void PromiseWaker::wake() const {
  auto *s = state();
  if (!s) return;
  auto *loop = s->loop.as_deref();
  if (s->resume) {
    s->notification.store(_::WakeState::Notified, std::memory_order_release);
    if (s->queued.exchange(true, std::memory_order_acq_rel)) return;
#if X_SIMULATION
    if (s->first_poll)
      xSimNoteWake(loop->clock.handle, s->first_poll, s->aborted.load(std::memory_order_relaxed));
#endif
    s->queued_ref = m_state;
    if (!loop->enqueue(s)) {
      s->queued_ref = none;
      s->queued.store(false, std::memory_order_release);
    }
  } else if (loop) {
    auto previous = s->notification.exchange(_::WakeState::Notified, std::memory_order_acq_rel);
    if (s->wake_cb) {
      auto *entry = _::new_object<_::CallbackTask>(m_state);
      if (!loop->enqueue(entry)) entry->dispatch(entry, true);
    } else if (previous == _::WakeState::Armed) {
      loop->wake();
    }
  } else if (s->waiter) {
    sys::_::Lock lock(s->waiter->mutex);
    s->notification.store(_::WakeState::Notified, std::memory_order_release);
    s->waiter->changed.notify_one();
  } else if (s->wake_cb) {
    s->wake_cb(s->wake_arg);
  } else if (auto task = s->runnable.load(std::memory_order_acquire)) {
    xRunnableWake(task);
  }
}

/* ═══════════════════════════════════════════════════════════════════════
 *  AtomicPromiseWaker
 * ═══════════════════════════════════════════════════════════════════════ */

/**
 * @brief Lock-free waker cell using a 2-bit state machine.
 *
 * Coordinates concurrent register (poll side) and wake (resolve side)
 * without a mutex. Modeled after Tokio's AtomicWaker.
 *
 * State transitions:
 *   kWaiting (00) ──CAS──→ kRegistering (01)    register acquires
 *   kWaiting (00) ──fetch_or──→ kWaking (10)    wake acquires
 *   kRegistering | kWaking (11)                 race: registerer self-wakes
 */
class AtomicPromiseWaker {
public:
  AtomicPromiseWaker() = default;

  AtomicPromiseWaker(const AtomicPromiseWaker &)            = delete;
  AtomicPromiseWaker &operator=(const AtomicPromiseWaker &) = delete;

  /**
   * @brief Store a waker for later notification.
   *
   * Takes a const reference — only borrows the caller's PromiseWaker;
   * copies it into storage only if the CAS succeeds.  If a concurrent
   * wake() is in flight, the waker is immediately fired to prevent
   * lost wakes.
   */
  void register_by_ref(const PromiseWaker &w) {
    uint8_t expected = kWaiting;
    if (m_state.compare_exchange_strong(expected, kRegistering, std::memory_order_acquire,
                                        std::memory_order_relaxed)) {
      m_waker           = w;
      uint8_t expected2 = kRegistering;
      if (!m_state.compare_exchange_strong(expected2, kWaiting, std::memory_order_acq_rel,
                                           std::memory_order_acquire)) {
        // A wake() raced with us (state is kRegistering|kWaking) and left
        // delivery to the registerer. Take the waker out *before*
        // releasing the cell (as tokio does): once the state is kWaiting
        // again, a second wake() may take m_waker concurrently.
        Option<PromiseWaker> taken = m_waker.take();
        m_state.store(kWaiting, std::memory_order_release);
        if (taken.is_some()) taken.unwrap().wake();
      }
    } else if (expected == kWaking) {
      w.wake();
    }
  }

  /**
   * @brief Fire and clear the registered waker, if any.
   *
   * The waker is *taken* out of the cell (tokio's AtomicWaker::take):
   * a delivered wake leaves no stored reference behind. Keeping it
   * would pin whatever the waker owns — e.g. a spawned task's driver
   * state, which in turn owns this cell: a reference cycle that leaks
   * the task after it completes. The waker is fired after the cell is
   * released, so a re-registration from inside wake() is safe.
   */
  void wake() {
    uint8_t prev = m_state.fetch_or(kWaking, std::memory_order_acq_rel);
    if (prev == kWaiting) {
      Option<PromiseWaker> taken = m_waker.take();
      m_state.store(kWaiting, std::memory_order_release);
      if (taken.is_some()) taken.unwrap().wake();
    }
  }

  /**
   * @brief Remove and return the registered waker (tokio's take_waker).
   *
   * Used by poll nodes whose post-registration re-check succeeded: they
   * no longer depend on wake delivery, so the stale registration is
   * cleared instead of being fired later — a late fire would target a
   * possibly-completed chain (harmless no-op) and, worse, may post to
   * an event loop that no longer exists. If a wake() is concurrently
   * in flight, the waker is left in place (the wake is then delivered
   * as usual — a spurious re-poll of a node that already succeeded).
   */
  Option<PromiseWaker> take_waker() {
    uint8_t expected = kWaiting;
    if (!m_state.compare_exchange_strong(expected, kRegistering, std::memory_order_acquire,
                                         std::memory_order_relaxed)) {
      return none; // kWaking in flight (kRegistering impossible: single poller)
    }
    Option<PromiseWaker> w = m_waker.take();
    m_state.store(kWaiting, std::memory_order_release);
    return w;
  }

private:
  static constexpr uint8_t kWaiting     = 0;
  static constexpr uint8_t kRegistering = 1;
  static constexpr uint8_t kWaking      = 2;

  std::atomic<uint8_t> m_state{kWaiting};
  Option<PromiseWaker> m_waker;
};

} // namespace xpp

#endif // XPP_PROMISE_WAKER_H
