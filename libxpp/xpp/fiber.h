/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * fiber.h - xpp::fiber() — start a Promise-driven fiber (stackful coroutine).
 *
 * The single public API: xpp::fiber(stack_size, func).
 * Creates a fiber that runs func() on its own stack. Inside the fiber,
 * Promise::await() transparently suspends instead of blocking the event
 * loop. The fiber resumes when the promise resolves.
 *
 * Returns a Promise<T> where T is the stored callable's result. The promise resolves
 * when func() returns.
 *
 * Usage:
 *
 *   auto p = xpp::fiber(65536, []() {
 *     auto a = http_get("/a").await();  // suspends fiber, not the event loop
 *     auto b = http_get("/b").await();
 *     return a + b;
 *   });
 *   // p is a Promise<int> — .then() / .await() as usual
 *
 *   loop.run();  // drives all I/O and fiber resumes
 *
 * This module requires XPP_FIBER (CMake option, links xbase for xFiber* API).
 * Without XPP_FIBER this header is empty — Promise::await() uses the
 * blocking path exclusively.
 *
 * C++11-compatible (requires XPP_FIBER at compile time).
 */

#ifndef XPP_FIBER_H
#define XPP_FIBER_H

#include <utility>

#include <xpp/compiler.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/promise/allocator.h>
#include <xpp/promise/error.h>
#include <xpp/promise/waker.h>
#include <xpp/task/state.h>

#if XPP_FIBER
#include <x/base/event.h>
#include <x/base/fiber.h>
#if X_TRACING
#include <x/base/trace.h>
#endif
#endif

#if XPP_FIBER && X_TRACING
#include <xpp/tracing/span.h>
#endif

namespace xpp {

#if XPP_FIBER

/* ── Internal: fiber trampoline + cleanup ─────────────────────────── */

namespace _ {
namespace fiber {

struct Context : LoopTask {
  explicit Context(const LoopRef &loop)
      : waker(WakeRef::make(loop, &on_wake, this)), bindings(TaskContext::snapshot())
#if X_TRACING
        ,
        trace(tracing::_::snapshot()), task_id(xTraceCurrent().task_id)
#endif
  {
#if X_TRACING
    if (!trace.subscriber && !trace.span) trace.subscriber = tracing::current();
#endif
    cancel = &on_cancel;
  }

  ~Context() {
    if (task) task.as_deref()->release_fiber(entry);
  }

  // Always switch back to the actual resumer. A nested fiber's creator
  // may have parked, or even finished, since the previous switch.
  void resume() {
#if X_TRACING
    tracing::_::ActivationFrame *const resumer_active = tracing::_::active();
    const xTraceContext                resumer_native = xTraceCurrent();
    xTraceLoopScope                    fiber_scope;
    fiber_scope.sink   = saved_active ? tracing::_::default_loop_sink() : nullptr;
    fiber_scope.active = saved_active != nullptr;
    const xTraceLoopScope resumer_loop_scope = xTraceSwapLoopScope(fiber_scope);
#endif
    auto        snapshot = bindings;
    TaskContext context(task.as_deref(), snapshot);
    auto       *previous = current_waker();
    current_waker()      = &waker;
    waker->resumer       = xFiberCurrent() ? xFiberCurrent() : xFiberMain();
    // A resume can come from a different dispatch depth than the initial
    // call. Only code on this fiber's own stack may synchronously wait.
    waker->run_depth = xEventLoopRunDepth();
    waker->parked    = false;
#if X_TRACING
    for (auto *frame = saved_active; frame; frame = frame->previous)
      frame->depth = waker->run_depth;
    tracing::_::active() = saved_active;
    xTraceSwap(saved_native);
#endif
    xFiberSwitch(waker->fiber);
    current_waker() = previous;
#if X_TRACING
    saved_active = tracing::_::active();
    saved_native = xTraceCurrent();
    xTraceSwapLoopScope(resumer_loop_scope);
    tracing::_::active() = resumer_active;
    xTraceSwap(resumer_native);
#endif
    if (!waker->parked) {
      // Back on the resumer's stack. No cleanup post can be lost at close.
      waker->detach();
      xListDel(this);
      xFiberDestroy(waker->fiber);
      waker->fiber = nullptr;
      destroy(this);
    }
  }

  static void on_wake(void *arg) {
    auto *ctx = static_cast<Context *>(arg);
    if (ctx->waker->parked &&
        ctx->waker->notification.load(std::memory_order_acquire) == WakeState::Notified)
      ctx->resume();
  }

  static void on_cancel(LoopTask *task) {
    // Resume on the fiber stack so a checked wait can return cancellation.
    static_cast<Context *>(task)->resume();
  }

  void (*destroy)(Context *);
  WakeRef        waker;
  Bindings       bindings;
#if X_TRACING
  tracing::_::Snapshot         trace;
  uint64_t                     task_id;
  tracing::_::ActivationFrame *saved_active = nullptr;
  xTraceContext                saved_native = xTraceContext();
#endif
  Option<TaskRef> task;
  FiberEntry      entry;
};

} // namespace fiber
} // namespace _

/* ── xpp::fiber() ─────────────────────────────────────────────────── */

/**
 * @brief Start a Promise-driven fiber with a custom stack size.
 *
 * @param stack_size  Stack size in bytes. 0 uses the default (64 KiB).
 * @param func        Callable to run on the fiber's stack.
 *                    Signature: T func() or void func().
 * @return Promise<T> that resolves when func() returns.
 *
 * The fiber starts executing immediately (before this function returns).
 * If func() calls Promise::await() on a pending promise, the fiber
 * suspends via xFiberSwitch and the event loop keeps running.  When
 * the promise resolves, the waker queues a resume on the owning loop.
 * The resumer regains control when this fiber parks again or finishes.
 *
 * The returned Promise is safe to use like any other Promise:
 * chain with .then(), race(), or .await().
 */
template <typename Func>
auto fiber(size_t stack_size, Func &&func) -> Promise<_::StoredResult<Func>> {
  using T = _::StoredResult<Func>;

  const auto &loop = _::LoopState::get(EventLoop::current());
  auto        pair = _::manual_promise<T>(&loop);
  if (loop->closed()) {
    pair.second.reject(AsyncError::ExecutorClosed);
    return std::move(pair.first);
  }

  struct State final : _::fiber::Context {
    State(const _::LoopRef &owner, Func &&fn, PromiseResolver<T> &&r)
        : Context(owner), func(std::forward<Func>(fn)), resolver(std::move(r)) {
      destroy = [](Context *ctx) {
        auto *self = static_cast<State *>(ctx);
#if X_TRACING
        tracing::_::TaskActivation activation(self->trace, self->task_id);
#endif
        Own<State, _::PromiseNodeAllocator> owner(self);
      };
    }

    static void trampoline(void *arg) {
      auto *self = static_cast<State *>(arg);
#if X_TRACING
      {
        tracing::_::TaskActivation activation(self->trace, self->task_id);
#endif
        XPP_TRY {
          _::invoke_and_resolve(self->resolver, self->func);
        }
        XPP_CATCH(...) {
          self->resolver.reject(_::current_failure());
        }
#if X_TRACING
      }
#endif
      xFiberSwitch(self->waker->resumer);
    }

    typename std::decay<Func>::type func;
    PromiseResolver<T>              resolver;
  };

  Own<State, _::PromiseNodeAllocator> state(
    _::promise::allocate<State>(nullptr, loop, std::forward<Func>(func), std::move(pair.second)));
  // Materializing a standalone parent's task tree can allocate. Do this
  // before taking ownership of the native stack.
  auto *parent        = _::TaskContext::task();
  state->waker->fiber = xFiberCreate(stack_size, &State::trampoline, state.get());
  if (!state->waker->fiber) {
    state->resolver.reject(_::submission_failure("xFiberCreate failed"));
    return std::move(pair.first);
  }
  if (parent) {
    if (!parent->track_fiber(state->entry, state->waker)) {
      xFiberDestroy(state->waker->fiber);
      state->resolver.reject(_::cancelled_join());
      return std::move(pair.first);
    }
    state->task = parent->ref();
  }
  loop->track_fiber(state.get());
  state.release()->resume();
  return std::move(pair.first);
}

/**
 * @brief Start a Promise-driven fiber with the default stack size (64 KiB).
 */
template <typename Func> auto fiber(Func &&func) -> Promise<_::StoredResult<Func>> {
  return fiber(0, std::forward<Func>(func));
}

#endif // XPP_FIBER

} // namespace xpp

#endif // XPP_FIBER_H
