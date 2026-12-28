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
#include <limits>
#include <new>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise/context.h>
#include <xpp/promise/waker.h>
#include <xpp/runtime/executor.h>
#include <xpp/scheduler.h>
#include <xpp/sys/internal.h>
#include <xpp/sys/mutex.h>
#include <xpp/task/blocking.h>
#include <xpp/task/join.h>
#include <xpp/task/result.h>
#include <xpp/task/spawn.h>
#include <xpp/task/work_group.h>
#include <xpp/tracing/context.h>
#include <xpp/tracing/subscriber.h>
#include <xpp/vec.h>

#if XPP_HAS_EXCEPTIONS
#include <system_error>
#endif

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

/// Workers share runnable tasks. Each poll has a single owner. A later
/// poll or cancellation can run on another worker. Use executor() to pin.
class Runtime {
public:
  /// A caller-driven runtime. Its creator drives the loop in block_on()
  /// and during shutdown. No pool or worker thread is allocated.
  Runtime() : Runtime(tracing::Subscriber()) {}

  /// A caller-driven runtime with an explicit default tracing subscriber.
  explicit Runtime(const tracing::Subscriber &subscriber) : Runtime(EventLoop(), subscriber) {}

  /// Caller-driven event loop with an independent, bounded blocking pool.
  explicit Runtime(Blocking blocking, const tracing::Subscriber &subscriber = {})
      : Runtime(EventLoop(), subscriber) {
    m_state->blocking_limits = _::work_limits(blocking);
  }

  /// Start a pool, including a separate worker for Runtime(1).
  explicit Runtime(size_t threads) : Runtime(threads, tracing::Subscriber()) {}

  /// Start a pool with an explicit default tracing subscriber.
  explicit Runtime(size_t threads, const tracing::Subscriber &subscriber)
      : Runtime(threads, Blocking{threads, Blocking::kDefaultQueueCapacity}, subscriber) {}

  /// Blocking threads are additional to the event-loop workers. They
  /// start on demand, up to the specified limit.
  Runtime(size_t threads, Blocking blocking, const tracing::Subscriber &subscriber = {}) {
    m_state->blocking_limits = _::work_limits(blocking);
    initialize_pool(threads, subscriber);
  }

  Runtime(const Runtime &)            = delete;
  Runtime &operator=(const Runtime &) = delete;

  ~Runtime() {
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
    auto workers = m_workers.lock();
    while (auto thread = workers->pop())
      xThreadDetach(thread.unwrap());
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
    m_state->request_stop();
  }

  /// On a worker this only requests stop, avoiding self-join and cycles.
  /// Other callers join the workers. A task's join also covers cleanup
  /// registered on event loops driven independently of this Runtime.
  void shutdown(uint64_t grace_ms = 0) {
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
      auto &owner = m_executors[0].m_loop;
      if (!owner->is_owner() || !m_loop || xEventLoopRunDepth()) return;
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
      auto workers = m_workers.lock();
      while (auto thread = workers->pop())
        xThreadJoin(thread.unwrap());
    }
    m_state->join_blocking();
    if (m_state->trace) m_state->trace->flush_once();
  }

private:
  friend class test::Runtime;
#if X_SIMULATION
  friend class test::Node;
  Runtime(xSim sim, _::RuntimeRef state, Vec<Executor> workers,
          const tracing::Subscriber &subscriber)
      : m_sim(sim), m_state(std::move(state)), m_executors(std::move(workers)) {
    install_trace(subscriber);
  }
  xSim m_sim = nullptr;
#endif

  Runtime(EventLoop loop, const tracing::Subscriber &subscriber)
      : m_state(_::RuntimeState::create(false, xEventLoopTestClock(loop.handle()))),
        m_loop(std::move(loop)) {
    initialize_local();
    install_trace(subscriber);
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

  void initialize_local() {
    if (!m_loop.unwrap()) XPP_THROW_AS(std::runtime_error, "event loop setup failed");
    WaitScope scope(m_loop.unwrap());
    auto      executor = Executor::current();
    executor.m_loop->attach(m_state);
    m_state->workers.push(ArcWeak<_::LoopState>(executor.m_loop));
    m_executors.push(std::move(executor));
  }

  // The creator waits for each worker before starting the next one. Keep
  // the handoff on its stack and publish the executor under the same lock
  // as the notification, so the waiter can safely destroy the condition.
  struct Startup {
    explicit Startup(const _::RuntimeRef &runtime) : runtime(runtime) {}

    void publish() {
      sys::_::Lock lock(waiter.mutex);
      ready = true;
      waiter.changed.notify_one();
    }

    Executor wait() {
      sys::_::Lock lock(waiter.mutex);
      waiter.changed.wait(lock, [this] { return ready; });
#if XPP_HAS_EXCEPTIONS
      if (failure) std::rethrow_exception(failure);
#endif
      if (!executor) XPP_THROW_AS(std::runtime_error, "event loop setup failed");
      return std::move(executor).unwrap();
    }

    const _::RuntimeRef &runtime;
    _::ThreadWait        waiter;
    bool                 ready = false;
    Option<Executor>     executor;
#if XPP_HAS_EXCEPTIONS
    std::exception_ptr failure;
#endif
  };

  void initialize_pool(size_t threads, const tracing::Subscriber &subscriber) {
    if (!threads) XPP_THROW_AS(std::invalid_argument, "Runtime requires at least one thread");
    const size_t max = std::numeric_limits<size_t>::max();
    if (threads > max / sizeof(xThread) || threads > max / sizeof(Executor))
      XPP_THROW_AS(std::length_error, "Runtime thread count exceeds storage capacity");
    install_trace(subscriber);
    XPP_TRY {
      auto workers = m_workers.lock();
      if (workers->try_reserve(threads).is_err() || m_executors.try_reserve(threads).is_err() ||
          m_state->workers.try_reserve(threads).is_err())
        XPP_THROW(std::bad_alloc(), "xpp out of memory");
      for (size_t i = 0; i < threads; ++i) {
        Startup startup(m_state);
        xThread thread;
        if (xThreadCreate(&thread, &Runtime::worker, &startup) != 0)
          XPP_THROW(
            std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again),
                              "worker startup failed"),
            "worker startup failed");
        workers->push_unchecked(std::move(thread));
        m_executors.push_unchecked(startup.wait());
        m_state->workers.push_unchecked(ArcWeak<_::LoopState>(m_executors[i].m_loop));
      }
    }
    XPP_CATCH(...) {
      shutdown();
      XPP_RETHROW();
    }
  }

  static void *worker(void *arg) {
    auto         &startup = *static_cast<Startup *>(arg);
    auto          runtime = startup.runtime;
    _::PoolWorker worker;
    EventLoop     loop;
    if (!loop) {
      startup.publish();
      return nullptr;
    }
    WaitScope    scope(loop);
    auto        *trace = runtime->trace.get();
    ActiveWorker active(trace);
    XPP_TRY {
      auto executor = Executor::current();
      executor.m_loop->attach(runtime);
      startup.executor = std::move(executor);
    }
    XPP_CATCH(...) {
#if XPP_HAS_EXCEPTIONS
      startup.failure = std::current_exception();
#endif
      startup.publish();
      return nullptr;
    }
    startup.publish();
    const auto                &state = _::LoopState::get(loop.handle());
    tracing::_::RuntimeDefault runtime_default(trace ? trace->subscriber() : tracing::Subscriber());
    state->run_worker();
    return nullptr;
  }

  tracing::Subscriber default_subscriber() const {
    return m_state->trace ? m_state->trace->subscriber() : tracing::Subscriber();
  }

  void install_trace(const tracing::Subscriber &subscriber) {
    tracing::Subscriber selected = subscriber ? subscriber : tracing::global_default();
    if (!selected) return;
    m_state->trace.reset(_::new_object<TraceHandle>(selected));
  }

  _::RuntimeRef                m_state = _::RuntimeState::create();
  Option<EventLoop>            m_loop;
  sys::Mutex<Vec<xThread>>     m_workers;
  Vec<Executor>                m_executors;
  mutable std::atomic<size_t>  m_next{0};
  template <class T> friend class task::JoinSet;
};

} // namespace xpp

#endif // XPP_RUNTIME_CORE_H
