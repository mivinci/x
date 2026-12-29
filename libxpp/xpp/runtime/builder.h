/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RUNTIME_BUILDER_H
#define XPP_RUNTIME_BUILDER_H

#include <cstddef>
#include <limits>
#include <utility>

#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/result.h>
#include <xpp/runtime/core.h>
#include <xpp/runtime/error.h>
#include <xpp/runtime/executor.h>
#include <xpp/scheduler.h>
#include <xpp/task/work_group.h>
#include <xpp/tracing/subscriber.h>

#include <x/base/thread.h>

namespace xpp {

/// Reusable startup configuration. Setters replace previous values and
/// build() resolves defaults from the final configuration.
class RuntimeBuilder {
public:
  /// Omit for a caller-driven loop. Even one worker runs on a separate thread.
  RuntimeBuilder &workers(size_t count) noexcept {
    m_workers = count;
    return *this;
  }

  /// Additional threads for spawn_blocking, started on demand. Defaults
  /// to the worker count, or one on a caller-driven runtime.
  RuntimeBuilder &blocking_threads(size_t count) noexcept {
    m_blocking_threads = count;
    return *this;
  }

  /// Jobs allowed to wait in addition to the active blocking threads.
  RuntimeBuilder &blocking_queue_capacity(size_t capacity) noexcept {
    m_queue_capacity = capacity;
    return *this;
  }

  /// Retain a subscriber for each runtime. An empty handle selects the
  /// global default when build() runs.
  RuntimeBuilder &subscriber(const tracing::Subscriber &subscriber) noexcept {
    m_subscriber = subscriber;
    return *this;
  }

  /// Start a fresh runtime. All explicit counts must be positive. On error
  /// any started workers have stopped and the builder can be reused.
  Result<Runtime, RuntimeError> build() const noexcept {
    const size_t count = m_workers.unwrap_or(1);
    if (!count) return err(RuntimeError::InvalidArgument);
    const auto max = std::numeric_limits<size_t>::max();
    // The native scheduler counts workers in an unsigned word.
    if (count > std::numeric_limits<unsigned>::max() || count > max / sizeof(xThread) ||
        count > max / sizeof(Executor))
      return err(RuntimeError::CapacityOverflow);

    const auto limits =
      _::work_limits(Blocking{m_blocking_threads.unwrap_or(count), m_queue_capacity});
    if (!limits) return err(limits.unwrap_err());
    auto state = _::RuntimeState::try_create(m_workers.is_some());
    if (!state) return err(RuntimeError::OutOfMemory);
    Runtime runtime(std::move(*state));
    runtime.m_state->blocking_limits = *limits;
    if (!runtime.install_trace(m_subscriber)) return err(RuntimeError::OutOfMemory);
    auto started =
      m_workers ? runtime.initialize_pool(count) : runtime.initialize_local(EventLoop{});
    if (!started) return err(started.unwrap_err());
    return Result<Runtime, RuntimeError>(ok, std::move(runtime));
  }

private:
  Option<size_t>      m_workers;
  Option<size_t>      m_blocking_threads;
  size_t              m_queue_capacity = Blocking::kDefaultQueueCapacity;
  tracing::Subscriber m_subscriber;
};

inline RuntimeBuilder Runtime::builder() noexcept {
  return {};
}

} // namespace xpp

#endif // XPP_RUNTIME_BUILDER_H
