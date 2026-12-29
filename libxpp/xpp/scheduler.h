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
#include <new>

#include <xpp/allocator.h>
#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/promise/error.h>
#include <xpp/result.h>
#include <xpp/sys/internal.h>
#include <xpp/sys/mutex.h>
#include <xpp/task/work_group.h>
#include <xpp/vec.h>

#include <x/base/list.h>
#include <x/base/memory.h>
#include <x/base/scheduler.h>
#include <x/base/task.h>
#include <x/base/thread.h>
#include <x/base/time.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

namespace xpp {

namespace tracing {
class Subscriber;
}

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

  // Rollback must not run user hooks or allocate a flush barrier, especially
  // when lack of memory is what prevented startup.
  void started() noexcept {
    flush_pending.store(true, std::memory_order_release);
  }

  void flush_once() noexcept {
    if (flush_pending.exchange(false, std::memory_order_acq_rel)) flush();
  }

private:
  std::atomic<bool>   flush_pending{false};
  std::atomic<size_t> active_workers{0};
};

using ReadyTask = xPinnedTask;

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

#if X_SIMULATION
// The controller can publish a root or freeze a trace while no worker
// is bound, including after the last node has crashed.
struct SimulationClockScope {
  explicit SimulationClockScope(xTestClock clock) : previous(xSimSwapClock(clock)) {}
  ~SimulationClockScope() {
    xSimSwapClock(previous);
  }
  SimulationClockScope(const SimulationClockScope &)            = delete;
  SimulationClockScope &operator=(const SimulationClockScope &) = delete;
  xTestClock            previous;
};
#endif

// Admission and final teardown are separate. Tasks that were already
// accepted can still enqueue wakes and owner-thread cleanup while closing.
struct RuntimeState {
  static Result<Arc<RuntimeState>, AllocError> try_create(bool pooled, xTestClock clock = nullptr) {
    auto state = Arc<RuntimeState>::try_make(pooled, clock);
    if (!state || (pooled && !(*state)->scheduler)) return err(AllocError{});
    (*state)->self = ArcWeak<RuntimeState>(*state);
    return state;
  }

  static Arc<RuntimeState> create(bool pooled = true, xTestClock clock = nullptr) {
    auto state = try_create(pooled, clock);
    if (!state) XPP_THROW(std::bad_alloc(), "xpp out of memory");
    return std::move(*state);
  }

  explicit RuntimeState(bool pooled = true, xTestClock test_clock = nullptr)
      : scheduler(pooled ? xSchedulerCreate() : nullptr), clock(test_clock) {
    xListInit(&tasks);
    xListInit(&cancelling);
  }

  ~RuntimeState() {
    join_blocking();
    if (trace) trace->flush_once();
    xSchedulerRelease(scheduler);
  }

  void request_stop(uint64_t grace_ms = 0);
  void release_worker_use();

  // A worker use acquired at admission keeps the pool alive. Only the
  // first submit needs to take the runtime gate again to race with close.
  xErrno blocking_pool(xTaskGroup &out) {
    out = blocking_group.load(std::memory_order_acquire);
    if (out) return xErrno_Ok;
    sys::_::Lock lock(gate);
    if (closed.load(std::memory_order_relaxed)) return xErrno_InvalidState;
    out = blocking_group.load(std::memory_order_relaxed);
    if (!out) {
      out = xTaskGroupCreate(&blocking_limits);
      if (!out) return xErrno_NoMemory;
      blocking_group.store(out, std::memory_order_release);
    }
    return xErrno_Ok;
  }

  // Called after all loops have exited. Escaped executors may still own
  // this state, but no new job can reach the group.
  void join_blocking() {
    auto group = blocking_group.exchange(nullptr, std::memory_order_acq_rel);
    if (group) xTaskGroupDestroy(group);
  }

  const xScheduler              scheduler;
  const TimerClock              clock;
  Own<RuntimeTrace>             trace;
  ArcWeak<RuntimeState>         self;
  sys::_::Mutex                 gate;
  std::atomic<bool>             closed{false};
  std::atomic<bool>             aborting{false};
  uint64_t                      abort_at = UINT64_MAX;
  // Only tasks needing C++ cancellation participate in these lists.
  // Independent shared tasks use the scheduler's existing admission count.
  xList tasks;
  xList cancelling;
  // The initial use covers every native finish. Pinned and blocking bodies,
  // deferred fiber unwinds and process drivers each hold a separate use.
  std::atomic<size_t>     worker_uses{1};
  Vec<ArcWeak<LoopState>> workers;
  xTaskGroupConf          blocking_limits{1, Blocking::kDefaultQueueCapacity};
  std::atomic<xTaskGroup> blocking_group{nullptr};

  // Keep synchronization at a stable address when the owning handle moves.
  // Only the Runtime owns the strong loop references, avoiding a cycle.
  sys::Mutex<Vec<xThread>> threads;
  std::atomic<size_t>      next_executor{0};
};

using RuntimeRef = Arc<RuntimeState>;

// Only raw storage is recycled, on whichever worker drops the last weak
// reference. A late drop on an outside thread uses the global allocator.
struct PoolWorker {
  PoolWorker() {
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

  static Result<Span<uint8_t>, AllocError> allocate(Layout layout) {
    auto *worker = current();
    auto *ptr    = worker ? worker->take(layout) : nullptr;
    if (ptr)
      return Result<Span<uint8_t>, AllocError>(
        ok, Span<uint8_t>(static_cast<uint8_t *>(ptr), layout.size));
    return GlobalAllocator{}.allocate(layout);
  }

  static void deallocate(void *ptr, Layout layout) noexcept {
    auto *worker = current();
    if (!worker || !worker->recycle(ptr, layout)) GlobalAllocator{}.deallocate(ptr, layout);
  }

private:
  // Limit total storage even when results share their block with a task.
  // Check one slot and evict a mismatch on a change of workload.
  void *take(Layout layout) noexcept {
    if (!count || layout.size > max_bytes) return nullptr;
    auto block = spares[--count];
    bytes -= block.layout.size;
    if (block.layout == layout) return block.ptr;
    GlobalAllocator{}.deallocate(block.ptr, block.layout);
    return nullptr;
  }

  bool recycle(void *ptr, Layout layout) noexcept {
    if (layout.size > max_bytes || count == capacity || bytes + layout.size > budget) return false;
    bytes += layout.size;
    spares[count++] = {ptr, layout};
    return true;
  }

  struct Block {
    void  *ptr;
    Layout layout;
  };
  static constexpr size_t capacity  = 64;
  static constexpr size_t max_bytes = 1024;
  static constexpr size_t budget    = 16 * 1024;
  Block                   spares[capacity];
  size_t                  count = 0;
  size_t                  bytes = 0;
};

class LoopState {
public:
  explicit LoopState(xEventLoop loop) : clock(xEventLoopTestClock(loop)), m_loop(loop) {
    xListInit(&m_tasks);
  }

  const TimerClock clock;

  // Created lazily on first use, including for loops entered via the C API.
  // The loop owns one reference. Wakers can outlive the loop itself.
  static const LoopRef &get(xEventLoop loop) {
    auto *ref = static_cast<LoopRef *>(xSchedulerPinnedContext(loop, &destroy));
    if (!ref) {
      if (!xEventLoopGetScheduler(loop)) XPP_THROW(ExecutorClosed(), "xpp executor closed");
      auto rc = install(loop, ref);
      if (rc == xErrno_NoMemory) XPP_THROW(std::bad_alloc(), "xpp out of memory");
      XPP_ASSERT(rc == xErrno_Ok, "event loop already has a scheduler or is not current");
    }
    XPP_ASSERT((*ref)->is_owner(), "event loop is owned by another thread");
    return *ref;
  }

  // A newly created loop has no pinned queue. Transfer its reference
  // only after libx accepts the destruction callback.
  static xErrno install(xEventLoop loop, LoopRef *&ref) {
    auto state = LoopRef::try_make(loop);
    if (!state) return xErrno_NoMemory;
    Own<LoopRef> owner(new (std::nothrow) LoopRef(std::move(*state)));
    if (!owner) return xErrno_NoMemory;
    auto rc = xSchedulerInstallPinned(loop, owner.get(), &destroy);
    if (rc == xErrno_Ok) ref = owner.release();
    return rc;
  }

  bool is_owner() const {
#if X_SIMULATION
    if (m_virtual_owner && m_virtual_owner != xEventLoopCurrent()) return false;
#endif
    return m_owner.is_current();
  }

  static bool available() noexcept {
    auto *scheduler = xEventLoopGetScheduler(xEventLoopCurrent());
    if (!scheduler) return false;
    if (!scheduler->context) return true;
    auto *ref = static_cast<LoopRef *>(xSchedulerPinnedContext(xEventLoopCurrent(), &destroy));
    return ref && (*ref)->is_current_loop();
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

  xErrno try_attach(const RuntimeRef &runtime) {
    if (runtime->scheduler) {
      xErrno rc = xSchedulerAttach(runtime->scheduler, m_loop, &m_worker);
      if (rc != xErrno_Ok) return rc;
    }
    m_runtime = runtime;
    return xErrno_Ok;
  }

  void attach(const RuntimeRef &runtime) {
    const auto rc = try_attach(runtime);
    if (rc == xErrno_NoMemory) XPP_THROW(std::bad_alloc(), "xpp out of memory");
    if (rc != xErrno_Ok) XPP_THROW(ExecutorClosed(), "xpp executor closed");
  }

  Option<RuntimeRef> runtime() const {
    return m_runtime;
  }

  bool shared() const {
    return m_worker != nullptr;
  }

  void run_worker() {
    auto rc = xSchedulerRunPinned(m_loop);
    XPP_ASSERT(rc == xErrno_Ok, "runtime worker must drive its own loop outside dispatch");
  }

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
    auto *entry = new_object<LocalValue<T>>(&key);
    entry->next = m_locals;
    m_locals    = entry;
    return entry->value;
  }

  void track_fiber(LoopTask *task) {
    // Unwind child stacks before their parents and any spawning closures.
    xListAddHead(&m_tasks, task);
  }

  void wait() {
    if (stopping()) XPP_THROW(TaskCancelled(), "xpp task cancelled");
    LoopDispatch::run(m_loop, X_RUN_WAIT);
  }

  // The gate covers publication AND the last access to the backend. A
  // remote thread can never hold a live raw loop across close(). The loop
  // thread itself is serialized with close and can skip the mutex.
  bool enqueue(ReadyTask *task) {
    sys::_::Lock lock;
    if (!is_owner()) lock = sys::_::Lock(m_gate);
    return xSchedulerPostPinned(m_loop, task) == xErrno_Ok;
  }

  void wake() {
    if (is_owner()) return;
    sys::_::Lock lock(m_gate);
    if (m_loop) xEventLoopWake(m_loop);
  }

  void request_stop() {
    sys::_::Lock lock(m_gate);
    m_stopping.store(true, std::memory_order_release);
    if (!m_loop) return;
    xSchedulerClosePinned(m_loop);
#if X_SIMULATION
    if (m_virtual_owner) xSimRequestExit(m_loop);
#endif
  }

#if X_SIMULATION
  // Only read by the controller between steps on the owning thread.
  bool retired() const {
    return !m_loop;
  }
#endif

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
    delete ref;
  }

  Option<RuntimeRef>    m_runtime;
  xSchedulerWorker       m_worker = nullptr;
  xEventLoop            m_loop;
#if X_SIMULATION
  const xEventLoop m_virtual_owner = xSimCurrent() ? m_loop : nullptr;
#endif
  const sys::_::ThreadId m_owner;
  sys::_::Mutex         m_gate;
  std::atomic<bool>      m_stopping{false};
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
