/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * work_pool.h - Dedicated workers and a bounded queue for synchronous work.
 */

#ifndef XPP_TASK_WORK_POOL_H
#define XPP_TASK_WORK_POOL_H

#include <cstddef>
#include <exception>
#include <limits>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/promise.h>
#include <xpp/promise/adapter/work.h>
#include <xpp/sys/mutex.h>
#include <xpp/task/result.h>

#include <x/base/task.h>

namespace xpp {

/// All worker slots and the bounded waiting queue are occupied.
struct WorkPoolFull : std::exception {
  const char *what() const noexcept override {
    return "xpp work pool full";
  }
};

namespace _ {

template <class T, class Func> class WorkPoolAdapter {
  struct Job : WorkerCall<T, Func> {
    using WorkerCall<T, Func>::WorkerCall;

    // The C queue borrows the job until run, stop or a successful cancel
    // claims it. Keep the cancellation handle in that same allocation.
    sys::Mutex<xTask> task{nullptr};
    Option<Arc<Job>>  queued;
  };

public:
  WorkPoolAdapter(PromiseResolver<T> &&resolver, xTaskGroup group, Func &&fn) {
    auto   job = Arc<Job>::make(std::move(resolver), std::move(fn));
    xErrno error;
    {
      // A callback can arrive before submit returns. Publish the queue's
      // strong reference before letting it take the handle.
      auto task = job->task.lock();
      error     = xTaskSubmitDetached(group, &run, &stop, job.get(), &*task);
      if (error == xErrno_Ok) {
        m_job         = Arc<Job>::downgrade(job);
        auto *entry   = job.get();
        entry->queued = std::move(job);
        return;
      }
    }
    if (error == xErrno_Busy)
      job->reject(std::make_exception_ptr(WorkPoolFull()));
    else if (error == xErrno_InvalidState)
      job->reject(std::make_exception_ptr(ExecutorClosed()));
    else if (error == xErrno_NoMemory)
      job->reject(std::make_exception_ptr(std::bad_alloc()));
    else
      job->reject(std::make_exception_ptr(std::runtime_error(xstrerror(error))));
  }

  ~WorkPoolAdapter() {
    // Hold a strong reference until after unlocking. A capture's destructor
    // may submit another job or stop its pool.
    auto owner = m_job.upgrade();
    if (auto *job = owner.as_deref()) {
      auto task = job->task.lock();
      if (*task && xTaskCancel(*task) == xErrno_Ok) job->queued = none;
    }
  }

  WorkPoolAdapter(const WorkPoolAdapter &)            = delete;
  WorkPoolAdapter &operator=(const WorkPoolAdapter &) = delete;

private:
  static Arc<Job> take(void *arg) {
    auto *job  = static_cast<Job *>(arg);
    auto  task = job->task.lock();
    *task      = nullptr;
    return job->queued.take();
  }

  static void *run(void *arg) {
    take(arg)->run();
    return nullptr;
  }

  static void stop(void *arg) {
    take(arg)->reject(std::make_exception_ptr(TaskCancelled()));
  }

  ArcWeak<Job> m_job;
};

} // namespace _

/// A dedicated pool with independent worker and queue limits for synchronous calls.
/// Submission is thread-safe and does not require a current event loop.
class WorkPool {
public:
  /// Start workers on demand. Both limits must be positive.
  WorkPool(size_t threads, size_t queue_capacity) {
    if (!threads || !queue_capacity)
      throw std::invalid_argument("WorkPool requires positive worker and queue limits");
    const size_t max = std::numeric_limits<long>::max();
    if (threads > max || queue_capacity > max - threads)
      throw std::length_error("WorkPool capacity exceeds the pending task limit");
    xTaskGroupConf conf = {threads, queue_capacity};
    m_group             = xTaskGroupCreate(&conf);
    if (!m_group) throw std::bad_alloc();
  }

  WorkPool(const WorkPool &)            = delete;
  WorkPool &operator=(const WorkPool &) = delete;

  /// Stop and join. A worker may release its own pool and finish on exit.
  ~WorkPool() {
    xTaskGroupDestroy(m_group);
  }

  /// Cancel queued jobs with TaskCancelled. Running jobs finish normally.
  void request_stop() const {
    xTaskGroupStop(m_group);
  }

  /// Submit immediately. A full or stopped pool rejects the promise with
  /// WorkPoolFull or ExecutorClosed. Dropping a queued promise frees its slot.
  template <class Func>
#if defined(__clang__)
  __attribute__((annotate("xpp::migratable_entry")))
#endif
  auto
  submit(Func &&fn) const -> Promise<typename std::decay<_::StoredResult<Func>>::type> {
    using T        = typename std::decay<_::StoredResult<Func>>::type;
    using Callable = typename std::decay<Func>::type;
    static_assert(!_::LocalResult<T>::value, "WorkPool results must be transferable");
    return adapt<T, _::WorkPoolAdapter<T, Callable>>(m_group, Callable(std::forward<Func>(fn)));
  }

private:
  xTaskGroup m_group;
};

} // namespace xpp

#endif // XPP_TASK_WORK_POOL_H
