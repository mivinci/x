/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * spawn.h - Submit owned callables to the runtime or the current loop.
 */

#ifndef XPP_TASK_SPAWN_H
#define XPP_TASK_SPAWN_H

#include <atomic>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/handle.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/promise/context.h>
#include <xpp/promise/error.h>
#include <xpp/promise/waker.h>
#include <xpp/scheduler.h>
#include <xpp/task/join.h>
#include <xpp/tuple.h>

#include <x/base/scheduler.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

#if X_TRACING
#include <xpp/tracing/span.h>

#include <x/base/trace.h>
#endif

namespace xpp {

namespace _ {

struct BlockingTarget;

template <class Func, class... Args>
using TaskResult =
  typename ReducePromise<StoredResult<Func, typename std::decay<Args>::type...>>::Type;

// Arguments belong to the submitted task. Construct the promise on the
// receiving worker, retaining the closure for the lifetime of the chain.
template <class Func, class... Args> struct TaskCall {
  using Return = StoredResult<Func, Args...>;
  Func                fn;
  Tuple<Args...>      args;

  Return operator()() {
    return invoke(typename MakeIndexSequence<sizeof...(Args)>::Type{});
  }

  template <size_t... I> Return invoke(IndexSequence<I...>) {
    return fn(std::move(xpp::get<I>(args))...);
  }
};

// Forward directly into the driver's lazy node when there are no arguments.
template <class Func> Func &&defer_task(Func &&fn) {
  return std::forward<Func>(fn);
}

template <class Func, class... Args>
TaskCall<typename std::decay<Func>::type, typename std::decay<Args>::type...>
defer_task(Func &&fn, Args &&...args) {
  using Call      = TaskCall<typename std::decay<Func>::type, typename std::decay<Args>::type...>;
  using Arguments = decltype(Call::args);
  return Call{std::forward<Func>(fn), Arguments(std::forward<Args>(args)...)};
}

// Internal drivers can also submit an operation already constructed on its loop.
template <class Body> struct Submission {
  using Type = TaskResult<Body>;
};
template <class T> struct Submission<Promise<T>> {
  using Type = T;
};
template <class Body>
using SubmissionResult = typename Submission<typename std::decay<Body>::type>::Type;

// The scheduler can still be unlinking its node after finish destroyed
// the driver and the last waker. The weak reference keeps the backing
// memory alive until libx releases its completion reference.
struct SharedRunnable final : xRunnableStorage {
  explicit SharedRunnable(const WakeRef &wake) : block(wake) {
    // Earlier shared libraries left this byte of in-place storage unused.
    short_polls = 0;
  }

  static void release(xRunnable task) {
    auto *self = static_cast<SharedRunnable *>(task);
    auto  keep = std::move(self->block);
    self->~SharedRunnable();
  }

  WeakWakeRef block;
};

// The two scheduling paths share the body, context and exit barrier. Only
// pinned tasks use the intrusive loop links. A shared task transfers poll
// ownership to libx and can be destroyed by any worker after the last poll.
template <class T, class Output> struct SpawnState final : LocalRoot {
  using Storage = TaskStorage<T>;
  using Value   = typename Storage::Stored;

  // The destination chooses what to embed in the waker allocation.
  using ResultSlot = typename Output::ResultSlot;

  // Only pinned tasks need both an initial queue entry and a link on the
  // owner's cancellation list. The waker keeps this slot alive until detach.
  struct PinnedRunnable final : ReadyTask, LoopTask {
    explicit PinnedRunnable(SpawnState *driver) : driver(driver) {
      dispatch = &start;
      cancel   = &on_cancel;
    }
    SpawnState *driver;
  };

  template <class Runnable> struct RunnableSlot : ResultSlot {
    alignas(Runnable) unsigned char bytes[sizeof(Runnable)];
  };

  enum class BodyStorage : uint8_t {
    Separate,
    Embedded,
    Trivial
  };

  struct Drop {
    void deallocate(void *ptr, Layout) const noexcept {
      auto *self = static_cast<SpawnState *>(ptr);
      if (self->storage != BodyStorage::Separate) {
        // The driver's own waker may hold the last reference to this block.
        auto keep = std::move(self->waker);
        self->~SpawnState();
      } else {
        Own<SpawnState, PromiseNodeAllocator> owner(self);
      }
    }
  };

  // A worker can finish before submission returns. Keep the wake reference
  // and the addresses of the unused slots on the submitting stack.
  class Owner {
  public:
    template <class Slot>
    Owner(SpawnState *state, WakeRef keep, Slot *slot)
        : m_state(state), m_keep(std::move(keep)), m_result(slot), m_runnable(slot->bytes) {}

    SpawnState *operator->() const noexcept {
      return static_cast<SpawnState *>(m_state.get());
    }

    ResultSlot &result_slot() const noexcept {
      return *m_result;
    }

    template <class Target> task::JoinHandle<T> launch(const Target &target) {
      auto *driver = operator->();
      auto  state                = m_result->make_result(m_keep);
      driver->output.destination = WeakJoinRef<T>(state);
      auto task                  = driver->task;
      // Submission can destroy the driver. Transfer the submitter's wake
      // reference to the handle once the native runnable has been bound.
      schedule(target);
      return task::JoinHandle<T>(std::move(state), std::move(task),
                                 PromiseWaker(std::move(m_keep)));
    }

    void schedule(const LoopRef &loop) {
      release()->schedule(loop, m_runnable);
    }

    void schedule(const RuntimeRef &runtime) {
      release()->schedule_shared(runtime, m_keep, m_runnable);
    }

    void schedule(const BlockingTarget &target);

  private:
    SpawnState *release() noexcept {
      return static_cast<SpawnState *>(m_state.release());
    }

    OwnedHandle<Drop> m_state;
    WakeRef           m_keep;
    ResultSlot       *m_result;
    void             *m_runnable;
  };

  SpawnState(const LoopRef *loop, Promise<T> promise, Output out, const TaskOptions &options,
             const PromiseWaker &initial, BodyStorage storage)
      : LocalRoot(initial), node(_extract_node(std::move(promise))),
        task(options.lazy_root
               ? Option<TaskRef>()
               : Option<TaskRef>(TaskState::create(initial, options, this, &publish))),
        bindings(options.parent || options.scope ? TaskContext::snapshot() : Bindings()),
#if X_TRACING
        trace(options.parent || options.scope ? tracing::_::snapshot() : tracing::_::Snapshot()),
#endif
        output(std::move(out)), storage(storage) {
    lazy_root = options.lazy_root;
    if (lazy_root) {
      lookup = [](LocalRoot *root, bool create) {
        auto *self = static_cast<SpawnState *>(root);
        return create ? self->track_root() : self->task.as_deref();
      };
      last = [](LocalRoot *root) { static_cast<SpawnState *>(root)->local_done(); };
    }
    if (loop) wake_state()->queued.store(true, std::memory_order_relaxed);
  }

  template <class Body>
  static Owner make(const LoopRef *loop, Body &&body, Output out, const TaskOptions &options) {
    if (loop)
      return make_driver<PinnedRunnable>(loop, std::forward<Body>(body), std::move(out), options);
    return make_driver<SharedRunnable>(loop, std::forward<Body>(body), std::move(out), options);
  }

  template <class Block> static PromiseWaker make_waker(const LoopRef *loop, Block *&block) {
    if (loop)
      return PromiseWaker(ArcTail::make<WakeState, WakeAllocator>(block, *loop, &on_wake, nullptr));
    return PromiseWaker(ArcTail::make<WakeState, WakeAllocator>(block));
  }

  template <class Runnable>
  static Owner make_driver(const LoopRef *loop, Promise<T> promise, Output &&out,
                           const TaskOptions &options) {
    RunnableSlot<Runnable> *slot;
    auto                    initial = make_waker(loop, slot);
    auto *driver = promise::allocate<SpawnState>(nullptr, loop, std::move(promise), std::move(out),
                                                 options, initial, BodyStorage::Separate);
    return Owner(driver, initial.m_state.take(), slot);
  }

  template <class Runnable, class Func>
  static Owner make_driver(const LoopRef *loop, Func &&fn, Output &&out,
                           const TaskOptions &options) {
    using Node = LazyNode<Func>;
    struct Block {
      alignas(SpawnState) unsigned char state[sizeof(SpawnState)];
      promise::Slot<Node> body;
    };
    // A stale waker may outlive publication. Bound the trailing storage
    // and keep large captures and results independently reclaimable.
    constexpr size_t max_inline_bytes = 512;
    if (sizeof(Block) > max_inline_bytes)
      return make_driver<Runnable>(loop, xpp::lazy(std::forward<Func>(fn)), std::move(out),
                                   options);

    struct InlineBlock : RunnableSlot<Runnable> {
      Block driver;
    };
    InlineBlock *slot;
    auto         initial = make_waker(loop, slot);
    Promise<T> body(OwnPromiseNode<T>(slot->driver.body.emplace(nullptr, std::forward<Func>(fn))));
    // Only a direct lazy value has no continuation to tear down. A
    // nontrivial capture can still observe its task during destruction.
    using Call             = typename std::decay<Func>::type;
    constexpr bool trivial = std::is_same<Node, LazyPromiseNode<T, Call>>::value &&
                             std::is_trivially_destructible<Call>::value;
    auto *driver =
      ::new (slot->driver.state) SpawnState(loop, std::move(body), std::move(out), options, initial,
                                            trivial ? BodyStorage::Trivial : BodyStorage::Embedded);
    return Owner(driver, initial.m_state.take(), slot);
  }

#if X_TRACING
  void emit(xTraceKind kind, uint64_t value = 0) const {
    X_TRACE_AT(native, kind, native.task_id, value);
  }

  void bind(const RuntimeState *runtime) {
    if (!trace.subscriber) trace.subscriber = trace.span.subscriber();
    if (!trace.subscriber && runtime && runtime->trace)
      trace.subscriber = runtime->trace->subscriber();
    if (!trace.subscriber) trace.subscriber = tracing::global_default();
    const auto context = trace.span.context();
    if (context.distributed()) {
      native = trace.subscriber.native_context(context, 0);
      if (native.sink) native.task_id = xTraceNextId();
    } else if (trace.subscriber.native_context().sink) {
      native = trace.subscriber.native_context(context, xTraceNextId());
    }
  }
#endif

  // Child submission, fiber creation and waiting for cancellation require
  // a task identity. Reading local values and registering cleanup do not.
  TaskState *track_root() {
    if (!task) {
      task = TaskState::create(waker, TaskOptions{}, this, &publish);
      registration.track_root(runtime, waker);
      auto *state = task.as_deref();
      state->link_local();
      if (closing_body) state->closing(error, cancelled);
    }
    return task.as_deref();
  }

  bool admit(const RuntimeRef *owner) {
    auto *target = owner ? owner->get() : nullptr;
#if X_TRACING
    bind(target);
#endif
    const bool pinned = wake_state()->loop.is_some();
    if (lazy_root && !pinned) {
      // Native admission owns the worker until shared_finish returns.
      // The root needs a strong runtime reference only upon promotion.
      runtime = target;
      if (!target->closed.load(std::memory_order_acquire)) return true;
    } else if (registration.admit(owner, task.as_deref(), waker, pinned)) {
      return true;
    }
#if X_TRACING
    {
      tracing::_::TaskActivation activation(trace, native.task_id);
      node.reset();
    }
#else
    node.reset();
#endif
    publish(this, async_failure(AsyncError::ExecutorClosed));
    return false;
  }

  void schedule(const LoopRef &loop, void *storage) {
#if X_SIMULATION && X_TRACING
    SimulationClockScope clock(loop->clock.handle);
#endif
    auto owner = loop->runtime();
    if (owner) {
      auto ref = owner.take();
      if (!admit(&ref)) return;
    } else if (!admit(nullptr)) {
      return;
    }
#if X_TRACING
    emit(xTraceKind_TaskSubmit, xTraceCurrent().task_id);
    emit(xTraceKind_TaskEnqueue);
#endif
    auto *entry = ::new (storage) PinnedRunnable(this);
    if (!loop->enqueue(entry)) {
      finish(async_failure(AsyncError::ExecutorClosed), false);
      return;
    }
  }

  void schedule_shared(const RuntimeRef &runtime, const WakeRef &keep, void *storage) {
#if X_SIMULATION && X_TRACING
    SimulationClockScope clock(runtime->clock.handle);
#endif
    if (!admit(&runtime)) return;
    auto *handle = ::new (storage) SharedRunnable(keep);
#if X_TRACING
    const auto rc =
      xSchedulerSubmitInPlaceTraced(runtime->scheduler, handle, &shared_poll, &shared_finish, this,
                                    &SharedRunnable::release, native);
#else
    const auto rc = xSchedulerSubmitInPlace(runtime->scheduler, handle, &shared_poll,
                                            &shared_finish, this, &SharedRunnable::release);
#endif
    if (rc != xErrno_Ok) {
      handle->~SharedRunnable();
      finish(async_failure(AsyncError::ExecutorClosed), false);
      return;
    }
    keep->bind(handle);
  }

  static void start(ReadyTask *entry, bool closing) {
    auto *pinned = static_cast<PinnedRunnable *>(entry);
    auto *self   = pinned->driver;
    if (closing) {
      self->finish(nullptr, true);
      return;
    }
    auto &state  = *self->wake_state();
    state.target = pinned;
    state.loop.as_deref()->track(pinned);
#if X_SIMULATION
    state.first_poll = xSimSteps(xSimCurrent());
#endif
    state.queued.exchange(false, std::memory_order_acq_rel);
    self->poll_local();
  }

  static void on_cancel(LoopTask *entry) {
    static_cast<PinnedRunnable *>(entry)->driver->finish(nullptr, true);
  }

  static void on_wake(void *arg) {
    auto *self = static_cast<PinnedRunnable *>(arg)->driver;
    // Nested event-loop runs may consume our ready entry during a poll.
    if (self->polling)
      self->repoll = true;
    else {
#if X_TRACING
      self->emit(xTraceKind_TaskWake);
#endif
      self->poll_local();
    }
  }

  xPoll poll_body(PromiseContext &cx) {
#if X_TRACING
    tracing::_::TaskActivation activation(&trace, native);
#endif
    return poll_node(cx);
  }

  xPoll poll_node(PromiseContext &cx) {
    TaskContext context(task.as_deref(), this, bindings);
    XPP_TRY {
      if (task ? !task.as_deref()->may_poll()
               : wake_state()->aborted.load(std::memory_order_acquire) ||
                   (runtime && runtime->aborting.load(std::memory_order_acquire))) {
        cancelled = true;
        return xPoll_Ready;
      }
      Storage::store(result, node->poll(cx));
      if (cx.failed()) {
        error = cx.take_failure();
        return xPoll_Ready;
      }
      if (result) return xPoll_Ready;
      return cx.m_reschedule ? xPoll_Yield : xPoll_Pending;
    }
    XPP_CATCH(...) {
      error = current_failure();
      return xPoll_Ready;
    }
  }

  void poll_local() {
#if X_TRACING
    emit(xTraceKind_TaskPollBegin);
#endif
    polling = true;
    PromiseContext cx(waker);
    auto           status = poll_body(cx);
    polling               = false;
#if X_TRACING
    emit(xTraceKind_TaskPollEnd, static_cast<uint64_t>(status));
#endif
    if (status == xPoll_Ready) {
      finish(error, cancelled);
    } else if (repoll) {
      repoll = false;
      waker.wake();
    }
  }

  static xPoll shared_poll(void *arg, xRunnable handle) {
    auto *self = static_cast<SpawnState *>(arg);
    self->wake_state()->bind(handle);
    PromiseContext::TaskRoute route(self->waker);
    PromiseContext            cx;
    cx.m_route = &route;
    // A new claim gets fresh credit. An immediate retry shares the previous
    // poll's credit, even when that poll ran a nested event loop.
    if (self->remaining != cx.m_remaining && xRunnableIsRepoll(handle)) {
      if (!self->remaining) {
#if X_TRACING
        self->emit(xTraceKind_TaskBudgetExhausted);
#endif
        return xPoll_Yield;
      }
      cx.m_remaining = self->remaining;
    }
    if (xRunnablePrefersShortPoll(handle) && !xRunnableIsRepoll(handle))
      cx.m_producer = self->node.get();
    xPoll result    = self->poll_body(cx);
    self->remaining = cx.m_remaining;
    return result;
  }

  static void shared_finish(void *arg, bool aborted) {
    auto *self = static_cast<SpawnState *>(arg);
    self->finish(self->error, aborted || self->cancelled);
  }

  void finish(Failure failure, bool aborted) {
#if X_TRACING
    const bool pinned = wake_state()->loop.is_some();
    if (pinned && aborted) emit(xTraceKind_TaskCancel);
    if (pinned) emit(xTraceKind_TaskFinish, aborted ? 1 : 0);
#endif
    if (auto *entry = static_cast<PinnedRunnable *>(wake_state()->target)) {
      wake_state()->detach();
      xListDel(entry);
    }
    // An unpromoted shared root with no cleanup tickets can publish a
    // successful value immediately. Its inline callable cannot add a
    // ticket from a destructor, and no loop needs to release a worker.
    if (!task && storage == BodyStorage::Trivial && !waiting && !failure && !aborted &&
        !wake_state()->loop) {
      node.reset();
      return publish(this, {});
    }
    if (task) {
      task.as_deref()->closing(std::move(failure), aborted);
#if XPP_FIBER
      auto *shared = wake_state()->loop ? nullptr : registration.pool.as_deref();
      if (task.as_deref()->defer_body_drop(
            [](void *arg) { static_cast<SpawnState *>(arg)->drop_body(true); }, shared))
        return;
#endif
    } else {
      error     = std::move(failure);
      cancelled = aborted;
      if (error || cancelled) wake_state()->stop_requested.store(true, std::memory_order_release);
    }
    drop_body();
  }

  void drop_body(bool deferred = false) {
    closing_body = true;
    if (storage == BodyStorage::Trivial) {
      node.reset();
    } else {
      TaskContext context(task.as_deref(), this, bindings);
#if X_TRACING
      tracing::_::TaskActivation activation(trace, native.task_id);
#endif
      node.reset();
    }
    bindings = none;
    // The task stays cancellable until publication. Release the worker
    // when the body ends, as cleanup may need an outside loop whose
    // owner is waiting in shutdown(). finish_drop can destroy this driver.
    auto worker = deferred || wake_state()->loop ? registration.pool : Option<RuntimeRef>();
    finish_drop();
    if (worker) worker.as_deref()->release_worker_use();
  }

  static void discard_result(void *arg) {
    auto *self = static_cast<SpawnState *>(arg);
#if X_TRACING
    tracing::_::TaskActivation activation(self->trace, self->native.task_id);
#endif
    TaskContext context(self->task.as_deref(), self, self->bindings);
    Storage::discard(self->result);
  }

  void finish_drop() {
    auto discard =
      result && !std::is_trivially_destructible<Value>::value ? &discard_result : nullptr;
    if (waiting) {
      registration.track_root(runtime, waker);
      // A child can join the root after the first cleanup was registered.
      // Transfer all earlier acknowledgements to one ticket on the tree.
      if (task) {
        task.as_deref()->add_cleanup();
        task.as_deref()->body_done(discard);
      } else {
        // An abort during the final poll preserves Ready. An abort that
        // arrives while the finished body is awaiting cleanup cancels it.
        watch_abort = !wake_state()->aborted.load(std::memory_order_acquire);
      }
      return release();
    }
    if (task) return task.as_deref()->body_done(discard);
    local_done();
  }

  void local_done() {
    if (task) return task.as_deref()->cleanup_done();
    if (watch_abort && wake_state()->aborted.load(std::memory_order_acquire)) cancelled = true;
    if (cancelled && !error) error = cancelled_join();
    if (error && result) {
      // Restore the driver's ticket before the value's destructor can
      // register work or complete it on a different thread.
      outstanding.store(1, std::memory_order_relaxed);
      waiting = false;
      discard_result(this);
      return finish_drop();
    }
    publish(this, std::move(error));
  }

  static void publish(void *arg, Failure failure) {
    auto             *self = static_cast<SpawnState *>(arg);
    OwnedHandle<Drop> owner(self);
#if X_TRACING
    tracing::_::TaskActivation activation(&self->trace, self->native);
#endif
    self->registration.retire();
    if (self->lazy_root && self->task) self->task.as_deref()->unlink_local();
    // Each output converts a failed value move into a failed completion.
    // Once published, a throwing wake callback must never replay the output.
    XPP_TRY {
      bool secondary = self->task && self->task.as_deref()->secondary_failure();
      self->output(std::move(self->result), std::move(failure), secondary);
    }
    XPP_CATCH(...) {
      LoopDispatch::callback_failed();
    }
#if X_TRACING
    self->emit(xTraceKind_TaskPublish);
#endif
  }

  OwnPromiseNode<T> node;
  Option<TaskRef>   task;
  RuntimeEntry      registration;
  Bindings          bindings;
#if X_TRACING
  tracing::_::Snapshot trace;
  xTraceContext        native = xTraceContext();
#endif
  Output        output;
  Option<Value> result;
  Failure       error;

  const BodyStorage storage;
  bool         cancelled    = false;
  bool         lazy_root    = false;
  bool         closing_body = false;
  bool         watch_abort  = false;
  bool         polling      = false;
  bool         repoll       = false;
  uint8_t      remaining    = PromiseContext::kPollBudget;
};

template <class Body, class T = SubmissionResult<Body>>
task::JoinHandle<T> submit(const LoopRef &loop, Body &&body, TaskOptions options = {}) {
  static_assert(!std::is_reference<T>::value, "tasks must return owned values");
  using Driver      = SpawnState<T, JoinOutput<T>>;
  options.lazy_root = !options.parent && !options.scope;
  auto driver       = Driver::make(&loop, std::forward<Body>(body), JoinOutput<T>{}, options);
  return driver.launch(loop);
}

template <class Body, class T = SubmissionResult<Body>>
task::JoinHandle<T> submit_shared(const RuntimeRef &runtime, Body &&body,
                                  TaskOptions options = {}) {
  static_assert(!std::is_reference<T>::value, "tasks must return owned values");
  static_assert(!LocalResult<T>::value, "thread-local results require spawn_local");
  using Driver      = SpawnState<T, JoinOutput<T>>;
  options.lazy_root = !options.parent && !options.scope && !options.isolated && !options.service;
#if X_SIMULATION
  options.shared_clock = runtime->clock.handle;
#endif
  auto driver       = Driver::make(nullptr, std::forward<Body>(body), JoinOutput<T>{}, options);
  return driver.launch(runtime);
}

inline const LoopRef &current_loop() {
  auto loop = xEventLoopCurrent();
  if (!loop) XPP_THROW_AS(std::logic_error, "task submission requires an event loop");
  return LoopState::get(loop);
}

template <class Body, class T = SubmissionResult<Body>>
task::JoinHandle<T> submit_current(Body &&body, const TaskOptions &options = {}) {
  const auto &loop    = current_loop();
  auto        runtime = loop->runtime();
  if (loop->shared()) return submit_shared(runtime.take(), std::forward<Body>(body), options);
  return submit(loop, std::forward<Body>(body), options);
}

// Connection drivers already hold a constructed operation on their loop.
// They have no result consumer or control handle.
template <class T> void spawn_detached(Promise<T> promise) {
  using Driver     = SpawnState<T, JoinOutput<T>>;
  const auto &loop = current_loop();
  TaskOptions options;
  options.lazy_root = true;
  Driver::make(&loop, std::move(promise), JoinOutput<T>{}, options).schedule(loop);
}

} // namespace _

namespace task {

/// Submit an independent task. Its callable and owned arguments live through
/// the returned chain, including a capturing coroutine lambda's final poll.
template <class Func, class... Args>
JoinHandle<_::TaskResult<Func, Args...>> spawn(Func &&fn, Args &&...args) {
  return _::submit_current(_::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...));
}

/// Pin an independent task to the current loop, even inside a migrating task.
template <class Func, class... Args>
JoinHandle<_::TaskResult<Func, Args...>> spawn_local(Func &&fn, Args &&...args) {
  return _::submit(_::current_loop(),
                   _::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...));
}

} // namespace task

using task::spawn;
using task::spawn_local;

} // namespace xpp

#endif // XPP_TASK_SPAWN_H
