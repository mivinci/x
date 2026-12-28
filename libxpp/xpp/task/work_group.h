/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TASK_WORK_GROUP_H
#define XPP_TASK_WORK_GROUP_H

#include <atomic>
#include <cstddef>
#include <limits>

#include <xpp/panic.h>
#include <xpp/promise/error.h>
#include <xpp/sys/internal.h>

#include <x/base/error.h>
#include <x/base/task.h>

namespace xpp {

/// Additional threads for synchronous jobs and the number allowed to wait.
struct Blocking {
  static constexpr size_t kDefaultQueueCapacity = 64;

  Blocking(size_t threads, size_t queue_capacity)
      : threads(threads), queue_capacity(queue_capacity) {}

  size_t threads;
  size_t queue_capacity;
};

namespace _ {

inline xTaskGroupConf work_limits(Blocking limits) {
  if (!limits.threads || !limits.queue_capacity)
    XPP_THROW_AS(std::invalid_argument, "blocking work requires positive worker and queue limits");
  const size_t max = std::numeric_limits<long>::max();
  if (limits.threads > max || limits.queue_capacity > max - limits.threads)
    XPP_THROW_AS(std::length_error, "blocking work exceeds the pending task limit");
  return xTaskGroupConf{limits.threads, limits.queue_capacity};
}

inline Failure work_failure(xErrno error) {
  switch (error) {
  case xErrno_Busy:
    return async_failure(AsyncError::WorkPoolFull);
  case xErrno_InvalidState:
    return async_failure(AsyncError::ExecutorClosed);
  case xErrno_NoMemory:
    return async_failure(AsyncError::OutOfMemory);
  default:
    return submission_failure(xstrerror(error));
  }
}

// libx lends the submitter an xTask until the worker or stop callback
// returns. Both callbacks claim the ticket before touching the payload.
// Only a successful withdrawal transfers that ownership to the canceller.
class WorkTicket {
public:
  xErrno submit(xTaskGroup group, xTaskFunc run, xTaskStopFunc stop, void *arg,
                const std::atomic<bool> *cancelled = nullptr) {
    sys::_::Lock lock(m_gate);
    if (cancelled && cancelled->load(std::memory_order_acquire)) return xErrno_Cancelled;
    return xTaskSubmitDetached(group, run, stop, arg, &m_handle);
  }

  void claim() {
    sys::_::Lock lock(m_gate);
    m_handle = nullptr;
  }

  bool withdraw() {
    sys::_::Lock lock(m_gate);
    if (!m_handle || xTaskCancel(m_handle) != xErrno_Ok) return false;
    m_handle = nullptr;
    return true;
  }

private:
  sys::_::Mutex m_gate;
  xTask         m_handle = nullptr;
};

} // namespace _
} // namespace xpp

#endif // XPP_TASK_WORK_GROUP_H
