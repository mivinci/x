/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/coroutine.h — C++20 coroutine support for Promise<T>.
 *
 * Promise<T> is both a coroutine return type (via std::coroutine_traits)
 * and an awaitable (via ADL operator co_await). No Task<T> wrapper.
 *
 * Requires C++20 coroutines. Guarded by XPP_HAS_COROUTINES.
 */
#ifndef XPP_PROMISE_COROUTINE_H
#define XPP_PROMISE_COROUTINE_H

#include <xpp/compiler.h>
#include <xpp/panic.h>

#if !XPP_HAS_COROUTINES
#error "promise/coroutine.h requires C++20 coroutine support"
#endif

#include <coroutine>
#include <cstddef>
#include <cstdlib>
#include <type_traits>
#include <utility>

#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise/allocator.h>
#include <xpp/promise/core.h>
#include <xpp/promise/node.h>
#include <xpp/void.h>

namespace xpp {

/* ── Forward declarations ────────────────────────────────────────── */

template <class T> class PromiseAwaiter;

namespace _ {

/* ── AwaitState (type-erased) ────────────────────────────────────── */

struct AwaitState {
  virtual ~AwaitState()                       = default;
  virtual bool poll(const PromiseContext &cx, unsigned floor) = 0;
};

/* ── CoroutinePromiseNode<T> ─────────────────────────────────────── */

template <class T> class CoroutinePromiseNode : public PromiseNode<T> {
public:
  using ValueType = typename PromiseNode<T>::ValueType;

  std::coroutine_handle<> m_handle;
  Option<ValueType>       m_result;
  bool                    m_done = false;
#if XPP_HAS_EXCEPTIONS
  std::exception_ptr      m_exception;
#endif
  // The suspended frame owns its awaiter, including the child node and
  // result. The pointer is borrowed only until the next resume().
  AwaitState *m_await_state = nullptr;
  // A checkpoint can charge the current turn during await_suspend. Never
  // retain the context across a suspension or a move to another worker.
  const PromiseContext *m_context = nullptr;

  Option<ValueType> poll(const PromiseContext &cx) override {
    // Only the producer itself yields between bursts of ready awaits.
    // A nested operation can still use the entire shared poll budget.
    constexpr unsigned kProducerSlice = 2;
    unsigned           floor          = 0;
    if (cx.m_producer == this && cx.remaining_budget() > kProducerSlice)
      floor = cx.remaining_budget() - kProducerSlice;
    while (!m_done) {
      if (m_await_state && !m_await_state->poll(cx, floor)) return none;
      m_await_state = nullptr;
      m_context     = &cx;
      m_handle.resume();
      m_context = nullptr;
    }
#if XPP_HAS_EXCEPTIONS
    if (m_exception) std::rethrow_exception(m_exception);
#endif
    return std::move(m_result);
  }

  ~CoroutinePromiseNode() {
    // Always destroy: a completed coroutine (m_done) is suspended at its
    // final suspend point — destroy() is the only thing that frees its
    // frame. Skipping it when m_done leaked every finished coroutine.
    if (m_handle) m_handle.destroy();
  }
};

// The compiler supplies the frame size on both paths. Destruction can
// run on another worker or after the originating runtime has shut down.
struct CoroutineFrameAllocator {
  static void *operator new(size_t bytes) noexcept {
    void *frame = PromiseBlocks::take(PromiseBlocks::slot_for(bytes));
    return frame ? frame : std::malloc(bytes);
  }

  static void operator delete(void *frame, size_t bytes) noexcept {
    PromiseBlocks::release(frame, PromiseBlocks::slot_for(bytes));
  }
};

/* ── CoroutinePromise<T> (promise_type for Promise<T>, T != void) ── */

template <class T> class CoroutinePromise : public CoroutineFrameAllocator {
public:
  CoroutinePromiseNode<T> *m_node = nullptr;

  Promise<T> get_return_object() {
    auto *n     = _::promise::allocate<CoroutinePromiseNode<T>>(nullptr);
    m_node      = n;
    n->m_handle = std::coroutine_handle<CoroutinePromise>::from_promise(*this);
    return Promise<T>(_::OwnPromiseNode<T>(n));
  }

  std::suspend_always initial_suspend() noexcept {
    return {};
  }
  std::suspend_always final_suspend() noexcept {
    return {};
  }

  void return_value(T v) {
    m_node->m_result = Option<T>(std::forward<T>(v));
    m_node->m_done   = true;
  }

  void unhandled_exception() {
#if XPP_HAS_EXCEPTIONS
    m_node->m_exception = std::current_exception();
    m_node->m_done      = true;
#else
    XPP_PANIC("uncaught exception in a coroutine");
#endif
  }

  static Promise<T> get_return_object_on_allocation_failure() {
    return Promise<T>();
  }
};

/* ── CoroutinePromise<void> (promise_type for Promise<void>) ─────── */

template <> class CoroutinePromise<void> : public CoroutineFrameAllocator {
public:
  CoroutinePromiseNode<void> *m_node = nullptr;

  Promise<void> get_return_object() {
    auto *n     = _::promise::allocate<CoroutinePromiseNode<void>>(nullptr);
    m_node      = n;
    n->m_handle = std::coroutine_handle<CoroutinePromise<void>>::from_promise(*this);
    return Promise<void>(_::OwnPromiseNode<void>(n));
  }

  std::suspend_always initial_suspend() noexcept {
    return {};
  }
  std::suspend_always final_suspend() noexcept {
    return {};
  }

  void return_void() {
    m_node->m_result = Option<Void>(Void{});
    m_node->m_done   = true;
  }

  void unhandled_exception() {
#if XPP_HAS_EXCEPTIONS
    m_node->m_exception = std::current_exception();
    m_node->m_done      = true;
#else
    XPP_PANIC("uncaught exception in a coroutine");
#endif
  }

  static Promise<void> get_return_object_on_allocation_failure() {
    return Promise<void>();
  }
};

} // namespace _

/* ── PromiseAwaiter<T> ───────────────────────────────────────────── */

template <class T> class PromiseAwaiter final : private _::AwaitState {
public:
  explicit PromiseAwaiter(Promise<T> &&p) : m_promise(std::move(p)) {
    if (!m_promise) XPP_THROW_AS(std::logic_error, "co_await on empty promise");
  }

  bool await_ready() const noexcept {
    return false;
  }

  template <class P> bool await_suspend(std::coroutine_handle<P> h) noexcept {
    auto *parent = h.promise().m_node;
    if constexpr (std::is_void_v<T> && requires { parent->m_context; }) {
      if (m_promise.m_node.is(_::Checkpoint::Budget) && parent->m_context &&
          parent->m_context->remaining_budget()) {
        parent->m_context->consume_budget();
        return false;
      }
    }
    parent->m_await_state = this;
    return true;
  }

  T await_resume() {
#if XPP_HAS_EXCEPTIONS
    if (m_exception) std::rethrow_exception(m_exception);
#endif
    if constexpr (!std::is_void<T>::value) return std::move(m_value).unwrap();
  }

private:
  bool poll(const PromiseContext &cx, unsigned floor) override {
    if (cx.failed()) return false;
    unsigned   before = cx.remaining_budget();
#if XPP_HAS_EXCEPTIONS
    const bool outer = cx.m_undriven;
    try {
#endif
      if constexpr (std::is_void_v<T>) {
        if (before && m_promise.m_node.is(_::Checkpoint::Yield)) {
          m_promise = Promise<void>(_::Checkpoint::Budget);
          cx.reschedule();
          return false;
        }
        if (m_promise.m_node.is(_::Checkpoint::Budget)) return cx.consume_budget();
      }
      // Explicit checkpoints above retain their own yield and charge rules.
      if (before <= floor) {
        cx.reschedule();
        return false;
      }
      m_value = m_promise.m_node.get()->poll(cx);
      if (m_value) cx.completed(before);
      return m_value.is_some();
#if XPP_HAS_EXCEPTIONS
    } catch (...) {
      cx.completed(before);
      // A failed child has no further dependencies, even if a sibling
      // inside its all() had already returned pending.
      cx.m_undriven = outer;
      // Resume at the co_await expression so a surrounding catch in the
      // coroutine gets the first chance to handle the failure.
      m_exception = std::current_exception();
      return true;
    }
#endif
  }

  Promise<T>                        m_promise;
  Option<typename FixVoid<T>::Type> m_value;
#if XPP_HAS_EXCEPTIONS
  std::exception_ptr                m_exception;
#endif
};

/* ── operator co_await (ADL, rvalue) ─────────────────────────────── */

template <class T> PromiseAwaiter<T> operator co_await(Promise<T> &&p) {
  return PromiseAwaiter<T>(std::move(p));
}

} // namespace xpp

/* ── std::coroutine_traits specialization ────────────────────────── */

namespace std {

template <class T, class... Args> struct coroutine_traits<xpp::Promise<T>, Args...> {
  using promise_type = xpp::_::CoroutinePromise<T>;
};

} // namespace std

#endif // XPP_PROMISE_COROUTINE_H
