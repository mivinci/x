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
#include <new>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/promise/adapter/work.h>
#include <xpp/promise/error.h>
#include <xpp/runtime/error.h>
#include <xpp/task/result.h>
#include <xpp/task/work_group.h>

#include <x/base/task.h>

namespace xpp {

namespace _ {

template <class T, class Func> class WorkPoolAdapter {
  struct Job : WorkerCall<T, Func> {
    using WorkerCall<T, Func>::WorkerCall;

    // The C queue borrows the job until run, stop or a successful cancel
    // claims it. Keep the cancellation handle in that same allocation.
    WorkTicket       ticket;
    Option<Arc<Job>> queued;
  };

public:
  WorkPoolAdapter(PromiseResolver<T> &&resolver, xTaskGroup group, Func &&fn) {
    // Publish ownership before submission. On success a worker can have
    // destroyed the job by the time submit returns.
    auto  job     = Arc<Job>::make(std::move(resolver), std::move(fn));
    auto *entry   = job.get();
    m_job         = Arc<Job>::downgrade(job);
    entry->queued = std::move(job);
    auto rc       = entry->ticket.submit(group, &run, &stop, entry);
    if (rc != xErrno_Ok) entry->queued.take()->reject(work_failure(rc));
  }

  ~WorkPoolAdapter() {
    auto owner = m_job.upgrade();
    auto *job   = owner.as_deref();
    if (job && job->ticket.withdraw()) job->queued = none;
  }

  WorkPoolAdapter(const WorkPoolAdapter &)            = delete;
  WorkPoolAdapter &operator=(const WorkPoolAdapter &) = delete;

private:
  static Arc<Job> take(void *arg) {
    auto *job = static_cast<Job *>(arg);
    job->ticket.claim();
    return job->queued.take();
  }

  static void *run(void *arg) {
    take(arg)->run();
    return nullptr;
  }

  static void stop(void *arg) {
    take(arg)->reject(async_failure(AsyncError::Cancelled));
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
    const auto conf = _::work_limits(Blocking{threads, queue_capacity});
    if (!conf) {
      if (conf.unwrap_err() == RuntimeError::InvalidArgument)
        XPP_THROW_AS(std::invalid_argument,
                     "blocking work requires positive worker and queue limits");
      XPP_THROW_AS(std::length_error, "blocking work exceeds the pending task limit");
    }
    m_group = xTaskGroupCreate(&*conf);
    if (!m_group) XPP_THROW(std::bad_alloc(), "xpp out of memory");
  }

  WorkPool(const WorkPool &)            = delete;
  WorkPool &operator=(const WorkPool &) = delete;

  /// Stop and join. A worker may release its own pool and finish on exit.
  ~WorkPool() {
    xTaskGroupDestroy(m_group);
  }

  /// Cancel queued jobs with AsyncError::Cancelled. Running jobs finish normally.
  void request_stop() const {
    xTaskGroupStop(m_group);
  }

  /// Submit immediately. Use into_result() to handle AsyncError::WorkPoolFull
  /// or AsyncError::ExecutorClosed. Dropping a queued promise frees its slot.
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
