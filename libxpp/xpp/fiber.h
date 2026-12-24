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

#include <stdexcept>
#include <utility>

#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/promise/allocator.h>
#include <xpp/task/state.h>

#if XPP_FIBER
#include <x/base/event.h>
#include <x/base/fiber.h>
#endif

namespace xpp {

#if XPP_FIBER

/* ── Internal: fiber trampoline + cleanup ─────────────────────────── */

namespace _ {
namespace fiber {

struct Context : LoopTask {
  explicit Context(const LoopRef &loop)
      : waker(Arc<WakeState>::make(loop, &on_wake, this)), bindings(TaskContext::snapshot()) {
    cancel = &on_cancel;
  }

  ~Context() {
    if (task) task.as_deref()->release_fiber(entry);
  }

  // Always switch back to the actual resumer. A nested fiber's creator
  // may have parked, or even finished, since the previous switch.
  void resume() {
    auto        snapshot = bindings;
    TaskContext context(task.as_deref(), snapshot);
    auto *previous  = current_waker();
    current_waker() = &waker;
    waker->resumer  = xFiberCurrent() ? xFiberCurrent() : xFiberMain();
    // A resume can come from a different dispatch depth than the initial
    // call. Only code on this fiber's own stack may synchronously wait.
    waker->run_depth = xEventLoopRunDepth();
    waker->parked    = false;
    xFiberSwitch(waker->fiber);
    current_waker() = previous;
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
    // The suspended park observes stopping() and unwinds the user stack.
    static_cast<Context *>(task)->resume();
  }

  void (*destroy)(Context *);
  Arc<WakeState> waker;
  Bindings        bindings;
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
    pair.second.reject(std::make_exception_ptr(ExecutorClosed()));
    return std::move(pair.first);
  }

  struct State final : _::fiber::Context {
    State(const _::LoopRef &owner, Func &&fn, PromiseResolver<T> &&r)
        : Context(owner), func(std::forward<Func>(fn)), resolver(std::move(r)) {
      destroy = [](Context *ctx) {
        Own<State, _::PromiseNodeAllocator> owner(static_cast<State *>(ctx));
      };
    }

    static void trampoline(void *arg) {
      auto *self = static_cast<State *>(arg);
      try {
        _::invoke_and_resolve(self->resolver, self->func);
      } catch (...) {
        self->resolver.reject(std::current_exception());
      }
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
    state->resolver.reject(std::make_exception_ptr(std::runtime_error("xFiberCreate failed")));
    return std::move(pair.first);
  }
  if (parent) {
    if (!parent->track_fiber(state->entry, state->waker)) {
      xFiberDestroy(state->waker->fiber);
      state->resolver.reject(std::make_exception_ptr(_::CancelledJoin()));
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
