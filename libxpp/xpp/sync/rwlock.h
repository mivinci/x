/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * rwlock.h - An asynchronous FIFO reader-writer lock.
 *
 * An uncontended acquisition or release is one atomic update of the
 * ownership word. Contended operations queue under a short thread lock.
 */

#ifndef XPP_SYNC_RWLOCK_H
#define XPP_SYNC_RWLOCK_H

#include <cstddef>
#include <limits>
#include <memory>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/promise.h>
#include <xpp/sync/wait_queue.h>
#include <xpp/sys/internal.h>

namespace xpp {
namespace sync {
namespace _ {

/// One acquisition of a lock. A grant reserves ownership for this waiter
/// before its task runs. It must then be delivered or cancelled.
struct LockWaiter : Waiter {
  explicit LockWaiter(bool exclusive) : exclusive(exclusive) {}

  const bool           exclusive;
  bool                 polled = false; // Poll owner only.
  sys::_::Atomic<bool> granted{false};
};

/// Ownership and queuing, independent of the protected type.
///
/// One word holds the reader count, the Writer bit and the Queued bit.
/// Queued is set while waiters exist and makes every fast path fail, so
/// new arrivals line up behind them. Only a holder of m_mutex sets or
/// clears it. Releases stay lock-free until they observe the bit.
class LockState {
public:
  LockState()                             = default;
  LockState(const LockState &)            = delete;
  LockState &operator=(const LockState &) = delete;

  bool try_acquire(bool exclusive) {
    size_t held = 0;
    if (exclusive)
      return m_owners.compare_exchange_strong(held, Writer, std::memory_order_acquire,
                                              std::memory_order_relaxed);
    held = m_owners.load(std::memory_order_relaxed);
    while (available(held, false)) {
      if (m_owners.compare_exchange_weak(held, held + 1, std::memory_order_acquire,
                                         std::memory_order_relaxed))
        return true;
    }
    return false;
  }

  /// Poll an acquisition. The first poll takes the lock or joins the FIFO.
  /// Later polls find the grant or refresh the waker in place.
  bool acquire(LockWaiter &entry, const PromiseContext &cx) {
    if (entry.granted.load(std::memory_order_acquire)) return true;
    if (!entry.polled) {
      entry.polled = true;
      if (try_acquire(entry.exclusive)) {
        entry.granted.store(true, std::memory_order_relaxed);
        return true;
      }
    }
    const auto          &waker = cx.waker(); // Can throw, so nothing is published yet.
    Option<PromiseWaker> replaced;           // Dropped after unlocking.
    sys::_::Lock         lock(m_mutex);
    if (entry.granted.load(std::memory_order_relaxed)) return true;
    if (!entry.waker && m_waiting.empty()) {
      // Mark first, then check again. A release before the marker shows up
      // in held. A later one sees the marker and waits for m_mutex.
      const size_t held = m_owners.fetch_or(Queued, std::memory_order_acq_rel);
      if (available(held, entry.exclusive)) {
        m_owners.fetch_sub(Queued - units(entry.exclusive), std::memory_order_acq_rel);
        entry.granted.store(true, std::memory_order_relaxed);
        return true;
      }
    }
    replaced = m_waiting.register_or_update(entry, waker);
    return false;
  }

  /// A wake that fails here would strand its waiter, so it terminates.
  void release(bool exclusive) noexcept {
    const size_t owned = units(exclusive);
    // Waiters behind active readers can only proceed after the last one.
    if (m_owners.fetch_sub(owned, std::memory_order_release) == (Queued | owned)) grant_waiters();
  }

  /// Abandon an undelivered acquisition from its poll owner.
  void cancel(LockWaiter &entry) noexcept {
    if (!entry.polled) return;
    Option<PromiseWaker> removed;
    {
      sys::_::Lock lock(m_mutex);
      removed = m_waiting.cancel(entry);
      if (removed && m_waiting.empty()) {
        m_owners.fetch_and(~Queued, std::memory_order_release);
        return;
      }
    }
    if (removed)
      grant_waiters(); // Readers behind a cancelled writer may join active ones.
    else if (entry.granted.load(std::memory_order_relaxed))
      release(entry.exclusive);
  }

protected:
  /// Queue a waiter that needs no availability check. The caller holds
  /// m_mutex, and either owns the lock exclusively or knows of another
  /// queued waiter, so the next release is bound to see the marker.
  void enqueue_transfer(LockWaiter &entry, PromiseWaker waker) {
    if (m_waiting.empty()) m_owners.fetch_or(Queued, std::memory_order_relaxed);
    m_waiting.register_transfer(entry, std::move(waker));
  }

  sys::_::Mutex m_mutex;

private:
  static constexpr size_t Writer = size_t{1} << (std::numeric_limits<size_t>::digits - 1);
  static constexpr size_t Queued = Writer >> 1;

  static constexpr size_t units(bool exclusive) {
    return exclusive ? Writer : 1;
  }

  static constexpr bool available(size_t held, bool exclusive) {
    return exclusive ? held == 0 : held < Queued - 1;
  }

  // Grant the head, and the readers right behind a reader. Unlock before
  // each wake: it can lead to the destruction of any other waiter.
  void grant_waiters() {
    for (bool more = true; more;) {
      Option<PromiseWaker> waker;
      {
        sys::_::Lock lock(m_mutex);
        auto        *next = m_waiting.front();
        if (!next) return;
        const size_t held = m_owners.load(std::memory_order_acquire) & ~Queued;
        if (!available(held, next->exclusive)) return;
        waker           = m_waiting.wake(*next);
        const bool last = m_waiting.empty();
        more            = !last && !next->exclusive;
        m_owners.fetch_add(units(next->exclusive) - (last ? Queued : 0), std::memory_order_acq_rel);
        // The waiter may consume the grant and destroy its node from here on.
        next->granted.store(true, std::memory_order_release);
      }
      waker.unwrap().wake();
    }
  }

  sys::_::Atomic<size_t> m_owners{0};
  WaitQueue<LockWaiter>  m_waiting;
};

template <class T> struct RwLockState : LockState {
  using Value = T;

  template <class... Args>
  explicit RwLockState(Args &&...args) : value(std::forward<Args>(args)...) {}

  T value;
};

/// A callback result that can outlive the lock and is ready immediately.
template <class R>
using IsOwnedResult = std::integral_constant<
  bool,
  !std::is_reference<R>::value &&
    std::is_same<R, typename xpp::_::ReducePromise<typename std::remove_cv<R>::type>::Type>::value>;

/// Guard and operations for one access mode. State supplies release(), so a
/// Mutex can check its conditions before the lock changes hands.
template <class State, bool Exclusive> struct LockAccess {
  using Value =
    typename std::conditional<Exclusive, typename State::Value, const typename State::Value>::type;

  class Guard {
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
    friend struct LockAccess;
    explicit Guard(Arc<State> state) : m_state(std::move(state)) {}
    Arc<State> m_state;
  };

  /// Wrap ownership that has already been acquired.
  static Guard adopt(Arc<State> state) {
    return Guard(std::move(state));
  }

  static Option<Guard> try_acquire(const Arc<State> &state) {
    if (!state->try_acquire(Exclusive)) return none;
    return adopt(state);
  }

  static Promise<Guard> acquire(const Arc<State> &state) {
    return Promise<Guard>(
      xpp::_::OwnPromiseNode<Guard>(xpp::_::promise::allocate<Acquire>(nullptr, state)));
  }

  template <class Func> using Output = xpp::_::StoredResult<Func, Value &>;

  /// Acquire, then run fn within a single poll while holding the lock.
  template <class Func> static Promise<Output<Func>> with(const Arc<State> &state, Func &&fn) {
    using R = Output<Func>;
    static_assert(IsOwnedResult<R>::value,
                  "a callback under a lock must return void or an owned value. Keep the guard "
                  "from lock(), read() or write() to hold the lock across a promise");
    using Node = Call<typename std::decay<Func>::type, R>;
    return Promise<R>(xpp::_::OwnPromiseNode<R>(
      xpp::_::promise::allocate<Node>(nullptr, state, std::forward<Func>(fn))));
  }

private:
  class Acquire final : public xpp::_::PromiseNode<Guard>, LockWaiter {
  public:
    explicit Acquire(const Arc<State> &state) : LockWaiter(Exclusive), m_state(state) {}

    ~Acquire() override {
      if (m_state) m_state->cancel(*this);
    }

    Option<Guard> poll(const PromiseContext &cx) override {
      if (!cx.has_budget() || !m_state->acquire(*this, cx)) return none;
      cx.consume_budget();
      return adopt(std::move(m_state));
    }

  private:
    Arc<State> m_state; // Empty once a guard owns the lock.
  };

  template <class Func, class R> class Call final : public xpp::_::PromiseNode<R> {
  public:
    using Result = typename xpp::_::PromiseNode<R>::ValueType;

    template <class F>
    Call(const Arc<State> &state, F &&fn) : m_acquire(state), m_fn(std::forward<F>(fn)) {}

    Option<Result> poll(const PromiseContext &cx) override {
      auto guard = m_acquire.poll(cx);
      if (!guard) return none;
      // The guard unlocks after the result is built, or while fn unwinds.
      return Option<Result>(xpp::_voidwrap::call<R>(m_fn, *guard.unwrap()));
    }

  private:
    Acquire m_acquire;
    Func    m_fn;
  };
};

} // namespace _

/// Copies share the protected value and the queue. Consecutive readers
/// may run together, but cannot pass a writer that has already queued.
template <class T> class RwLock {
  using State = _::RwLockState<T>;
  using Read  = _::LockAccess<State, false>;
  using Write = _::LockAccess<State, true>;

public:
  using ReadGuard  = typename Read::Guard;
  using WriteGuard = typename Write::Guard;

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
    return Read::acquire(m_state);
  }

  /// First poll takes exclusive ownership or joins the FIFO.
  Promise<WriteGuard> write() const {
    return Write::acquire(m_state);
  }

  Option<ReadGuard> try_read() const {
    return Read::try_acquire(m_state);
  }

  Option<WriteGuard> try_write() const {
    return Write::try_acquire(m_state);
  }

  /// Wait for a shared slot, then call fn(const T &) synchronously. The slot
  /// is released before the result or exception reaches the caller. fn
  /// returns void or an owned value, never a reference or a promise.
  template <class Func>
  auto with_read(Func &&fn) const -> Promise<typename Read::template Output<Func>> {
    return Read::with(m_state, std::forward<Func>(fn));
  }

  /// The exclusive counterpart of with_read(), calling fn(T &).
  template <class Func>
  auto with_write(Func &&fn) const -> Promise<typename Write::template Output<Func>> {
    return Write::with(m_state, std::forward<Func>(fn));
  }

private:
  Arc<State> m_state;
};

} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_RWLOCK_H
