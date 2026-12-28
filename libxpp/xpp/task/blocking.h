/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * blocking.h - Submit synchronous calls directly to a runtime's work group.
 */

#ifndef XPP_TASK_BLOCKING_H
#define XPP_TASK_BLOCKING_H

#include <atomic>
#include <new>
#include <type_traits>
#include <utility>

#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise/context.h>
#include <xpp/promise/error.h>
#include <xpp/promise/node.h>
#include <xpp/promise/waker.h>
#include <xpp/scheduler.h>
#include <xpp/task/join.h>
#include <xpp/task/result.h>
#include <xpp/task/spawn.h>
#include <xpp/task/state.h>
#include <xpp/task/work_group.h>
#include <xpp/tracing/context.h>
#if X_TRACING
#include <xpp/tracing/blocking.h>
#endif

#include <x/base/scheduler.h>
#include <x/base/task.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

namespace xpp {
namespace _ {

// A callback can release the last Runtime owner, even synchronously during
// queue withdrawal. Never join a runtime whose shutdown depends on this stack.
struct BlockingRun {
  explicit BlockingRun(Option<RuntimeRef> owner) : runtime(owner.take()), previous(current()) {
    current() = this;
  }
  ~BlockingRun() {
    current() = previous;
    runtime->release_worker_use();
  }
  BlockingRun(const BlockingRun &)            = delete;
  BlockingRun &operator=(const BlockingRun &) = delete;

  static BlockingRun *&current() {
    static thread_local BlockingRun *active = nullptr;
    return active;
  }

  static bool contains(const RuntimeState *state) {
    for (auto *run = current(); run; run = run->previous)
      if (run->runtime.get() == state) return true;
    return false;
  }

  RuntimeRef   runtime;
  BlockingRun *previous;
};

inline RuntimeRef blocking_runtime() {
  if (auto *run = BlockingRun::current()) return run->runtime;
  auto runtime = current_loop()->runtime();
  if (!runtime) XPP_THROW_AS(std::logic_error, "spawn_blocking requires a runtime");
  return runtime.take();
}

// Admission failures are recoverable at join(). A full queue must not
// cancel siblings before the submitting scope can apply backpressure.
template <class T> struct BlockingOutput : JoinOutput<T> {
  Failure rejection;
#if X_TRACING
  BlockingTrace trace;
#endif

  void operator()(Option<typename TaskStorage<T>::Stored> &&result, Failure error, bool secondary) {
    if (rejection) error = std::move(rejection);
#if X_TRACING
    trace.publish(error ? 1 : 0);
#endif
    JoinOutput<T>::operator()(std::move(result), std::move(error), secondary);
  }
};

struct BlockingTarget {
  const RuntimeRef &runtime;
};

// Place the native queue ticket beside the driver and join slot, just as
// for a pinned or shared runnable. A late cancel may outlive the driver, so
// the waker owns the ticket and only the winner of a claim touches driver.
template <class Driver> struct BlockingTicket {
  explicit BlockingTicket(Driver *driver) : driver(driver) {
    auto *state         = driver->wake_state();
    state->blocking     = true;
    state->wake_arg     = this;
    state->wake_cb      = &withdraw;
    state->wake_release = [](void *arg) { static_cast<BlockingTicket *>(arg)->~BlockingTicket(); };
  }

  void schedule(const RuntimeRef &runtime) {
    driver->runtime = runtime.get();
#if X_TRACING
    // Work events carry the submitting task ID and one work subject.
    driver->trace = {};
    driver->output.trace.submit(runtime->trace.get());
#endif
#if X_SIMULATION
    // This also covers submission to a virtual node from its controller.
    if ((runtime->scheduler && runtime->clock.handle) || xSimCurrent())
      return reject(submission_failure("blocking work is unavailable in simulation"));
#endif
    if (!driver->registration.admit(&runtime, driver->task.as_deref(), driver->waker, true))
      return reject(async_failure(AsyncError::ExecutorClosed));

    xTaskGroup pool;
    auto       rc = runtime->blocking_pool(pool);
    if (rc == xErrno_Ok) {
      rc = ticket.submit(pool, &run, &stop, this, &driver->wake_state()->stop_requested);
      if (rc == xErrno_Ok) return;
    }
    BlockingRun active(runtime);
    if (rc != xErrno_Cancelled) driver->output.rejection = work_failure(rc);
    driver->finish({}, rc == xErrno_Cancelled);
  }

  void reject(Failure failure) {
    driver->node.reset();
    Driver::publish(driver, std::move(failure));
  }

  static Driver *claim(void *arg) {
    auto *entry = static_cast<BlockingTicket *>(arg);
    entry->ticket.claim();
    return entry->driver;
  }

  static void withdraw(void *arg) {
    auto *entry = static_cast<BlockingTicket *>(arg);
    if (entry->ticket.withdraw()) cancel(entry->driver);
  }

  static void stop(void *arg) {
    cancel(claim(arg));
  }

  static void cancel(Driver *job) {
    BlockingRun active(job->registration.pool);
    job->finish({}, true);
  }

  static void *run(void *arg) {
    auto       *job = claim(arg);
    BlockingRun active(job->registration.pool);
    auto       *wake = job->wake_state();
    if (wake->stop_requested.load(std::memory_order_acquire) ||
        active.runtime->closed.load(std::memory_order_acquire)) {
      job->finish({}, true);
      return nullptr;
    }
    // A synchronous callable produces a value in exactly one poll. Use the
    // normal task context, result storage and cleanup barrier on this thread.
    PromiseContext cx;
#if X_TRACING
    auto result = job->output.trace.run([&] { return job->poll_node(cx); });
#else
    // Structured logging is available even without native trace hooks.
    xPoll result;
    if (auto *trace = active.runtime->trace.get()) {
      tracing::_::RuntimeDefault fallback(trace->subscriber());
      result = job->poll_node(cx);
    } else {
      result = job->poll_node(cx);
    }
#endif
    XPP_ASSERT(result == xPoll_Ready, "blocking callable suspended");
    job->finish(job->error, job->cancelled || wake->aborted.load(std::memory_order_acquire));
    return nullptr;
  }

  Driver    *driver;
  WorkTicket ticket;
};

template <class T, class Output>
void SpawnState<T, Output>::Owner::schedule(const BlockingTarget &target) {
  auto *ticket = ::new (m_runnable) BlockingTicket<SpawnState>(release());
  ticket->schedule(target.runtime);
}

template <class Body, class T = StoredResult<Body>>
task::JoinHandle<T> submit_blocking(RuntimeRef runtime, Body &&body, TaskOptions options = {}) {
  static_assert(std::is_same<T, typename ReducePromise<T>::Type>::value,
                "spawn_blocking requires a synchronous callable");
  static_assert(!std::is_reference<T>::value && !LocalResult<T>::value,
                "spawn_blocking requires an owned, transferable result");
  using Driver         = SpawnState<T, BlockingOutput<T>>;
  options.lazy_root    = !options.parent;
  options.shared_clock = runtime->clock.handle;
  auto driver          = Driver::template make_driver<BlockingTicket<Driver>>(
    nullptr, std::forward<Body>(body), BlockingOutput<T>{}, options);
  return driver.launch(BlockingTarget{runtime});
}

} // namespace _

namespace task {

/// Start independent synchronous work on the current runtime's blocking pool.
/// Dropping the handle detaches the job. A running call can check is_cancelled().
template <class Func, class... Args>
JoinHandle<_::TaskResult<Func, Args...>> spawn_blocking(Func &&fn, Args &&...args) {
  return _::submit_blocking(_::blocking_runtime(),
                            _::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...));
}

} // namespace task

using task::spawn_blocking;

} // namespace xpp

#endif // XPP_TASK_BLOCKING_H
