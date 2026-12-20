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
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <xpp/spawn.h>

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
    auto *state = m_waker.state();
    if (state && !state->aborted.exchange(true, std::memory_order_acq_rel)) m_waker.wake();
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
};

/// A fixed set of independent loop threads. A task stays on its selected
/// executor for its entire lifetime, including every wake and destruction.
class Runtime {
public:
  explicit Runtime(size_t threads) {
    if (!threads) throw std::invalid_argument("Runtime requires at least one thread");
    m_workers.reserve(threads);
    m_executors.reserve(threads);
    try {
      for (size_t i = 0; i < threads; ++i) {
        std::promise<Executor> startup;
        auto                   ready = startup.get_future();
        m_workers.emplace_back(&Runtime::worker, std::move(startup));
        m_executors.push_back(ready.get());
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
    for (auto &thread : m_workers) {
      if (thread.joinable()) thread.detach();
    }
  }

  /// Choose a loop round-robin. Keep a copy to pin related tasks together.
  Executor executor() const {
    const size_t index = m_next.fetch_add(1, std::memory_order_relaxed);
    return m_executors[index % m_executors.size()];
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
    std::lock_guard<std::mutex> lock(m_join_mutex);
    for (auto &thread : m_workers) {
      if (thread.joinable()) thread.join();
    }
  }

private:
  static void worker(std::promise<Executor> startup) {
    EventLoop loop;
    if (!loop) {
      startup.set_exception(std::make_exception_ptr(std::runtime_error("event loop setup failed")));
      return;
    }
    WaitScope scope(loop);
    try {
      startup.set_value(Executor::current());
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

  std::vector<std::thread>    m_workers;
  std::vector<Executor>       m_executors;
  mutable std::atomic<size_t> m_next{0};
  std::mutex                  m_join_mutex;
};

} // namespace xpp

#endif // XPP_EXECUTOR_H
