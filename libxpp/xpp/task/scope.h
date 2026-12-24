/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * scope.h - Explicit membership in a structured task group.
 */

#ifndef XPP_TASK_SCOPE_H
#define XPP_TASK_SCOPE_H

#include <stdexcept>
#include <utility>

#include <xpp/spawn.h>

namespace xpp {

template <class T> class JoinSet;
namespace task {
class Scope;
}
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

  template <class Func, class... Args>
  JoinHandle<_::TaskResult<Func, Args...>> spawn_local(Func &&fn, Args &&...args) const {
    auto options = child();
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
    if (m_group.is_expired()) throw ExecutorClosed();
    throw std::logic_error("caller is not a member of this task scope");
  }

  _::TaskOptions child() const {
    _::TaskOptions options;
    options.parent = member();
    return options;
  }

  ArcWeak<_::TaskState> m_group;
  friend Scope          _::root_scope(const PromiseWaker &);
  template <class Func> friend struct _::ScopeCall;
  template <class T> friend class xpp::JoinSet;
};

} // namespace task

namespace _ {

// A service that owns a task driver may expose its lifetime to the handler.
// Only the matching root can obtain this capability, and a pinned driver
// does not need to allocate the task tree until the handler asks for it.
inline task::Scope root_scope(const PromiseWaker &wake) {
  auto *root = TaskState::scope_owner(wake);
  if (!root) throw std::logic_error("not in the owning task");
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

} // namespace _
} // namespace xpp

#endif // XPP_TASK_SCOPE_H
