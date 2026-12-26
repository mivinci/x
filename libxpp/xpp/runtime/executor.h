/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * executor.h - Thread-safe submission to one event loop.
 */

#ifndef XPP_RUNTIME_EXECUTOR_H
#define XPP_RUNTIME_EXECUTOR_H

#include <utility>

#include <xpp/panic.h>
#include <xpp/task/spawn.h>
#include <xpp/vec.h>

namespace xpp {

namespace task {
template <class T> class JoinSet;
}

/// Copyable handle to one loop. Only its owner polls and destroys tasks.
class Executor {
public:
  static Executor current() {
    return Executor(_::current_loop());
  }

  bool is_current() const {
    return m_loop->is_current_loop();
  }

  bool is_closed() const {
    return m_loop->closed();
  }

  /// The callable is copied or moved at submission. Construct timers, I/O
  /// and other loop-bound promises inside it on the destination thread.
  template <class Func, class... Args>
  task::JoinHandle<_::TaskResult<Func, Args...>> spawn(Func &&fn, Args &&...args) const {
    return _::submit(m_loop, _::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...));
  }

  /// A snapshot in startup order. A standalone loop is its own worker set.
  static Vec<Executor> current_workers() {
    auto current = Executor::current();
    auto runtime = current.m_loop->runtime();
    if (!runtime) {
      Vec<Executor> result(1);
      result.push(std::move(current));
      return result;
    }
    const auto   &workers = runtime.as_deref()->workers;
    Vec<Executor> result(workers.len());
    for (const auto &worker : workers) {
      auto loop = worker.upgrade();
      if (!loop) XPP_THROW(ExecutorClosed(), "xpp executor closed");
      result.push(Executor(loop.take()));
    }
    return result;
  }

private:
  explicit Executor(_::LoopRef loop) : m_loop(std::move(loop)) {}
  _::LoopRef m_loop;
  friend class Runtime;
  template <class T> friend class task::JoinSet;
};

} // namespace xpp

#endif // XPP_RUNTIME_EXECUTOR_H
