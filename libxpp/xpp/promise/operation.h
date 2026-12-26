/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * operation.h - Separate a resumable operation from any one wait.
 */

#ifndef XPP_PROMISE_OPERATION_H
#define XPP_PROMISE_OPERATION_H

#include <atomic>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/panic.h>
#include <xpp/promise/core.h>
#include <xpp/promise/relay.h>

namespace xpp {

/// Move-only operation. Each wait takes exclusive polling rights on its
/// first poll. Dropping a pending wait returns those rights. A result or
/// exception can be consumed only once. Borrowed buffers must stay alive
/// for the entire operation, including the intervals between waits.
template <class T> class Operation {
  struct State {
    explicit State(Promise<T> input)
        : node(_::_extract_node(std::move(input), "into_operation() on empty promise")) {}

    std::atomic<bool>    busy{false};
    _::WaitRelay         relay;
    _::OwnPromiseNode<T> node;
  };

  struct Wait final : _::PromiseNode<T> {
    explicit Wait(const Arc<State> &s) : state(s) {}
    ~Wait() override {
      detach();
    }

    void detach() {
      if (!active) return;
      if (state->relay.wake) state->relay.destination().take_waker();
      active = false;
      state->busy.store(false, std::memory_order_release);
    }

    void consume() {
      // A following continuation can borrow the completed producer.
      completed = std::move(state->node);
      detach();
    }

    Option<typename _::PromiseNode<T>::ValueType> poll(const PromiseContext &cx) override {
      if (!active) {
        if (state->busy.exchange(true, std::memory_order_acquire))
          XPP_THROW_AS(std::logic_error, "another operation wait is pending");
        active = true;
        if (!state->node) {
          detach();
          XPP_THROW_AS(std::logic_error, "operation already consumed");
        }
      }
      XPP_TRY {
        _::WaitRelay::Scope scope(cx, state->relay);
        if (state->relay.wake) (void)cx.waker();
        auto result = state->node->poll(cx);
        if (result || cx.failed()) consume();
        return result;
      }
      XPP_CATCH(...) {
        if (active) consume();
        XPP_RETHROW();
      }
    }

    Arc<State>           state;
    bool                 active = false;
    _::OwnPromiseNode<T> completed;
  };

public:
  Operation(Operation &&) noexcept            = default;
  Operation &operator=(Operation &&) noexcept = default;
  Operation(const Operation &)                = delete;
  Operation &operator=(const Operation &)     = delete;

  Promise<T> wait() & {
    if (!m_state) XPP_THROW_AS(std::logic_error, "wait() on moved operation");
    return Promise<T>(_::OwnPromiseNode<T>(_::promise::allocate<Wait>(nullptr, m_state)));
  }

private:
  explicit Operation(Promise<T> input) : m_state(Arc<State>::make(std::move(input))) {}
  Arc<State> m_state;
  friend class Promise<T>;
};

template <class T> Operation<T> Promise<T>::into_operation() && {
  return Operation<T>(std::move(*this));
}

} // namespace xpp

#endif // XPP_PROMISE_OPERATION_H
