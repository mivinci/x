/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * once.h - Publish one successful asynchronous initialization.
 */

#ifndef XPP_SYNC_ONCE_H
#define XPP_SYNC_ONCE_H

#include <atomic>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/sync/wait_queue.h>
#include <xpp/sys/internal.h>

namespace xpp {
namespace sync {
namespace _ {

// The writer initializes the value exactly once. Readers that observe
// publication can copy the immutable handle without touching the queue.
template <class Value> struct OnceState {
  Option<Value>     value;
  std::atomic<bool> published{false};
  sys::_::Mutex     gate;
  WaitQueue<Waiter> waiters;
  Waiter           *owner = nullptr;

  bool enter(Waiter &waiter, const PromiseContext &cx) {
    Option<PromiseWaker> old;
    sys::_::Lock         lock(gate);
    if (published.load(std::memory_order_relaxed)) {
      old = waiters.wake(waiter);
      return true;
    }
    if (!owner) owner = &waiter;
    if (owner == &waiter) return true;
    old = waiters.register_or_update(waiter, cx.waker());
    return false;
  }

  void leave(Waiter &waiter) {
    Option<PromiseWaker> next;
    sys::_::Lock         lock(gate);
    if (owner != &waiter) {
      next = waiters.cancel(waiter);
      return;
    }
    owner = waiters.front();
    if (owner) next = waiters.wake(*owner);
    lock.unlock();
    if (next) next.unwrap().wake();
  }

  void publish(Value result) {
    value = std::move(result);
    sys::_::Lock lock(gate);
    owner = nullptr;
    published.store(true, std::memory_order_release);
    // No new waiter can join this batch. Take each waker by value while
    // the node is protected, then let cancellation and reentry proceed.
    while (auto *waiter = waiters.front()) {
      {
        auto wake = waiters.wake(*waiter);
        lock.unlock();
        wake.unwrap().wake();
      }
      lock.lock();
    }
  }
};

template <class T> struct Init {
  using Input  = T;
  using Value  = Arc<const T>;
  using Output = Value;
  static Value finish(OnceState<Value> &state, T &&input) {
    state.publish(Value::make(std::move(input)));
    return load(state);
  }
  static Value load(OnceState<Value> &state) {
    auto result = state.value;
    return result.take();
  }
};

template <> struct Init<void> {
  using Input  = void;
  using Value  = Void;
  using Output = void;
  static Void finish(OnceState<Void> &state, Void) {
    state.publish(Void{});
    return {};
  }
  static Void load(OnceState<Void> &) {
    return {};
  }
};

template <class T, class E> struct TryInit {
  using Input  = Result<T, E>;
  using Value  = Arc<const T>;
  using Output = Result<Value, E>;
  static Output finish(OnceState<Value> &state, Input &&input) {
    if (input.is_err()) return err(std::move(input).unwrap_err());
    return ok(Init<T>::finish(state, std::move(input).unwrap()));
  }
  static Output load(OnceState<Value> &state) {
    return ok(Init<T>::load(state));
  }
};

template <class Policy, class Func>
struct OnceNode final : xpp::_::PromiseNode<typename Policy::Output>, Waiter {
  using State  = OnceState<typename Policy::Value>;
  using Output = typename FixVoid<typename Policy::Output>::Type;

  template <class F>
  OnceNode(const Arc<State> &state, F &&fn) : state(state), factory(std::forward<F>(fn)) {}

  ~OnceNode() override {
    release();
  }

  void release() {
    // The next factory can use the same underlying resource. Tear down
    // the previous attempt before reserving and waking the successor.
    pending.reset();
    if (participating) {
      participating = false;
      state->leave(*this);
    }
  }

  Option<Output> poll(const PromiseContext &cx) override {
    if (!cx.has_budget()) return none;
    unsigned before = cx.remaining_budget();
    if (!participating && state->published.load(std::memory_order_acquire)) {
      cx.completed(before);
      return Policy::load(*state);
    }
    XPP_TRY {
      if (!pending) {
        participating = true;
        if (!state->enter(*this, cx)) return none;
        if (state->published.load(std::memory_order_relaxed)) {
          participating = false;
          cx.completed(before);
          return Policy::load(*state);
        }
        pending = xpp::_::_extract_node(factory(), "Once initializer returned an empty promise");
      }
      auto result = pending->poll(cx);
      if (cx.failed()) {
        release();
        return none;
      }
      if (!result) return none;
      pending.reset();
      auto output = Policy::finish(*state, std::move(result).unwrap());
      if (state->published.load(std::memory_order_relaxed)) participating = false;
      release();
      cx.completed(before);
      return Option<Output>(std::move(output));
    }
    XPP_CATCH(...) {
      release();
      XPP_RETHROW();
    }
  }

  Arc<State>                                     state;
  Func                                           factory;
  xpp::_::OwnPromiseNode<typename Policy::Input> pending;
  bool                                           participating = false;
};

template <class Policy, class Func>
Promise<typename Policy::Output> initialize(const Arc<OnceState<typename Policy::Value>> &state,
                                            Func                                        &&fn) {
  using Output = typename Policy::Output;
  using Node   = OnceNode<Policy, typename std::decay<Func>::type>;
  return Promise<Output>(xpp::_::OwnPromiseNode<Output>(
    xpp::_::promise::allocate<Node>(nullptr, state, std::forward<Func>(fn))));
}

template <class Func> using InitError = typename xpp::_::StoredResult<Func>::ValueType::error_type;

} // namespace _

/// An asynchronous initializer shared by its handles and pending calls.
/// The first poll claims initialization. Failure or cancellation lets the
/// next waiter try its own factory. A successful result is permanent.
template <class T = void> class Once {
public:
  Option<Arc<const T>> get() const {
    if (!m_state->published.load(std::memory_order_acquire)) return none;
    return m_state->value;
  }

  template <class Func> Promise<Arc<const T>> get_or_init(Func &&fn) const {
    return _::initialize<_::Init<T>>(m_state, std::forward<Func>(fn));
  }

  template <class Func>
  Promise<Result<Arc<const T>, _::InitError<Func>>> get_or_try_init(Func &&fn) const {
    return _::initialize<_::TryInit<T, _::InitError<Func>>>(m_state, std::forward<Func>(fn));
  }

private:
  using State        = _::OnceState<Arc<const T>>;
  Arc<State> m_state = Arc<State>::make();
};

template <> class Once<void> {
public:
  template <class Func> Promise<void> call_once(Func &&fn) const {
    return _::initialize<_::Init<void>>(m_state, std::forward<Func>(fn));
  }

private:
  using State        = _::OnceState<Void>;
  Arc<State> m_state = Arc<State>::make();
};

} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_ONCE_H
