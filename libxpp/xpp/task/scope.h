/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * scope.h - Explicit membership in a structured task group.
 */

#ifndef XPP_TASK_SCOPE_H
#define XPP_TASK_SCOPE_H

#include <cstdint>
#include <type_traits>
#include <utility>

#include <xpp/compiler.h>
#include <xpp/panic.h>
#include <xpp/promise/error.h>
#include <xpp/task/blocking.h>
#include <xpp/task/spawn.h>

namespace xpp {

namespace process {
class Command;
}

namespace task {
template <class T> class JoinSet;
class Scope;
} // namespace task
namespace _ {
template <class Func> struct ScopeCall;
task::Scope root_scope(const PromiseWaker &wake);
} // namespace _

namespace task {

/// A copy identifies the group without keeping it alive. Only members of
/// the innermost scope can submit children or signal the whole group.
class Scope {
public:
  template <class Func, class... Args>
  JoinHandle<_::TaskResult<Func, Args...>> spawn(Func &&fn, Args &&...args) const {
    auto options = child();
    return _::submit_current(_::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...),
                             options);
  }

  /// Run a synchronous child on the runtime's blocking pool. The scope
  /// waits for its return and cleanup even if the handle has been dropped.
  template <class Func, class... Args>
  JoinHandle<_::TaskResult<Func, Args...>> spawn_blocking(Func &&fn, Args &&...args) const {
    auto options = child();
    return _::submit_blocking(_::blocking_runtime(),
                              _::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...),
                              options);
  }

  template <class Func, class... Args>
  JoinHandle<_::TaskResult<Func, Args...>> spawn_local(Func &&fn, Args &&...args) const {
    auto options = child();
    return _::submit(_::current_loop(),
                     _::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...), options);
  }

  /// Stop the service and its descendants once the submitting task's body
  /// and ordinary children finish. The scope's grace period applies.
  template <class Func, class... Args>
  JoinHandle<_::TaskResult<Func, Args...>> spawn_service(Func &&fn, Args &&...args) const {
    auto options = child(true);
    return _::submit_current(_::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...),
                             options);
  }

  /// Pin a service to the submitting worker's event loop.
  template <class Func, class... Args>
  JoinHandle<_::TaskResult<Func, Args...>> spawn_local_service(Func &&fn, Args &&...args) const {
    auto options = child(true);
    return _::submit(_::current_loop(),
                     _::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...), options);
  }

  void cancel() const {
    member()->scope()->request_cancel();
  }

  void abort() const {
    member()->scope()->request_abort();
  }

  bool is_cancelled() const {
    return member()->scope()->is_cancelled();
  }

private:
  explicit Scope(const _::TaskRef &root) : m_group(root) {}

  // A polling member keeps its ancestors alive. Comparing weak identities
  // avoids an extra strong reference and never promotes an unrelated task.
  _::TaskState *member() const {
    auto *current = _::TaskContext::current_task();
    if (current && current->in_scope(m_group)) return current;
    if (m_group.is_expired()) XPP_THROW(ExecutorClosed(), "xpp executor closed");
    XPP_THROW_AS(std::logic_error, "caller is not a member of this task scope");
  }

  _::TaskOptions child(bool service = false) const {
    _::TaskOptions options;
    options.parent  = member();
    options.service = service;
    return options;
  }

  ArcWeak<_::TaskState> m_group;
  friend class process::Command;
  friend Scope _::root_scope(const PromiseWaker &);
  template <class Func> friend struct _::ScopeCall;
  template <class T> friend class JoinSet;
};

} // namespace task

namespace _ {

// A service that owns a task driver may expose its lifetime to the handler.
// Only the matching scope can obtain this capability, and a pinned driver
// does not need to allocate the task tree until the handler asks for it.
inline task::Scope root_scope(const PromiseWaker &wake) {
  auto *root = TaskState::scope_owner(wake);
  if (!root) XPP_THROW_AS(std::logic_error, "not in the owning task");
  return task::Scope(root->ref());
}

// Construct the weak capability only once the body is polling under the
// new task identity. Keep the factory alive while its returned chain runs.
template <class Func> struct ScopeCall {
  Func fn;

  auto operator()() -> StoredResult<Func, task::Scope> {
    return fn(task::Scope(TaskContext::current_task()->ref()));
  }
};

template <class T, bool Timed> struct ScopeOutput {
  using Result = T;
  using Value  = typename PromiseNode<T>::ValueType;
  static Option<Value> ready(Option<Value> value) {
    return value;
  }
  static Option<Value> expired() {
    XPP_THROW(ScopeExpired(), "xpp scope deadline expired");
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
      if (!loop) XPP_THROW_AS(std::logic_error, "task::scope requires an event loop");
      TaskOptions options;
      options.parent     = TaskContext::task();
      options.scope      = true;
      options.timeout_ms = m_timeout;
      options.grace_ms   = m_grace;
      auto submitted     = submit(LoopState::get(loop), std::move(m_body), options);
      m_task             = submitted.m_task.take();
      m_join             = _extract_node(submitted.join());
    }
    XPP_TRY {
      auto result = m_join->poll(cx);
#if !XPP_HAS_EXCEPTIONS
      if (cx.failed()) {
        m_task       = none;
        auto failure = cx.take_failure();
        if (Timed && failure.origin == Failure::Deadline) return Output::expired();
        return cx.fail(failure);
      }
#endif
      if (!result) return none;
      m_task = none;
      return Output::ready(std::move(result));
    }
    XPP_CATCH(const ScopeExpired &) {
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

#endif // XPP_TASK_SCOPE_H
