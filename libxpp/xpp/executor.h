/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * executor.h - Thread-safe submission to a single loop or a pool of loops.
 */
#ifndef XPP_EXECUTOR_H
#define XPP_EXECUTOR_H

#include <atomic>
#include <cstddef>
#include <future>
#include <limits>
#include <new>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

#include <xpp/loom/mutex.h>
#include <xpp/result.h>
#include <xpp/spawn.h>
#include <xpp/vec.h>

namespace xpp {

/// Single-consumer result. Dropping the handle detaches the task. A join
/// observes the original exception, TaskCancelled, or ExecutorClosed.
template <class T> class JoinHandle {
public:
  JoinHandle(JoinHandle &&) noexcept            = default;
  JoinHandle &operator=(JoinHandle &&) noexcept = default;

  /// Transfer the result promise once. The handle can still request abort.
  Promise<T> join() {
    XPP_ASSERT(m_result, "join() called twice");
    return std::move(m_result);
  }

  /// Cooperative cancellation. An in-progress poll may finish first.
  void abort() const {
    m_waker.abort_task();
  }

private:
  explicit JoinHandle(std::pair<Promise<T>, PromiseWaker> task)
      : m_result(std::move(task.first)), m_waker(std::move(task.second)) {}

  Promise<T>   m_result;
  PromiseWaker m_waker;
  friend class Executor;
};

/// Copyable handle to one loop. Only its owner polls and destroys tasks.
class Executor {
public:
  static Executor current() {
    return Executor(_::LoopState::get(EventLoop::current()));
  }

  bool is_current() const {
    return m_loop->is_current_loop();
  }

  bool is_closed() const {
    return m_loop->stopping();
  }

  /// The callable is copied or moved at submission. Construct timers, I/O
  /// and other loop-bound promises inside it on the destination thread.
  template <class Func>
  auto
  spawn(Func &&fn) const -> JoinHandle<typename _::ReducePromise<_::StoredResult<Func>>::Type> {
    using T = typename _::ReducePromise<_::StoredResult<Func>>::Type;
    static_assert(!std::is_reference<T>::value, "executor tasks must return owned values");
    return JoinHandle<T>(_::submit(m_loop, xpp::lazy(std::forward<Func>(fn))));
  }

private:
  explicit Executor(_::LoopRef loop) : m_loop(std::move(loop)) {}
  _::LoopRef m_loop;
  friend class Runtime;
  template <class T> friend class JoinSet;
};

/// A fixed set of independent loop threads. A task stays on its selected
/// executor for its entire lifetime, including every wake and destruction.
class Runtime {
  using Startup = Result<Executor, const char *>;

public:
  explicit Runtime(size_t threads) {
    if (!threads) throw std::invalid_argument("Runtime requires at least one thread");
    const size_t max = std::numeric_limits<size_t>::max();
    if (threads > max / sizeof(std::thread) || threads > max / sizeof(Executor))
      throw std::length_error("Runtime thread count exceeds storage capacity");
    // Once a thread starts, recording it and its executor must not allocate.
    // Track each thread before waiting so shutdown() also joins a failed start.
    try {
      auto workers = m_workers.lock();
      if (workers->try_reserve(threads).is_err() || m_executors.try_reserve(threads).is_err())
        throw std::bad_alloc();
      for (size_t i = 0; i < threads; ++i) {
        std::promise<Startup> startup;
        auto                  ready = startup.get_future();
        workers->push_unchecked(std::thread(&Runtime::worker, std::move(startup)));
        auto result = ready.get();
        if (result.is_err()) throw std::runtime_error(result.unwrap_err());
        m_executors.push_unchecked(std::move(result).unwrap());
      }
    } catch (...) {
      shutdown();
      throw;
    }
  }

  Runtime(const Runtime &)            = delete;
  Runtime &operator=(const Runtime &) = delete;

  ~Runtime() {
    shutdown();
    // A task can own the last reference to its runtime. No worker accesses
    // this object after startup, so it is safe to finish shutdown on exit.
    auto workers = m_workers.lock();
    for (auto &thread : *workers) {
      if (thread.joinable()) thread.detach();
    }
  }

  /// Choose a loop round-robin. Keep a copy to pin related tasks together.
  Executor executor() const {
    const size_t index = m_next.fetch_add(1, std::memory_order_relaxed);
    return m_executors[index % m_executors.len()];
  }

  template <class Func>
  auto spawn(Func &&fn) const -> decltype(std::declval<Executor>().spawn(std::forward<Func>(fn))) {
    return executor().spawn(std::forward<Func>(fn));
  }

  /// Close admission and wake every worker. Safe from inside a task.
  void request_stop() const {
    for (const auto &executor : m_executors)
      executor.m_loop->request_stop();
  }

  /// On a worker this only requests stop, avoiding self-join and cycles.
  /// Other callers wait for all accepted tasks to finish or be cancelled.
  void shutdown() {
    request_stop();
    for (const auto &executor : m_executors) {
      if (executor.m_loop->is_owner()) return;
    }
    auto workers = m_workers.lock();
    for (auto &thread : *workers) {
      if (thread.joinable()) thread.join();
    }
  }

private:
  static void worker(std::promise<Startup> startup) {
    EventLoop loop;
    if (!loop) {
      startup.set_value(err("event loop setup failed"));
      return;
    }
    WaitScope scope(loop);
    try {
      startup.set_value(ok(Executor::current()));
    } catch (...) {
      startup.set_exception(std::current_exception());
      return;
    }
    const auto &state = _::LoopState::get(loop.handle());
    // Task exceptions go to their joins. A standalone callback failure
    // has no caller to rethrow to, so report it at the callback boundary.
    while (!state->stopping())
      xEventLoopRun(loop.handle(), X_RUN_WAIT);
  }

  loom::Mutex<Vec<std::thread>> m_workers;
  Vec<Executor>                 m_executors;
  mutable std::atomic<size_t>   m_next{0};
};

} // namespace xpp

#endif // XPP_EXECUTOR_H
