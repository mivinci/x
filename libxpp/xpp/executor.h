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

#include <xpp/result.h>
#include <xpp/spawn.h>
#include <xpp/sys/mutex.h>
#include <xpp/vec.h>

namespace xpp {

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
  JoinHandle<_::TaskResult<Func, Args...>> spawn(Func &&fn, Args &&...args) const {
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
      if (!loop) throw ExecutorClosed();
      result.push(Executor(loop.take()));
    }
    return result;
  }

private:
  explicit Executor(_::LoopRef loop) : m_loop(std::move(loop)) {}
  _::LoopRef m_loop;
  friend class Runtime;
  template <class T> friend class JoinSet;
};

/// Workers share runnable tasks. Each poll has a single owner. A later
/// poll or cancellation can run on another worker. Use executor() to pin.
class Runtime {
  using Startup = Result<Executor, const char *>;

public:
  /// A caller-driven runtime. Its creator drives the loop in block_on()
  /// and during shutdown. No pool or worker thread is allocated.
  Runtime() : m_state(_::RuntimeRef::make(false)), m_loop(EventLoop{}) {
    if (!m_loop.unwrap()) throw std::runtime_error("event loop setup failed");
    WaitScope scope(m_loop.unwrap());
    auto      executor = Executor::current();
    executor.m_loop->attach(m_state);
    m_state->workers.push(ArcWeak<_::LoopState>(executor.m_loop));
    m_executors.push(std::move(executor));
  }

  /// Start a pool, including a separate worker for Runtime(1).
  explicit Runtime(size_t threads) {
    if (!threads) throw std::invalid_argument("Runtime requires at least one thread");
    const size_t max = std::numeric_limits<size_t>::max();
    if (threads > max / sizeof(std::thread) || threads > max / sizeof(Executor))
      throw std::length_error("Runtime thread count exceeds storage capacity");
    // Once a thread starts, recording it and its executor must not allocate.
    // Track each thread before waiting so shutdown() also joins a failed start.
    try {
      auto workers = m_workers.lock();
      if (workers->try_reserve(threads).is_err() || m_executors.try_reserve(threads).is_err() ||
          m_state->workers.try_reserve(threads).is_err())
        throw std::bad_alloc();
      for (size_t i = 0; i < threads; ++i) {
        std::promise<Startup> startup;
        auto                  ready = startup.get_future();
        workers->push_unchecked(std::thread(&Runtime::worker, m_state, std::move(startup)));
        auto result = ready.get();
        if (result.is_err()) throw std::runtime_error(result.unwrap_err());
        m_executors.push_unchecked(std::move(result).unwrap());
        m_state->workers.push_unchecked(ArcWeak<_::LoopState>(m_executors[i].m_loop));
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

  /// Copy all loop handles in startup order, independently of executor()'s cursor.
  /// Copies observe shutdown even when they outlive this Runtime.
  Vec<Executor> executors() const {
    return m_executors;
  }

  /// Execute a pinned root and wait through its scopes and cleanup. Check
  /// the blocking context before accepting work or consuming arguments.
  template <class Func, class... Args>
  _::TaskResult<Func, Args...> block_on(Func &&fn, Args &&...args) {
    using T = _::TaskResult<Func, Args...>;
    _::AwaitGuard::check_block_on();
    if (m_state->closed.load(std::memory_order_acquire)) throw ExecutorClosed();
    auto worker = executor();
    if (!m_state->scheduler) {
      if (!worker.m_loop->is_owner())
        throw std::logic_error("current-thread runtime must be driven by its owner");
      WaitScope scope(m_loop.unwrap());
      return static_cast<T>(
        worker.spawn(std::forward<Func>(fn), std::forward<Args>(args)...).join().await());
    }
    if (_::LocalResult<T>::value)
      throw std::logic_error("block_on cannot transfer a local result from a worker");
    return static_cast<T>(
      worker.spawn(std::forward<Func>(fn), std::forward<Args>(args)...).join().await());
  }

  template <class Func, class... Args>
#if defined(__clang__)
  __attribute__((annotate("xpp::migratable_entry")))
#endif
  JoinHandle<_::TaskResult<Func, Args...>>
  spawn(Func &&fn, Args &&...args) const {
    if (!m_state->scheduler)
      return m_executors[0].spawn(std::forward<Func>(fn), std::forward<Args>(args)...);
    return _::submit_shared(m_state,
                            _::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...));
  }

  /// Close admission and wake every worker. Safe from inside a task.
  void request_stop() const {
    m_state->request_stop();
  }

  /// On a worker this only requests stop, avoiding self-join and cycles.
  /// Other callers join the workers. A task's join also covers cleanup
  /// registered on event loops driven independently of this Runtime.
  void shutdown(uint64_t grace_ms = 0) {
    m_state->request_stop(grace_ms);
    if (!m_state->scheduler) {
      auto &owner = m_executors[0].m_loop;
      if (!owner->is_owner() || !m_loop || xEventLoopRunDepth()) return;
      {
        WaitScope scope(m_loop.unwrap());
        owner->run_worker();
      }
      m_loop = none;
      return;
    }
    for (const auto &executor : m_executors) {
      if (executor.m_loop->is_owner()) return;
    }
    auto workers = m_workers.lock();
    for (auto &thread : *workers) {
      if (thread.joinable()) thread.join();
    }
  }

private:
  static void worker(_::RuntimeRef runtime, std::promise<Startup> startup) {
    EventLoop loop;
    if (!loop) {
      startup.set_value(err("event loop setup failed"));
      return;
    }
    WaitScope scope(loop);
    try {
      auto executor = Executor::current();
      executor.m_loop->attach(runtime);
      startup.set_value(ok(std::move(executor)));
    } catch (...) {
      startup.set_exception(std::current_exception());
      return;
    }
    const auto &state = _::LoopState::get(loop.handle());
    // Task exceptions go to their joins. A standalone callback failure
    // has no caller to rethrow to, so report it at the callback boundary.
    state->run_worker();
  }

  _::RuntimeRef                m_state = _::RuntimeRef::make();
  Option<EventLoop>            m_loop;
  sys::Mutex<Vec<std::thread>> m_workers;
  Vec<Executor>                m_executors;
  mutable std::atomic<size_t>  m_next{0};
  template <class T> friend class JoinSet;
};

} // namespace xpp

#endif // XPP_EXECUTOR_H
