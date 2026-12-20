/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * spawn.h - xpp::spawn(): drive a promise chain to completion on the
 *           event loop, without a fiber and without a blocking await.
 *
 * Mirrors tokio::spawn: the promise is polled on the event loop; whenever
 * it suspends, its waker is registered with the suspension source (e.g.
 * an mpsc channel). Wakes queue a poll step on the owning loop.
 *
 * Returns a Promise that resolves with the chain's
 * result (ignore it for fire-and-forget, await it for the value):
 *
 *   auto handle = xpp::spawn(http_get("/a"));      // await for result
 *   xpp::spawn([] { use(result); });               // fire-and-forget
 *
 * Spawned chains run on the event loop that was current at spawn()
 * time (the caller must be inside a WaitScope).
 *
 * The loop owns detached tasks through completion or shutdown.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_SPAWN_H
#define XPP_SPAWN_H

#include <atomic>
#include <exception>
#include <utility>

#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/promise_combinators.h>
#include <xpp/promise_context.h>
#include <xpp/promise_waker.h>

namespace xpp {

namespace _ {

template <class T>
void resolve_spawn_result(PromiseResolver<T> &r, Option<typename PromiseNode<T>::ValueType> &v) {
  r.resolve(std::move(v).unwrap());
}

template <> inline void resolve_spawn_result<void>(PromiseResolver<void> &r, Option<Void> &v) {
  (void)v;
  r.resolve();
}

// The initial queue entry transfers ownership to the loop. Once started,
// only the owner touches the driver. Wakers hold a separate notification
// state whose target is detached before the driver or node is destroyed.
template <class T, class Output> struct SpawnState final : ReadyTask, LoopTask {
  SpawnState(const LoopRef &loop, Promise<T> &&promise, Output out)
      : node(_extract_node(std::move(promise))),
        waker(Arc<WakeState>::make(loop, &on_wake, nullptr)), output(std::move(out)) {
    dispatch = &start;
    cancel   = &on_cancel;
    // The initial submission already guarantees a poll, even if aborted
    // before start() runs. Coalesce those wakes into the initial entry.
    waker.state()->queued.store(true, std::memory_order_relaxed);
  }

  // Publication transfers ownership. Another thread may delete the task
  // before enqueue returns. Callers must retain their wake handle first.
  void schedule(const LoopRef &loop) {
    if (!loop->enqueue(this)) fail(std::make_exception_ptr(ExecutorClosed()));
  }

  static void start(ReadyTask *task, bool closing) {
    auto *self = static_cast<SpawnState *>(task);
    if (closing) {
      self->fail(std::make_exception_ptr(TaskCancelled()));
      return;
    }
    auto &state  = *self->waker.state();
    state.target = self;
    state.loop.as_deref()->track(self);
    state.queued.exchange(false, std::memory_order_acq_rel);
    self->poll();
  }

  static void on_cancel(LoopTask *task) {
    static_cast<SpawnState *>(task)->fail(std::make_exception_ptr(TaskCancelled()));
  }

  static void on_wake(void *arg) {
    auto *self = static_cast<SpawnState *>(arg);
    // An explicit nested C loop run can dispatch a wake during this poll.
    // Defer the next poll until the current call returns pending.
    if (self->polling)
      self->repoll = true;
    else
      self->poll();
  }

  void detach() {
    if (waker.state()->target) {
      waker.state()->detach();
      xListDel(this);
    }
    node.reset();
  }

  void fail(std::exception_ptr error) {
    detach();
    output(none, std::move(error));
    delete this;
  }

  void poll() {
    auto &state = *waker.state();
    auto *loop  = state.loop.as_deref();
    polling     = true;
    try {
      if (state.aborted.load(std::memory_order_acquire) || loop->stopping()) throw TaskCancelled();
      PromiseContext cx(waker);
      auto           result = node->poll(cx);
      polling               = false;
      if (result.is_some()) {
        detach();
        output(std::move(result), nullptr);
        delete this;
      } else if (repoll) {
        repoll = false;
        waker.wake();
      }
    } catch (...) {
      fail(std::current_exception());
    }
  }

  OwnPromiseNode<T>  node;
  PromiseWaker       waker;
  Output             output;
  bool               polling = false;
  bool               repoll  = false;
};

// The same driver can publish to one join promise or a JoinSet queue.
template <class T> struct JoinOutput {
  PromiseResolver<T> resolver;

  void operator()(Option<typename PromiseNode<T>::ValueType> &&result, std::exception_ptr error) {
    if (error)
      resolver.reject(std::move(error));
    else
      resolve_spawn_result(resolver, result);
  }
};

template <class T>
std::pair<Promise<T>, PromiseWaker> submit(const LoopRef &loop, Promise<T> promise) {
  auto  out   = manual_promise<T>(&loop);
  auto *task  = new SpawnState<T, JoinOutput<T>>(loop, std::move(promise),
                                                  JoinOutput<T>{std::move(out.second)});
  auto  waker = task->waker;
  task->schedule(loop);
  return {std::move(out.first), std::move(waker)};
}

} // namespace _

/**
 * @brief Drive a promise chain to completion on the event loop.
 *
 * The chain is polled on the current event loop (the caller must be
 * inside a WaitScope). When the chain suspends (e.g. awaiting an mpsc
 * channel), its waker is registered with the suspension source. Wakes
 * coalesce into a queued poll step, so the chain progresses without a fiber
 * and without a blocking await loop. The returned promise receives the
 * value or exception. Dropping it detaches the task.
 *
 * @throws std::logic_error if @p p is empty.
 */
template <class T> Promise<T> spawn(Promise<T> p) {
  if (!p) throw std::logic_error("spawn() on empty promise");
  return _::submit(_::LoopState::get(EventLoop::current()), std::move(p)).first;
}

/**
 * @brief Queue a callable and return a promise for its result.
 *
 * Convenience overload mirroring tokio::spawn(async { ... }): the
 * callable is wrapped via xpp::lazy (its return value is flattened if
 * it returns a Promise). The callable runs on the event loop.
 *
 * @par Waiting for asynchronous work
 * Return a Promise (including a .then() chain) or use co_await in a
 * coroutine. A synchronous .await() on the dispatch stack throws
 * BlockingAwaitError before polling. For sequential blocking-style
 * code, return an xpp::fiber() that performs the waits on its own stack.
 * Observe task errors through the returned promise.
 *
 * @par Coroutine lambdas and closure lifetime
 * A lambda coroutine's frame stores the closure *pointer* (`this`),
 * not a copy of the closure object. Passing a coroutine lambda directly
 * to spawn() is safe — the lazy node keeps a heap copy of the closure
 * for the chain's lifetime. But the pattern
 * @code
 *   auto make = [&]() -> Promise<void> { ... };
 *   xpp::spawn(make());
 * @endcode
 * requires `make` to outlive the spawned chain: if the closure lives on
 * a stack frame that dies before the chain is polled (e.g. an outer
 * plain lambda running inside a poll callback), the deferred poll
 * resumes the coroutine through a dangling closure pointer and crashes.
 * Prefer passing the lambda itself, or use a named coroutine function
 * (whose arguments are copied into the frame).
 */
template <class Func> auto spawn(Func &&fn) -> decltype(xpp::lazy(std::forward<Func>(fn))) {
  return spawn(xpp::lazy(std::forward<Func>(fn)));
}

} // namespace xpp

#endif // XPP_SPAWN_H
