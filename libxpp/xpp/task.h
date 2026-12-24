/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * task.h - Task submission, cooperative scheduling and structured concurrency.
 */

#ifndef XPP_TASK_H
#define XPP_TASK_H

#include <cstdint>
#include <stdexcept>
#include <utility>

#include <xpp/executor.h>
#include <xpp/join_set.h>
#include <xpp/task/local.h>
#include <xpp/task/scope.h>

namespace xpp {
namespace _ {

class YieldNode final : public PromiseNode<void> {
public:
  Option<Void> poll(const PromiseContext &cx) override {
    if (m_yielded) return Void{};
    m_yielded = true;
    cx.reschedule();
    return none;
  }

private:
  bool m_yielded = false;
};

class BudgetNode final : public PromiseNode<void> {
public:
  Option<Void> poll(const PromiseContext &cx) override {
    if (!cx.consume_budget()) return none;
    return Void{};
  }
};

template <class T, bool Timed> struct ScopeOutput {
  using Result = T;
  using Value  = typename PromiseNode<T>::ValueType;
  static Option<Value> ready(Option<Value> value) {
    return value;
  }
  static Option<Value> expired() {
    throw ScopeExpired();
  }
};

template <class T> struct ScopeOutput<T, true> {
  using Value  = typename PromiseNode<T>::ValueType;
  using Result = Option<Value>;
  static Option<Result> ready(Result value) {
    return Option<Result>(std::move(value));
  }
  static Option<Result> expired() {
    return Result(none);
  }
};

// Start on the first poll so queueing and the entire subtree are covered
// by the same deadline. A dropped wait asks the scope to wind down. The
// parent still owns it until all accepted children have left.
template <class T, bool Timed>
class ScopeNode final : public PromiseNode<typename ScopeOutput<T, Timed>::Result> {
  using Output = ScopeOutput<T, Timed>;
  using Value  = typename PromiseNode<typename Output::Result>::ValueType;

public:
  ScopeNode(Promise<T> body, uint64_t timeout, uint64_t grace)
      : m_body(std::move(body)), m_timeout(timeout), m_grace(grace) {}

  ~ScopeNode() override {
    if (m_task) m_task.as_deref()->abandon_scope();
  }

  Option<Value> poll(const PromiseContext &cx) override {
    if (!m_join) {
      if (Timed && !m_timeout) return Output::expired();
      auto loop = xEventLoopCurrent();
      if (!loop) throw std::logic_error("task::scope requires an event loop");
      TaskOptions options;
      options.parent     = TaskContext::task();
      options.scope      = true;
      options.timeout_ms = m_timeout;
      options.grace_ms   = m_grace;
      auto submitted     = submit(LoopState::get(loop), std::move(m_body), options);
      m_task             = submitted.m_task.take();
      m_join             = _extract_node(submitted.join());
    }
    try {
      auto result = m_join->poll(cx);
      if (!result) return none;
      m_task = none;
      return Output::ready(std::move(result));
    } catch (const ScopeExpired &) {
      m_task = none;
      return Output::expired();
    }
  }

private:
  Promise<T>        m_body;
  uint64_t          m_timeout;
  uint64_t          m_grace;
  Option<TaskRef>   m_task;
  OwnPromiseNode<T> m_join;
};

} // namespace _

namespace task {

using xpp::JoinSet;

/// Give other runnable tasks an opportunity to run.
inline Promise<void> yield_now() {
  return Promise<void>(_::OwnPromiseNode<void>(_::promise::allocate<_::YieldNode>(nullptr)));
}

/// Charge one step of a compute loop and yield if the turn is exhausted.
inline Promise<void> consume_budget() {
  return Promise<void>(_::OwnPromiseNode<void>(_::promise::allocate<_::BudgetNode>(nullptr)));
}

inline bool is_cancelled() {
  if (auto *root = _::TaskContext::local_root())
    return root->wake->stop_requested.load(std::memory_order_acquire);
  auto *current = _::TaskContext::task();
  return current && current->is_cancelled();
}

/// Wait for the current task's cooperative stop signal.
inline Promise<void> cancelled() {
  auto *current = _::TaskContext::task();
  if (!current) throw std::logic_error("task::cancelled requires a running task");
  return current->cancelled();
}

/// Join the body and every child it starts. A failure cancels the group.
template <class Func> Promise<_::TaskResult<Func, Scope>> scope(Func &&fn, uint64_t grace_ms = 0) {
  using T    = _::TaskResult<Func, Scope>;
  auto *node = _::promise::allocate<_::ScopeNode<T, false>>(
    nullptr, xpp::lazy(_::ScopeCall<typename std::decay<Func>::type>{std::forward<Func>(fn)}),
    UINT64_MAX, grace_ms);
  return Promise<T>(_::OwnPromiseNode<T>(node));
}

/// Return None on this scope's deadline, after any grace period and
/// mandatory cleanup. An earlier exception keeps its original type.
template <class Func>
Promise<Option<typename FixVoid<_::TaskResult<Func, Scope>>::Type>>
scope_for(uint64_t timeout_ms, Func &&fn, uint64_t grace_ms = 0) {
  using T      = _::TaskResult<Func, Scope>;
  using Result = Option<typename FixVoid<T>::Type>;
  auto *node   = _::promise::allocate<_::ScopeNode<T, true>>(
    nullptr, xpp::lazy(_::ScopeCall<typename std::decay<Func>::type>{std::forward<Func>(fn)}),
    timeout_ms, grace_ms);
  return Promise<Result>(_::OwnPromiseNode<Result>(node));
}

} // namespace task
} // namespace xpp

#endif // XPP_TASK_H
