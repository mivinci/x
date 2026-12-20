/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * scheduler.h - Per-loop scheduling and shutdown for xpp tasks.
 */
#ifndef XPP_SCHEDULER_H
#define XPP_SCHEDULER_H

#include <atomic>
#include <exception>
#include <mutex>
#include <thread>

#include <xpp/arc.h>
#include <xpp/event.h>

#include <x/base/list.h>
#include <x/base/mpsc.h>

namespace xpp {

/// A task was aborted or its owning loop shut down before completion.
struct TaskCancelled : std::exception {
  const char *what() const noexcept override {
    return "xpp task cancelled";
  }
};

/// The target executor had stopped accepting submissions.
struct ExecutorClosed : std::exception {
  const char *what() const noexcept override {
    return "xpp executor closed";
  }
};

namespace _ {

// The queue owns each entry until dispatch. Detach it before calling user
// code so a reentrant run can safely consume the next entry.
struct ReadyTask : xMpsc {
  void (*dispatch)(ReadyTask *, bool closing);
};

// A task remains linked even while it is suspended with no queued wake.
// Only the loop thread links, unlinks, or cancels these entries.
struct LoopTask : xList {
  void (*cancel)(LoopTask *);
};

class LoopState;
using LoopRef = Arc<LoopState>;

class LoopState {
public:
  explicit LoopState(xEventLoop loop) : m_loop(loop), m_owner(std::this_thread::get_id()) {
    xListInit(&m_tasks);
  }

  // Created lazily on first use, including for loops entered via the C API.
  // The loop owns one reference. Wakers can outlive the loop itself.
  static const LoopRef &get(xEventLoop loop) {
    auto *scheduler = xEventLoopGetScheduler(loop);
    if (!scheduler) throw ExecutorClosed();
    if (!scheduler->context) {
      scheduler->context = new LoopRef(LoopRef::make(loop));
      scheduler->ready   = &ready;
      scheduler->run     = &run;
      scheduler->destroy = &destroy;
    }
    XPP_ASSERT(scheduler->run == &run, "event loop already has a scheduler");
    auto &ref = *static_cast<LoopRef *>(scheduler->context);
    XPP_ASSERT(ref->is_owner(), "event loop is owned by another thread");
    return ref;
  }

  bool is_owner() const {
    return m_owner == std::this_thread::get_id();
  }

  bool is_current_loop() const {
    return is_owner() && !stopping() && m_loop == xEventLoopCurrent();
  }

  bool stopping() const {
    return m_stopping.load(std::memory_order_acquire);
  }

  void track(LoopTask *task) {
    xListAddTail(&m_tasks, task);
  }

  void track_fiber(LoopTask *task) {
    // Unwind child stacks before their parents and any spawning closures.
    xListAddHead(&m_tasks, task);
  }

  void wait() {
    if (stopping()) throw TaskCancelled();
    LoopDispatch::run(m_loop, X_RUN_WAIT);
  }

  // The gate covers publication AND the last access to the backend. A
  // remote thread can never hold a live raw loop across close(). The loop
  // thread itself is serialized with close and can skip the mutex.
  bool enqueue(ReadyTask *task) {
    if (is_owner()) {
      if (stopping()) return false;
      xMpscPush(&m_head, &m_tail, task);
      if (xEventLoopGetScheduler(m_loop)->external_poll) xEventLoopWake(m_loop);
      return true;
    }
    std::lock_guard<std::mutex> lock(m_gate);
    if (stopping()) return false;
    xMpscPush(&m_head, &m_tail, task);
    xEventLoopWake(m_loop);
    return true;
  }

  void wake() {
    if (is_owner()) return;
    std::lock_guard<std::mutex> lock(m_gate);
    if (m_loop) xEventLoopWake(m_loop);
  }

  void request_stop() {
    std::lock_guard<std::mutex> lock(m_gate);
    m_stopping.store(true, std::memory_order_release);
    if (m_loop) xEventLoopWake(m_loop);
  }

private:
  static bool ready(void *arg) {
    auto &state = **static_cast<LoopRef *>(arg);
    return !state.stopping() && !xMpscEmpty(&state.m_head);
  }

  static int run(void *arg, int budget) {
    auto &state = **static_cast<LoopRef *>(arg);
    XPP_ASSERT(state.is_owner(), "running a scheduler on another thread");
    int count = 0;
    while (count < budget && !state.stopping()) {
      auto *task = static_cast<ReadyTask *>(xMpscPop(&state.m_head, &state.m_tail));
      if (!task) break;
      task->dispatch(task, false);
      ++count;
    }
    return count;
  }

  static void destroy(void *arg) {
    auto *ref   = static_cast<LoopRef *>(arg);
    auto &state = **ref;
    XPP_ASSERT(state.is_owner(), "destroying a scheduler on another thread");
    {
      std::lock_guard<std::mutex> lock(state.m_gate);
      state.m_stopping.store(true, std::memory_order_release);
      state.m_loop = nullptr;
    }
    // Cancellation can drop a timer, a channel or another task. Never
    // hold the cross-thread gate while running destructors.
    while (!xListEmpty(&state.m_tasks)) {
      auto *task = static_cast<LoopTask *>(state.m_tasks.next);
      task->cancel(task);
    }
    while (auto *node = xMpscPop(&state.m_head, &state.m_tail)) {
      auto *task = static_cast<ReadyTask *>(node);
      task->dispatch(task, true);
    }
    delete ref;
  }

  xEventLoop            m_loop;
  const std::thread::id m_owner;
  std::mutex            m_gate;
  std::atomic<bool>     m_stopping{false};
  xMpsc                *m_head = nullptr;
  xMpsc                *m_tail = nullptr;
  xList                 m_tasks;
};

} // namespace _
} // namespace xpp

#endif // XPP_SCHEDULER_H
