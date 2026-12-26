/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * condvar.h - Conditions on the value of an asynchronous mutex.
 *
 * Mutex<T>::condvar(predicate) creates a condition. Unlocking the mutex
 * checks every condition that has waiters, so writers never notify:
 *
 *   auto ready = queue.condvar([](const Queue &q) noexcept {
 *     if (q.closed) return Wake::All;
 *     return q.items.len() ? Wake::One : Wake::None;
 *   });
 *   auto guard = co_await ready.wait(); // locked, and the predicate holds
 */

#ifndef XPP_SYNC_CONDVAR_H
#define XPP_SYNC_CONDVAR_H

#include <cstddef>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/promise/allocator.h>
#include <xpp/sync/rwlock.h>
#include <xpp/sync/wait_queue.h>
#include <xpp/sys/internal.h>

#include <x/base/list.h>

namespace xpp {
namespace sync {

template <class T> class Mutex;

/// How many waiters a condition lets through. Predicates can also return
/// bool, where true means One. A waiter returns on anything but None.
enum class Wake {
  None,
  One,
  All,
};

namespace _ {

inline Wake to_wake(bool ready) noexcept {
  return ready ? Wake::One : Wake::None;
}
inline Wake to_wake(Wake wake) noexcept {
  return wake;
}

/// True for a class with `R operator()(const T &) const noexcept`, where R is
/// exactly bool or Wake. Captures and the body need a separate check.
template <class T, class Func> class IsWakePredicate {
  template <class F, class R = decltype(std::declval<const F &>()(std::declval<const T &>()))>
  static auto check(int)
    -> decltype(static_cast<void>(static_cast<R (F::*)(const T &) const>(&F::operator())),
                std::integral_constant<
                  bool, (std::is_same<R, bool>::value || std::is_same<R, Wake>::value) &&
                          noexcept(std::declval<const F &>()(std::declval<const T &>()))>{});
  template <class> static std::false_type check(...);

public:
  static constexpr bool value = decltype(check<Func>(0))::value;
};

template <class T> struct WakePredicate {
  virtual ~WakePredicate()                          = default;
  virtual Wake operator()(const T &) const noexcept = 0;
};

template <class T, class Func> class StoredPredicate final : public WakePredicate<T> {
public:
  template <class F> explicit StoredPredicate(F &&fn) : m_fn(std::forward<F>(fn)) {}

  Wake operator()(const T &value) const noexcept override {
    return to_wake(m_fn(value));
  }

private:
  const Func m_fn;
};

template <class T> struct Condition;
template <class T> class MutexState;

/// A wait is linked either in its condition or in the mutex FIFO. The mutex's
/// thread lock guards the flags. After a grant only the poll owner uses them.
template <class T> struct ConditionWaiter : LockWaiter {
  explicit ConditionWaiter(const Arc<Condition<T>> &condition)
      : LockWaiter(true), condition(condition) {}

  Arc<Condition<T>> condition;        // Empty once a guard has been delivered.
  bool              sleeping = false; // Linked in the condition.
  bool              selected = false; // Carries the condition's single wake.
};

/// Kept alive by its handles and waits. The mutex links it, without owning
/// it, while it has sleepers.
template <class T> struct Condition : xList {
  // PromiseNodeAllocator frees any derived type, including overaligned ones.
  using Predicate = Own<WakePredicate<T>, xpp::_::PromiseNodeAllocator>;

  Condition(const Arc<MutexState<T>> &state, Predicate predicate)
      : state(state), predicate(std::move(predicate)) {}

  const Arc<MutexState<T>> state;
  const Predicate          predicate;

  // Guarded by the mutex's thread lock.
  WaitQueue<ConditionWaiter<T>> sleepers;
  bool ready     = false; // The latest check gave One. A later sleeper saw None.
  bool in_flight = false; // A selected waiter has yet to check again.
};

/// Mutex state plus the conditions that have sleepers. Selecting a sleeper
/// moves it to the mutex FIFO, so only the next owner is ever woken.
template <class T> class MutexState : public RwLockState<T> {
public:
  template <class... Args>
  explicit MutexState(Args &&...args) : RwLockState<T>(std::forward<Args>(args)...) {
    xListInit(&m_active);
  }

  /// Unlock after the owner may have changed the value.
  void release(bool exclusive) noexcept {
    // Only an owner adds conditions, so an owner cannot miss one here.
    if (m_active_count.load(std::memory_order_relaxed)) check_conditions();
    LockState::release(exclusive);
  }

  /// The owner is about to return a guard to this wait.
  void deliver(ConditionWaiter<T> &entry) {
    if (!entry.selected) return;
    sys::_::Lock lock(this->m_mutex);
    finish_selection(entry);
  }

  /// The owner found the predicate false. Sleep first, then unlock. The value
  /// is unchanged, so there is nothing to check.
  void park(ConditionWaiter<T> &entry, const PromiseWaker &waker) {
    Option<PromiseWaker> replaced; // Dropped after unlocking.
    {
      sys::_::Lock lock(this->m_mutex);
      auto        &condition = *entry.condition;
      finish_selection(entry);
      condition.ready = false;
      if (condition.sleepers.empty()) {
        xListAddTail(&m_active, &condition);
        m_active_count.fetch_add(1, std::memory_order_relaxed);
      }
      replaced       = condition.sleepers.register_or_update(entry, waker);
      entry.sleeping = true;
      entry.granted.store(false, std::memory_order_relaxed);
    }
    LockState::release(true);
  }

  /// Refresh a waiter still sleeping in its condition. Returns true when the
  /// waiter stayed asleep, or false when another thread moved or woke it.
  bool refresh_sleeper(ConditionWaiter<T> &entry, PromiseWaker waker) {
    Option<PromiseWaker> replaced; // Dropped after unlocking.
    bool                 sleeping;
    {
      sys::_::Lock lock(this->m_mutex);
      sleeping = entry.sleeping;
      if (sleeping) replaced = entry.condition->sleepers.refresh(entry, std::move(waker));
    }
    return sleeping;
  }

  /// Abandon a wait. An unused single wake goes to the next sleeper.
  void cancel_wait(ConditionWaiter<T> &entry) noexcept {
    if (!entry.polled) return;
    Option<PromiseWaker> removed; // Dropped after unlocking.
    {
      sys::_::Lock lock(this->m_mutex);
      auto        &condition = *entry.condition;
      if (entry.sleeping) {
        removed = leave(condition, entry, true);
        return;
      }
      if (entry.selected) {
        // This entry still owns the lock or its place in the FIFO, which
        // lets the successor line up behind it.
        finish_selection(entry);
        select_next(condition);
      }
    }
    LockState::cancel(entry);
  }

private:
  // Check each active condition once, without the thread lock. Waits can be
  // cancelled meanwhile, but only this owner could add a condition.
  void check_conditions() {
    Option<Arc<Condition<T>>> pinned; // Dropped only while unlocked.
    xList                     unchecked;
    sys::_::Lock              lock(this->m_mutex);
    // Hand the whole ring to a local head.
    xListAdd(&m_active, &unchecked);
    xListDel(&m_active);
    xListInit(&m_active);
    while (!xListEmpty(&unchecked)) {
      auto &condition = *static_cast<Condition<T> *>(unchecked.next);
      auto  pin       = condition.sleepers.front()->condition;
      xListDel(&condition);
      xListAddTail(&m_active, &condition);
      lock.unlock();
      pinned          = std::move(pin);
      const Wake wake = (*condition.predicate)(this->value);
      lock.lock();
      select(condition, wake);
    }
  }

  void select(Condition<T> &condition, Wake wake) {
    condition.ready = wake == Wake::One;
    if (wake == Wake::All) {
      while (auto *next = condition.sleepers.front())
        relock(condition, *next);
    } else if (!condition.in_flight) {
      select_next(condition);
    }
  }

  // Let one sleeper use a condition that still holds.
  void select_next(Condition<T> &condition) {
    auto *next = condition.sleepers.front();
    if (!next || !condition.ready) return;
    condition.in_flight = true;
    next->selected      = true;
    relock(condition, *next);
  }

  static void finish_selection(ConditionWaiter<T> &entry) {
    if (!entry.selected) return;
    entry.selected             = false;
    entry.condition->in_flight = false;
  }

  void relock(Condition<T> &condition, ConditionWaiter<T> &entry) {
    this->enqueue_transfer(entry, leave(condition, entry).unwrap());
  }

  // Unlink a sleeper. The last one also takes its condition off the list.
  Option<PromiseWaker> leave(Condition<T> &condition, ConditionWaiter<T> &entry,
                             bool cancelled = false) {
    auto waker = cancelled ? condition.sleepers.cancel(entry) : condition.sleepers.transfer(entry);
    entry.sleeping = false;
    if (condition.sleepers.empty()) {
      xListDel(&condition);
      m_active_count.fetch_sub(1, std::memory_order_relaxed);
    }
    return waker;
  }

  xList                  m_active; // Conditions with sleepers.
  sys::_::Atomic<size_t> m_active_count{0};
};

template <class T> using MutexAccess = LockAccess<MutexState<T>, true>;

template <class T>
class ConditionWait final : public xpp::_::PromiseNode<typename MutexAccess<T>::Guard>,
                            ConditionWaiter<T> {
public:
  using Guard = typename MutexAccess<T>::Guard;

  explicit ConditionWait(const Arc<Condition<T>> &condition) : ConditionWaiter<T>(condition) {}

  ~ConditionWait() override {
    if (this->condition) this->condition->state->cancel_wait(*this);
  }

  Option<Guard> poll(const PromiseContext &cx) override {
    if (!cx.has_budget()) return none;
    auto &state = *this->condition->state;
    // While asleep this only refreshes the waker.
    if (state.refresh_sleeper(*this, cx.waker())) return none;
    if (!state.acquire(*this, cx)) return none;
    // The grant stays with this node until it is delivered or parked. If
    // waker() throws, destruction returns it.
    if ((*this->condition->predicate)(state.value) == Wake::None) {
      state.park(*this, cx.waker());
      return none;
    }
    state.deliver(*this);
    cx.consume_budget();
    auto condition = std::move(this->condition);
    return MutexAccess<T>::adopt(condition->state);
  }
};

} // namespace _

/// A condition on the value of one Mutex. Copies share its predicate and
/// waiters. Separate condvar() calls create independent conditions of the
/// same type. A pending wait keeps the condition and the mutex alive.
template <class T> class Condvar {
public:
  using Guard = typename _::MutexAccess<T>::Guard;

  /// Resolve to a guard once the predicate holds under the lock. The first
  /// poll requests the lock. A wait that has to sleep releases it, then joins
  /// the mutex FIFO again when selected. Dropping a selected wait passes its
  /// turn to the next waiter.
  Promise<Guard> wait() const {
    return Promise<Guard>(xpp::_::OwnPromiseNode<Guard>(
      xpp::_::promise::allocate<_::ConditionWait<T>>(nullptr, m_condition)));
  }

private:
  friend class Mutex<T>;

  template <class Func> static Condvar make(const Arc<_::MutexState<T>> &state, Func &&predicate) {
    using Stored    = _::StoredPredicate<T, typename std::decay<Func>::type>;
    using Predicate = typename _::Condition<T>::Predicate;
    Predicate stored(xpp::_::promise::allocate<Stored>(nullptr, std::forward<Func>(predicate)));
    return Condvar(Arc<_::Condition<T>>::make(state, std::move(stored)));
  }

  explicit Condvar(Arc<_::Condition<T>> condition) : m_condition(std::move(condition)) {}

  Arc<_::Condition<T>> m_condition;
};

} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_CONDVAR_H
