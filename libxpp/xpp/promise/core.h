/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * core.h - Promise<T> + PromiseResolver<T>.
 *
 * Promise<T> represents a value that will be available in the future.
 * Chain transformations with then(), block for the result with await().
 *
 * async<T>() returns a promise and its thread-safe resolver.
 *
 * The current loop drives local tasks. A thread without a loop can
 * wait for a result published by another thread.
 *
 * C++11-compatible.
 */

#ifndef XPP_PROMISE_CORE_H
#define XPP_PROMISE_CORE_H

#include <type_traits>
#include <utility>

#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/pair.h>
#include <xpp/panic.h>
#include <xpp/promise/adapter/core.h>
#include <xpp/promise/adapter/timer.h>
#include <xpp/promise/adapter/work.h>
#include <xpp/promise/node.h>
#include <xpp/promise/result.h>
#include <xpp/void.h>

namespace xpp {

namespace tracing {
class Span;
} // namespace tracing

template <class T> class Operation;

/* ── Forward declarations ────────────────────────────────────────── */

namespace task {
Promise<void> consume_budget();
Promise<void> yield_now();
} // namespace task

namespace _ {
template <class T, class Adapter> class AdapterPromiseNode;
template <class T, class Func> class WorkAdapter;
} // namespace _

/* ── Discard functor (used by Promise<T>::discard) ───────────────── */

namespace _ {
/// Swallows a value of any type — or none, for Promise<void> — so one
/// discard() body serves both then() overloads.
struct DiscardValue {
  template <class U> void operator()(U &&) const {}
  void                    operator()() const {}
};
} // namespace _

/* ── ReturnType helper ──────────────────────────────────────────── */

template <class Func, class T> using ReturnType = decltype(std::declval<Func>()(std::declval<T>()));

template <class Func> using ReturnTypeVoid = decltype(std::declval<Func>()());

/* ── Promise<T> ──────────────────────────────────────────────────── */

/**
 * @brief A composable deferred value.
 * @tparam T  The value type. Use void for completion-only promises.
 *
 * Move-only. Owns a PromiseNode<T> internally.
 *
 * @par Thread safety
 * - One consumer owns the promise. Keep loop-bound operations on the
 *   thread driving their WaitScope. Join results may cross threads.
 * - @b PromiseResolver::resolve(): Thread-safe. May be called from
 *   any thread — the AdapterPromiseNode uses AtomicPromiseWaker +
 *   atomic flag to coordinate concurrent poll and resolve without
 *   a mutex.
 *
 * @code
 *   xpp::EventLoop loop;
 *   xpp::WaitScope scope(loop);
 *
 *   int result = xpp::resolve(42)
 *     .then([](int x) { return x * 2; })
 *     .await();
 *   // result == 84
 * @endcode
 */
template <class T> class Promise {
public:
  using ValueType = typename FixVoid<T>::Type;

  Promise() = default;
  explicit Promise(_::OwnPromiseNode<T> node) : m_node(std::move(node)) {}
  Promise(Promise &&o) noexcept : m_node(std::move(o.m_node)) {}
  Promise &operator=(Promise &&o) noexcept {
    m_node = std::move(o.m_node);
    return *this;
  }
  Promise(const Promise &)            = delete;
  Promise &operator=(const Promise &) = delete;

  /// Activate a tracing Span for every poll and for this chain's destruction.
  Promise<T> instrument(const tracing::Span &span) &&;

  /// Lvalue shorthand for `std::move(promise).instrument(span)`.
  Promise<T> instrument(const tracing::Span &span) & {
    return std::move(*this).instrument(span);
  }

  /// Keep this operation's progress across cancelled waits, including a
  /// losing race or timeout. The operation still has a single consumer.
  Operation<T> into_operation() &&;

  /// Observe runtime failures as Result<T, AsyncError>. A borrowed T& becomes
  /// a T* with the same lifetime. Business errors stay inside the success value.
  Promise<_::CheckedResult<T>> into_result() && {
    using Result = _::CheckedResult<T>;
    auto  source = _::_extract_node(std::move(*this), "into_result() on empty promise");
    auto *pred   = source.get();
    return Promise<Result>(
      _::OwnPromiseNode<Result>(_::promise::append<_::CheckedNode<T>>(pred, std::move(source))));
  }

  /**
   * @brief Consume this promise and chain a transformation on its value.
   *
   * A callable returning `U` or `Promise<U>` produces a `Promise<U>`.
   * The chain flattens a returned promise and keeps the callable alive.
   * An empty source violates the contract immediately. An empty promise
   * returned by func fails when polled. Both are fatal by default and
   * throw std::logic_error when XPP_HAS_EXCEPTIONS is enabled.
   */
  template <class Func, class V = T, class = typename std::enable_if<!std::is_void<V>::value>::type>
  auto then(Func &&func) -> Promise<typename _::ReducePromise<_::StoredResult<Func, V>>::Type>;

  template <class Func, class V = T, class = typename std::enable_if<std::is_void<V>::value>::type,
            class = void>
  auto then(Func &&func) -> Promise<typename _::ReducePromise<_::StoredResult<Func>>::Type>;

  /// On Ok, return a Result<U, E> or Promise<Result<U, E>>. Forward Err unchanged.
  template <class Func, class R = T> _::ResultPromise<_::AndThen<R, Func>> and_then(Func &&func) {
    return result_continuation<_::AndThen<R, Func>>(std::forward<Func>(func));
  }

  /// Map Ok synchronously, passing no argument for void and allowing a void return.
  template <class Func, class R = T> _::ResultPromise<_::MapOk<R, Func>> map_ok(Func &&func) {
    return result_continuation<_::MapOk<R, Func>>(std::forward<Func>(func));
  }

  /// Map Err synchronously, preserving the success type.
  template <class Func, class R = T> _::ResultPromise<_::MapErr<R, Func>> map_err(Func &&func) {
    return result_continuation<_::MapErr<R, Func>>(std::forward<Func>(func));
  }

  /// Discard the value, returning a completion-only Promise<void>.
  Promise<void> discard() {
    return then(_::DiscardValue());
  }

  /// True if the promise holds a node (not empty).
  explicit operator bool() const {
    return static_cast<bool>(m_node);
  }

  /**
   * @brief Wait for the promise to resolve.
   *
   * Polls the promise node on the calling thread;
   * if not ready, parks the current context until the waker fires and
   * re-polls. Returns the resolved value. Consumes the promise.
   *
   * @par Parking
   * PromiseContext::park() encapsulates the waiting strategy:
   *   - Loop thread: runs X_RUN_WAIT until notified.
   *   - Fiber: switches to the current resumer until scheduled again.
   *   - Without a loop: sleeps on a condition variable for a remote wake.
   *
   * @par Thread safety
   * A single consumer calls await(). Other threads can complete
   * the promise through its resolver.
   *
   * @par Failure
   * Use std::move(promise).into_result().await() to handle a runtime rejection.
   * Unchecked failures and invalid waits are fatal by default. Return the
   * promise or use co_await inside a task, worker, callback or continuation.
   * An xpp fiber has its own stack and can await from the fiber function.
   *
   * With XPP_HAS_EXCEPTIONS, an empty promise throws std::logic_error.
   * A forbidden wait throws BlockingAwaitError before consuming the promise.
   * If a pending result needs a different loop on this thread, catch
   * BlockingAwaitError, enter the owning loop and retry the named promise.
   */
  ValueType await() {
    if (!m_node) XPP_THROW_AS(std::logic_error, "await() on empty promise");
    _::AwaitGuard  guard;
    auto           node = _::_extract_node(std::move(*this));
    PromiseContext cx;
    cx.m_blocking = true;
    while (true) {
      Option<ValueType> result = node->poll(cx);
#if !XPP_HAS_EXCEPTIONS
      if (cx.failed()) _::unhandled_error(cx.take_failure().message, __FILE__, __LINE__);
#endif
      if (result.is_some()) {
        return std::move(result).unwrap();
      }
      if (cx.m_undriven) {
        // The chain is still pending. Retain its progress for a retry on
        // the owner, including any already completed children of all().
        if (!m_node) *this = Promise(std::move(node));
        XPP_THROW_AS(BlockingAwaitError,
                     "await() needs the owning event loop. Enter its WaitScope first.");
      }
      if (!cx.park_waiter()) return _::CancelledAwait<ValueType>::finish();
    }
  }

private:
  template <class U = T, class = typename std::enable_if<std::is_void<U>::value>::type>
  explicit Promise(_::Checkpoint kind) : m_node(kind) {}

  template <class Op, class Func> _::ResultPromise<Op> result_continuation(Func &&func);

  typename std::conditional<std::is_void<T>::value, _::VoidPromiseStorage,
                            _::OwnPromiseNode<T>>::type m_node;

  friend Promise<void> task::consume_budget();
  friend Promise<void> task::yield_now();
  template <class U> friend class PromiseAwaiter;
  template <class U> friend _::OwnPromiseNode<U> _::_extract_node(Promise<U> &&, const char *);
};

namespace _ {

template <class Out, class T, class Func, class Stored = typename std::decay<Func>::type>
Promise<typename ReducePromise<Out>::Type> make_continuation(OwnPromiseNode<T> dep, Func &&func) {
  using Result    = typename ReducePromise<Out>::Type;
  using Transform = TransformPromiseNode<Out, T, Stored>;
  using Node      = typename ReducePromise<Out>::template Node<Transform>;
  void *pred      = dep.get();
  return Promise<Result>(
    OwnPromiseNode<Result>(promise::append<Node>(pred, std::move(dep), std::forward<Func>(func))));
}

} // namespace _

template <class T>
template <class Op, class Func>
_::ResultPromise<Op> Promise<T>::result_continuation(Func &&func) {
  // Construct the adapter in the node, after consuming the source, just like then().
  using Stored = _::ResultContinuation<Op, typename std::decay<Func>::type>;
  return _::make_continuation<typename Op::Output, T, Func, Stored>(
    _::_extract_node(std::move(*this)), std::forward<Func>(func));
}

/* ── Promise<T>::then implementations ──────────────────────────── */

template <class T>
template <class Func, class V, class>
auto Promise<T>::then(Func &&func)
  -> Promise<typename _::ReducePromise<_::StoredResult<Func, V>>::Type> {
  using Out = _::StoredResult<Func, V>;
  return _::make_continuation<Out>(_::_extract_node(std::move(*this), "then() on empty promise"),
                                   std::forward<Func>(func));
}

template <class T>
template <class Func, class V, class, class>
auto Promise<T>::then(Func &&func)
  -> Promise<typename _::ReducePromise<_::StoredResult<Func>>::Type> {
  using Out = _::StoredResult<Func>;
  return _::make_continuation<Out>(_::_extract_node(std::move(*this), "then() on empty promise"),
                                   std::forward<Func>(func));
}

/* ── Forward declarations ───────────────────────────────────────── */

class TimerAdapter;
template <class T> class PromiseResolver;
template <class T> Pair<Promise<T>, PromiseResolver<T>> async();

namespace _ {

template <class U> _::OwnPromiseNode<U> _extract_node(Promise<U> &&p, const char *error) {
  if (!p) XPP_THROW_AS(std::logic_error, error);
  return OwnPromiseNode<U>(p.m_node.release());
}

template <class T, class Node, class... Args>
Promise<T> make_pending(const LoopRef *owner, Args &&...args) {
  if (owner) {
    auto *node =
      promise::allocate<LoopBoundNode<Node>>(nullptr, *owner, std::forward<Args>(args)...);
    return Promise<T>(OwnPromiseNode<T>(node));
  }
  return Promise<T>(
    OwnPromiseNode<T>(promise::allocate<Node>(nullptr, std::forward<Args>(args)...)));
}

template <class T, class Adapter, class... Args> Promise<T> adapt_on_loop(Args &&...args) {
  auto loop = xEventLoopCurrent();
  return make_pending<T, AdapterPromiseNode<T, Adapter>>(loop ? &LoopState::get(loop) : nullptr,
                                                         std::forward<Args>(args)...);
}

template <class T> Pair<Promise<T>, PromiseResolver<T>> manual_promise(const LoopRef *owner) {
  using V       = typename FixVoid<T>::Type;
  auto state    = Arc<ResolveState<V>>::make();
  auto resolver = PromiseResolver<T>(Arc<ResolveState<V>>::downgrade(state));
  auto promise  = make_pending<T, ManualResolveNode<T>>(owner, std::move(state));
  return {std::move(promise), std::move(resolver)};
}

} // namespace _

/* ── Free function factories ────────────────────────────────────── */

/** Create a promise backed by a custom Adapter. */
template <class T, class Adapter, class... AdapterArgs> Promise<T> adapt(AdapterArgs &&...args) {
  return _::make_pending<T, _::AdapterPromiseNode<T, Adapter>>(nullptr,
                                                               std::forward<AdapterArgs>(args)...);
}

/** Create an immediately-resolved promise. T deduced from argument. */
template <class T> Promise<T> resolve(T v) {
  return Promise<T>(_::OwnPromiseNode<T>(
    _::promise::allocate<_::ImmediatePromiseNode<T>>(nullptr, std::forward<T>(v))));
}

/**
 * @brief Create an immediately-resolved Promise<void>.
 *
 * The void counterpart of resolve(v) — no value to move, no template
 * deduction needed. Returns an already fulfilled promise.
 *
 * @code
 *   xpp::Promise<void> wait_if_busy(bool busy) {
 *     if (!busy) return xpp::resolve();
 *     return xpp::after(1);
 *   }
 * @endcode
 */
inline Promise<void> resolve() {
  return Promise<void>(
    _::OwnPromiseNode<void>(_::promise::allocate<_::ImmediatePromiseNode<void>>(nullptr)));
}

/// A ready unit value. A poll of yield() completes in the current turn.
inline Promise<void> yield() {
  return resolve();
}

/** Resolve after `ms` milliseconds. Always returns Promise<void>. */
inline Promise<void> after(uint64_t ms) {
  return _::adapt_on_loop<void, TimerAdapter>(ms);
}

/** Wrap a synchronous function as a lazy promise (runs on first poll). */
template <class Func>
auto lazy(Func &&fn) -> Promise<typename _::ReducePromise<_::StoredResult<Func>>::Type> {
  using Result = typename _::ReducePromise<_::StoredResult<Func>>::Type;
  return Promise<Result>(_::OwnPromiseNode<Result>(
    _::promise::allocate<_::LazyNode<Func>>(nullptr, std::forward<Func>(fn))));
}

/** Run synchronous work on the thread pool. Chain async steps on the returned
 *  Promise. Calling await() inside fn violates the blocking wait contract. */
template <class Func>
auto work(Func &&fn) -> Promise<typename std::decay<_::StoredResult<Func>>::type> {
  using T        = typename std::decay<_::StoredResult<Func>>::type;
  using Callable = typename std::decay<Func>::type;
  return adapt<T, _::WorkAdapter<T, Callable>>(Callable(std::forward<Func>(fn)));
}

/* ── async() ────────────────────────────────────────────────────── */

template <class T> Pair<Promise<T>, PromiseResolver<T>> async() {
  return _::manual_promise<T>(nullptr);
}

} // namespace xpp

#endif // XPP_PROMISE_CORE_H
