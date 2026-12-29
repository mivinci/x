/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * core.h - Drive a local event loop or a pool of worker threads.
 */

#ifndef XPP_RUNTIME_CORE_H
#define XPP_RUNTIME_CORE_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise/context.h>
#include <xpp/promise/waker.h>
#include <xpp/result.h>
#include <xpp/runtime/error.h>
#include <xpp/runtime/executor.h>
#include <xpp/scheduler.h>
#include <xpp/sys/internal.h>
#include <xpp/task/blocking.h>
#include <xpp/task/join.h>
#include <xpp/task/result.h>
#include <xpp/task/spawn.h>
#include <xpp/tracing/context.h>
#include <xpp/tracing/subscriber.h>
#include <xpp/vec.h>

#include <x/base/error.h>
#include <x/base/event.h>
#include <x/base/thread.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

namespace xpp {

#if X_SIMULATION
namespace test {
class Node;
}
#endif

namespace task {
template <class T> class JoinSet;
}

class RuntimeBuilder;

/// Workers share runnable tasks. Each poll has a single owner. A later
/// poll or cancellation can run on another worker. Use executor() to pin.
class Runtime {
public:
  /// Configure a runtime. Only build() allocates the loop or starts workers.
  static RuntimeBuilder builder() noexcept;

  Runtime(const Runtime &)            = delete;
  Runtime &operator=(const Runtime &) = delete;

  /// Moving transfers shutdown responsibility. A caller-driven loop stays
  /// bound to its creating thread. Move only with exclusive access.
  Runtime(Runtime &&) noexcept = default;
  Runtime &operator=(Runtime &&other) noexcept {
    if (this != &other) {
      Runtime previous(std::move(*this));
      m_state     = std::move(other.m_state);
      m_loop      = std::move(other.m_loop);
      m_executors = std::move(other.m_executors);
#if X_SIMULATION
      m_sim = other.m_sim;
#endif
    }
    return *this;
  }

  ~Runtime() {
    if (!m_state) return;
#if X_SIMULATION
    if (m_sim) {
      // The world owns these loops. Teardown must not advance the clock or
      // dispatch another node's callbacks after the scenario has returned.
      request_stop();
      return;
    }
#endif
    shutdown();
    // A task can own the last reference to its runtime. No worker accesses
    // this object after startup, so it is safe to finish shutdown on exit.
    auto workers = m_state->threads.lock();
    while (auto thread = workers->pop())
      xThreadDetach(thread.unwrap());
  }

  /// Choose a loop round-robin. Keep a copy to pin related tasks together.
  Executor executor() const {
    const size_t index = m_state->next_executor.fetch_add(1, std::memory_order_relaxed);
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
    if (m_state->closed.load(std::memory_order_acquire))
      XPP_THROW(ExecutorClosed(), "xpp executor closed");
    tracing::_::RuntimeDefault runtime_default(default_subscriber());
    auto                       worker = executor();
#if X_SIMULATION
    if (m_sim) {
      auto job = worker.spawn(std::forward<Func>(fn), std::forward<Args>(args)...);
      while (!job.is_finished()) {
        if (!_::LoopDispatch::step(m_sim, UINT64_MAX))
          XPP_THROW_AS(std::runtime_error, "simulation stalled during block_on");
      }
      return static_cast<T>(job.join().await());
    }
#endif
    if (!m_state->scheduler) {
      if (!worker.m_loop->is_owner())
        XPP_THROW_AS(std::logic_error, "current-thread runtime must be driven by its owner");
      WaitScope scope(m_loop.unwrap());
      return static_cast<T>(
        worker.spawn(std::forward<Func>(fn), std::forward<Args>(args)...).join().await());
    }
    if (_::LocalResult<T>::value)
      XPP_THROW_AS(std::logic_error, "block_on cannot transfer a local result from a worker");
    return static_cast<T>(
      worker.spawn(std::forward<Func>(fn), std::forward<Args>(args)...).join().await());
  }

  template <class Func, class... Args>
#if defined(__clang__)
  __attribute__((annotate("xpp::migratable_entry")))
#endif
  task::JoinHandle<_::TaskResult<Func, Args...>>
  spawn(Func &&fn, Args &&...args) const {
    if (!m_state->scheduler)
      return m_executors[0].spawn(std::forward<Func>(fn), std::forward<Args>(args)...);
    return _::submit_shared(m_state,
                            _::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...));
  }

  /// Submit a synchronous call immediately, including from outside the runtime.
  /// Dropping the handle detaches it. Use join().into_result() for overload.
  template <class Func, class... Args>
#if defined(__clang__)
  __attribute__((annotate("xpp::migratable_entry")))
#endif
  task::JoinHandle<_::TaskResult<Func, Args...>>
  spawn_blocking(Func &&fn, Args &&...args) const {
    return _::submit_blocking(m_state,
                              _::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...));
  }

  /// Close admission and wake every worker. Safe from inside a task.
  void request_stop() const {
    if (m_state) m_state->request_stop();
  }

  /// On a worker this only requests stop, avoiding self-join and cycles.
  /// Other callers join the workers. A task's join also covers cleanup
  /// registered on event loops driven independently of this Runtime.
  void shutdown(uint64_t grace_ms = 0) {
    if (!m_state) return;
    m_state->request_stop(grace_ms);
    if (_::BlockingRun::contains(m_state.get())) return;
#if X_SIMULATION
    if (m_sim) {
      if (xEventLoopRunDepth() || !xSimCanDrive(m_sim)) return;
      // The last task body only requests exit. A peer's loop teardown can
      // still own a cleanup acknowledgement needed to publish the join.
      tracing::_::RuntimeDefault runtime_default(default_subscriber());
      for (const auto &worker : m_executors) {
        while (!worker.m_loop->retired()) {
          if (_::LoopDispatch::step(m_sim, UINT64_MAX)) continue;
          if (xSimStatus(m_sim)) return;
          XPP_THROW_AS(std::runtime_error, "simulation stalled during shutdown");
        }
      }
      if (m_state->trace) m_state->trace->flush_once();
      return;
    }
#endif
    if (!m_state->scheduler) {
      if (!m_loop || xEventLoopRunDepth()) return;
      auto &owner = m_executors[0].m_loop;
      if (!owner->is_owner()) return;
      {
        WaitScope                  scope(m_loop.unwrap());
        tracing::_::RuntimeDefault runtime_default(default_subscriber());
        owner->run_worker();
      }
      m_loop = none;
      m_state->join_blocking();
      if (m_state->trace) m_state->trace->flush_once();
      return;
    }
    for (const auto &executor : m_executors) {
      if (executor.m_loop->is_owner()) return;
    }
    {
      auto workers = m_state->threads.lock();
      while (auto thread = workers->pop())
        xThreadJoin(thread.unwrap());
    }
    m_state->join_blocking();
    if (m_state->trace) m_state->trace->flush_once();
  }

private:
  friend class RuntimeBuilder;
  friend class test::Runtime;
  explicit Runtime(_::RuntimeRef state) noexcept : m_state(std::move(state)) {}

#if X_SIMULATION
  friend class test::Node;
  Runtime(xSim sim, _::RuntimeRef state, Vec<Executor> workers,
          const tracing::Subscriber &subscriber)
      : m_sim(sim), m_state(std::move(state)), m_executors(std::move(workers)) {
    if (!install_trace(subscriber)) XPP_THROW(std::bad_alloc(), "xpp out of memory");
    if (m_state->trace) m_state->trace->started();
  }
  xSim m_sim = nullptr;
#endif

  Runtime(EventLoop loop, const tracing::Subscriber &subscriber)
      : Runtime(_::RuntimeState::create(false, xEventLoopTestClock(loop.handle()))) {
    if (!install_trace(subscriber)) XPP_THROW(std::bad_alloc(), "xpp out of memory");
    auto result = initialize_local(std::move(loop));
    if (!result) XPP_THROW_AS(std::runtime_error, runtime_error_message(result.unwrap_err()));
  }

  struct ActiveWorker {
    explicit ActiveWorker(_::RuntimeTrace *value) noexcept : trace(value) {
      if (trace) trace->enter_worker();
    }

    ~ActiveWorker() noexcept {
      if (trace) trace->leave_worker();
    }

    _::RuntimeTrace *trace;
  };

  struct TraceHandle final : _::RuntimeTrace {
    explicit TraceHandle(const tracing::Subscriber &value) : m_subscriber(value) {}

    const tracing::Subscriber &subscriber() const noexcept override {
      return m_subscriber;
    }

    void flush() noexcept override {
      XPP_TRY {
        if (m_subscriber) (void)m_subscriber.flush();
      }
      XPP_CATCH(...) {}
    }

    tracing::Subscriber m_subscriber;
  };

  using StartupResult = Result<Executor, RuntimeError>;

  static StartupResult attach_loop(const _::RuntimeRef &runtime, xEventLoop loop) {
    _::LoopRef *owner = nullptr;
    auto        rc    = _::LoopState::install(loop, owner);
    if (rc == xErrno_Ok) rc = (*owner)->try_attach(runtime);
    if (rc == xErrno_NoMemory) return err(RuntimeError::OutOfMemory);
    if (rc != xErrno_Ok) return err(RuntimeError::EventLoopFailed);
    return ok(Executor(*owner));
  }

  bool reserve_executors(size_t count) {
    return m_executors.try_reserve(count).is_ok() && m_state->workers.try_reserve(count).is_ok();
  }

  void add_executor(Executor executor) {
    m_state->workers.push_unchecked(ArcWeak<_::LoopState>(executor.m_loop));
    m_executors.push_unchecked(std::move(executor));
  }

  Result<void, RuntimeError> initialize_local(EventLoop loop) {
    if (!loop) return err(RuntimeError::EventLoopFailed);
    if (!reserve_executors(1)) return err(RuntimeError::OutOfMemory);
    WaitScope scope(loop);
    auto      executor = attach_loop(m_state, loop.handle());
    if (!executor) return err(executor.unwrap_err());
    add_executor(std::move(*executor));
    m_loop = std::move(loop);
    if (m_state->trace) m_state->trace->started();
    return ok;
  }

  // The creator waits for each worker before starting the next one. Keep
  // the handoff on its stack and publish the executor under the same lock
  // as the notification, so the waiter can safely destroy the condition.
  struct Startup {
    explicit Startup(const _::RuntimeRef &runtime) : runtime(runtime) {}

    void publish(StartupResult result) {
      sys::_::Lock lock(waiter.mutex);
      outcome = std::move(result);
      waiter.changed.notify_one();
    }

    StartupResult wait() {
      sys::_::Lock lock(waiter.mutex);
      waiter.changed.wait(lock, [this] { return outcome.is_some(); });
      return std::move(outcome).unwrap();
    }

    const _::RuntimeRef &runtime;
    _::ThreadWait        waiter;
    Option<StartupResult> outcome;
  };

  Result<void, RuntimeError> initialize_pool(size_t threads) {
    auto workers = m_state->threads.lock();
    if (!reserve_executors(threads) || workers->try_reserve(threads).is_err())
      return err(RuntimeError::OutOfMemory);
    for (size_t i = 0; i < threads; ++i) {
      Startup startup(m_state);
      xThread thread;
      if (xThreadCreate(&thread, &Runtime::worker, &startup) != 0)
        return err(RuntimeError::ThreadStartFailed);
      // Even a worker that fails to attach must be joined. On failure
      // the builder's local Runtime rolls back after this guard unlocks.
      workers->push_unchecked(std::move(thread));
      auto executor = startup.wait();
      if (!executor) return err(executor.unwrap_err());
      add_executor(std::move(*executor));
    }
    if (m_state->trace) m_state->trace->started();
    return ok;
  }

  static void *worker(void *arg) {
    auto         &startup = *static_cast<Startup *>(arg);
    auto          runtime = startup.runtime;
    _::PoolWorker worker;
    EventLoop     loop;
    if (!loop) {
      startup.publish(err(RuntimeError::EventLoopFailed));
      return nullptr;
    }
    WaitScope scope(loop);
    auto      executor = attach_loop(runtime, loop.handle());
    if (!executor) {
      startup.publish(std::move(executor));
      return nullptr;
    }
    auto                      *trace = runtime->trace.get();
    ActiveWorker               active(trace);
    tracing::_::RuntimeDefault runtime_default(trace ? trace->subscriber() : tracing::Subscriber());
    // The pinned queue owns the loop reference until loop destruction.
    auto *state = executor->m_loop.get();
    startup.publish(std::move(executor));
    state->run_worker();
    return nullptr;
  }

  tracing::Subscriber default_subscriber() const {
    return m_state->trace ? m_state->trace->subscriber() : tracing::Subscriber();
  }

  bool install_trace(const tracing::Subscriber &subscriber) {
    tracing::Subscriber selected = subscriber ? subscriber : tracing::global_default();
    if (!selected) return true;
    m_state->trace.reset(new (std::nothrow) TraceHandle(selected));
    return static_cast<bool>(m_state->trace);
  }

  _::RuntimeRef     m_state;
  Option<EventLoop> m_loop;
  Vec<Executor>     m_executors;
  template <class T> friend class task::JoinSet;
};

} // namespace xpp

#endif // XPP_RUNTIME_CORE_H
