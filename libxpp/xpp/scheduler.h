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
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <thread>

#include <xpp/allocator.h>
#include <xpp/arc.h>
#include <xpp/event.h>
#include <xpp/sys/internal.h>
#include <xpp/vec.h>

#include <x/base/list.h>
#include <x/base/memory.h>
#include <x/base/mpsc.h>
#include <x/base/scheduler.h>
#include <x/base/time.h>

namespace xpp {

namespace tracing {
class Subscriber;
}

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

class RuntimeTrace {
public:
  RuntimeTrace() noexcept = default;
  virtual ~RuntimeTrace() = default;

  RuntimeTrace(const RuntimeTrace &)            = delete;
  RuntimeTrace &operator=(const RuntimeTrace &) = delete;

  virtual const tracing::Subscriber &subscriber() const noexcept = 0;
  virtual void                       flush() noexcept            = 0;

  void enter_worker() noexcept {
    active_workers.fetch_add(1, std::memory_order_acq_rel);
  }

  void leave_worker() noexcept {
    if (active_workers.fetch_sub(1, std::memory_order_acq_rel) == 1) flush_once();
  }

  void flush_once() noexcept {
    bool expected = false;
    if (flushed.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                        std::memory_order_acquire))
      flush();
  }

private:
  std::atomic<bool>   flushed{false};
  std::atomic<size_t> active_workers{0};
};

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

// A cleanup acknowledgement may arrive on another thread after the
// backing event loop has gone away. Only paused clocks need ownership.
class TimerClock {
public:
  explicit TimerClock(xTestClock clock) : handle(clock) {
    if (handle) xRetain(handle);
  }
  ~TimerClock() {
    if (handle) xRelease(handle);
  }
  TimerClock(const TimerClock &)            = delete;
  TimerClock &operator=(const TimerClock &) = delete;

  uint64_t now() const noexcept {
    return handle ? xTestClockNowNs(handle) : xMonoNs();
  }

  const xTestClock handle;
};

// Admission and final teardown are separate. Tasks that were already
// accepted can still enqueue wakes and owner-thread cleanup while closing.
struct RuntimeState {
  explicit RuntimeState(bool pooled = true, xTestClock test_clock = nullptr)
      : scheduler(pooled ? xSchedulerCreate() : nullptr), clock(test_clock) {
    if (pooled && !scheduler) throw std::bad_alloc();
    for (auto &shard : shards) {
      xListInit(&shard.tasks);
      xListInit(&shard.cancelling);
    }
  }

  ~RuntimeState() {
    if (trace) trace->flush_once();
    xSchedulerRelease(scheduler);
  }

  void request_stop(uint64_t grace_ms = 0);
  void release_worker_use();

  static constexpr unsigned shard_count = 16;

  struct Shard {
    sys::_::Mutex mutex;
    xList         tasks;
    xList         cancelling;

    // One runtime reference and worker use cover the entire shard. The
    // first admission publishes an extra ticket, held until request_stop.
    Option<Arc<RuntimeState>> owner;
    std::atomic<size_t>       bodies{0};

    // Zero can only become nonzero under the mutex. Acquire the published
    // owner, or fall back to the locked path on first use or contention.
    bool try_admit() {
      auto n = bodies.load(std::memory_order_relaxed);
      return n && bodies.compare_exchange_strong(n, n + 1, std::memory_order_acquire,
                                                 std::memory_order_relaxed);
    }

    void admit(const Arc<RuntimeState> &runtime) {
      if (!owner) {
        owner = runtime;
        runtime->worker_uses.fetch_add(1, std::memory_order_relaxed);
        bodies.store(2, std::memory_order_release);
        return;
      }
      bodies.fetch_add(1, std::memory_order_relaxed);
    }

    void release_body() {
      if (bodies.fetch_sub(1, std::memory_order_acq_rel) == 1) owner.take()->release_worker_use();
    }
  };

  const xScheduler              scheduler;
  const TimerClock              clock;
  std::unique_ptr<RuntimeTrace> trace;
  sys::_::Mutex                 gate;
  std::atomic<bool>             closed{false};
  std::atomic<bool>             aborting{false};
  uint64_t                      abort_at = UINT64_MAX;
  Shard                         shards[shard_count];
  // Admission holds one use until stop is issued. Active task shards and
  // process drivers hold the others. Joins can outlive the worker pool.
  std::atomic<size_t>     worker_uses{1};
  Vec<ArcWeak<LoopState>> workers;
};

using RuntimeRef = Arc<RuntimeState>;

// A pool thread can execute tasks from several loops. Keep its submission
// cursor and spare result storage on the thread, independent of any one task.
struct PoolWorker {
  explicit PoolWorker(size_t index) : base(index * shards_per_worker % RuntimeState::shard_count) {
    current() = this;
  }
  PoolWorker(const PoolWorker &)            = delete;
  PoolWorker &operator=(const PoolWorker &) = delete;

  ~PoolWorker() {
    current() = nullptr;
    while (count) {
      auto block = spares[--count];
      GlobalAllocator{}.deallocate(block.ptr, block.layout);
    }
  }

  // Only the pointer lives in TLS. A result released by a TLS destructor
  // after the worker exits can still fall back to the global allocator.
  static PoolWorker *&current() {
    static thread_local PoolWorker *worker = nullptr;
    return worker;
  }

  static unsigned next_shard() {
    static thread_local unsigned external = 0;
    auto                        *worker   = current();
    if (!worker) return external++ % RuntimeState::shard_count;
    return worker->base + (worker->submitted++ / batch) % shards_per_worker;
  }

  // Each worker keeps at most 12 KiB of raw join storage. Check only the
  // last slot, evicting a mismatch so a change of result type cannot pin
  // an entire cache of unusable blocks.
  void *take_result(Layout layout) noexcept {
    if (!count || layout.size > max_bytes) return nullptr;
    auto block = spares[--count];
    if (block.layout == layout) return block.ptr;
    GlobalAllocator{}.deallocate(block.ptr, block.layout);
    return nullptr;
  }

  bool recycle_result(void *ptr, Layout layout) noexcept {
    if (layout.size > max_bytes || count == capacity) return false;
    spares[count++] = {ptr, layout};
    return true;
  }

private:
  // Match the steal batch in libx. Keep successive batches on different
  // shards so a remote completion rarely writes the current producer's shard.
  static constexpr unsigned shards_per_worker = 4;
  static constexpr unsigned batch             = 16;
  unsigned                  base;
  unsigned                  submitted = 0;

  struct Block {
    void  *ptr;
    Layout layout;
  };
  static constexpr size_t capacity  = 64;
  static constexpr size_t max_bytes = 192;
  Block                   spares[capacity];
  size_t                  count = 0;
};

class LoopState {
public:
  explicit LoopState(xEventLoop loop)
      : clock(xEventLoopTestClock(loop)), m_loop(loop), m_owner(std::this_thread::get_id()) {
    xListInit(&m_tasks);
  }

  const TimerClock clock;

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

  static bool available() noexcept {
    auto *scheduler = xEventLoopGetScheduler(xEventLoopCurrent());
    if (!scheduler) return false;
    if (!scheduler->context) return true;
    return scheduler->run == &run &&
           (*static_cast<LoopRef *>(scheduler->context))->is_current_loop();
  }

  bool is_current_loop() const {
    return is_owner() && !stopping() && m_loop == xEventLoopCurrent();
  }

  bool stopping() const {
    return m_stopping.load(std::memory_order_acquire);
  }

  bool closed() const {
    return stopping() ||
           (m_runtime && m_runtime.as_deref()->closed.load(std::memory_order_acquire));
  }

  void attach(const RuntimeRef &runtime) {
    if (runtime->scheduler) {
      xErrno rc = xSchedulerAttach(runtime->scheduler, m_loop, &m_worker);
      if (rc == xErrno_NoMemory) throw std::bad_alloc();
      if (rc != xErrno_Ok) throw ExecutorClosed();
    }
    m_runtime = runtime;
  }

  Option<RuntimeRef> runtime() const {
    return m_runtime;
  }

  bool shared() const {
    return m_worker != nullptr;
  }

  // A worker can spend a full dispatch batch while shared work is ready.
  // Use a single blocking step when idle, including loops with no handles.
  void run_worker() {
    while (!stopping())
      xEventLoopRun(m_loop, m_worker && xSchedulerReady(m_worker) ? X_RUN_NOWAIT : X_RUN_WAIT);
  }

  // One budget per claimed task, including immediate re-polls. A nested
  // event-loop run saves and restores the enclosing turn's counter.
  unsigned remaining = 0;

  void track(LoopTask *task) {
    xListAddTail(&m_tasks, task);
  }

  // One instance per type and event loop. A thread may enter several loops
  // in succession or nest them. Only the loop owner touches this list.
  template <class T> T &local() {
    XPP_ASSERT(is_current_loop(), "loop-local value accessed outside its loop");
    static const char key = 0;
    for (auto *entry = m_locals; entry; entry = entry->next)
      if (entry->key == &key) return static_cast<LocalValue<T> *>(entry)->value;
    auto *entry = new LocalValue<T>(&key);
    entry->next = m_locals;
    m_locals    = entry;
    return entry->value;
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
    sys::_::Lock lock(m_gate);
    if (stopping()) return false;
    xMpscPush(&m_head, &m_tail, task);
    xEventLoopWake(m_loop);
    return true;
  }

  void wake() {
    if (is_owner()) return;
    sys::_::Lock lock(m_gate);
    if (m_loop) xEventLoopWake(m_loop);
  }

  void request_stop() {
    sys::_::Lock lock(m_gate);
    m_stopping.store(true, std::memory_order_release);
    if (m_loop) xEventLoopWake(m_loop);
  }

private:
  struct Local {
    explicit Local(const void *key) : key(key) {}
    virtual ~Local() = default;
    const void *key;
    Local      *next;
  };

  template <class T> struct LocalValue final : Local {
    explicit LocalValue(const void *key) : Local(key) {}
    T value{};
  };

  static bool ready(void *arg) {
    auto &state = **static_cast<LoopRef *>(arg);
    return !state.stopping() &&
           (!xMpscEmpty(&state.m_head) || (state.m_worker && xSchedulerReady(state.m_worker)));
  }

  // A pinned producer waiting for its own child can otherwise claim it
  // immediately, before its siblings have had a turn to feed idle peers.
  // Only a new child earns another pinned turn. Nested runs count too.
  void submitted_child(RuntimeState *pool) {
    if (is_current_loop() && m_runtime.as_deref() == pool && pool->workers.len() > 1 &&
        m_pinned_turns < 8)
      m_prefer_shared = false;
  }

  int run_shared(int budget) {
    unsigned previous = remaining;
    remaining         = 128;
    m_pinned_turns    = 0;
    m_prefer_shared   = false;
    int used          = xSchedulerRunOne(m_worker, budget);
    remaining         = previous;
    return used;
  }

  static int run(void *arg, int budget) {
    auto &state = **static_cast<LoopRef *>(arg);
    XPP_ASSERT(state.is_owner(), "running a scheduler on another thread");
    int count = 0;
    while (count < budget && !state.stopping()) {
      bool shared_first = state.m_worker && state.m_prefer_shared;
      if (shared_first) {
        int used = state.run_shared(budget - count);
        if (used) {
          count += used;
          continue;
        }
        state.m_prefer_shared = true;
      }
      auto *task = static_cast<ReadyTask *>(xMpscPop(&state.m_head, &state.m_tail));
      if (task) {
        if (state.m_worker) {
          ++state.m_pinned_turns;
          state.m_prefer_shared = true;
          xSchedulerRelay(state.m_worker);
        }
        task->dispatch(task, false);
        ++count;
      } else {
        if (!state.m_worker || shared_first) break;
        int used = state.run_shared(budget - count);
        if (!used) break;
        count += used;
      }
    }
    return count;
  }

  static void destroy(void *arg) {
    auto *ref   = static_cast<LoopRef *>(arg);
    auto &state = **ref;
    XPP_ASSERT(state.is_owner(), "destroying a scheduler on another thread");
    {
      sys::_::Lock lock(state.m_gate);
      state.m_stopping.store(true, std::memory_order_release);
      state.m_loop = nullptr;
    }
    // Cancellation can drop a timer, a channel or another task. Never
    // hold the cross-thread gate while running destructors.
    while (!xListEmpty(&state.m_tasks)) {
      auto *task = static_cast<LoopTask *>(state.m_tasks.next);
      task->cancel(task);
    }
    while (state.m_locals) {
      auto *entry    = state.m_locals;
      state.m_locals = entry->next;
      delete entry;
    }
    while (auto *node = xMpscPop(&state.m_head, &state.m_tail)) {
      auto *task = static_cast<ReadyTask *>(node);
      task->dispatch(task, true);
    }
    delete ref;
  }

  friend class TaskState;
  Option<RuntimeRef>    m_runtime;
  xSchedulerWorker      m_worker        = nullptr;
  unsigned              m_pinned_turns  = 0;
  bool                  m_prefer_shared = false;
  xEventLoop            m_loop;
  const std::thread::id m_owner;
  sys::_::Mutex         m_gate;
  std::atomic<bool>     m_stopping{false};
  xMpsc                *m_head = nullptr;
  xMpsc                *m_tail = nullptr;
  xList                 m_tasks;
  Local                *m_locals = nullptr;
};

inline void RuntimeState::release_worker_use() {
  if (worker_uses.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
  for (const auto &worker : workers) {
    auto loop = worker.upgrade();
    if (loop) loop.as_deref()->request_stop();
  }
}

} // namespace _
} // namespace xpp

#endif // XPP_SCHEDULER_H
