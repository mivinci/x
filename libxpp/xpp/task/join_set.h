/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * join_set.h - Collect independently scheduled tasks in completion order.
 */

#ifndef XPP_TASK_JOIN_SET_H
#define XPP_TASK_JOIN_SET_H

#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/promise/allocator.h>
#include <xpp/promise/error.h>
#include <xpp/promise/waker.h>
#include <xpp/runtime/core.h>
#include <xpp/runtime/executor.h>
#include <xpp/sys/internal.h>
#include <xpp/task/join.h>
#include <xpp/task/scope.h>
#include <xpp/task/spawn.h>
#include <xpp/task/state.h>

#include <x/base/list.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

namespace xpp {
namespace task {

/// A single consumer can add tasks and await the next completion. Tasks
/// run on their selected executors. Destroying the set requests abort
/// for all outstanding tasks, without blocking their owner threads.
template <class T> class JoinSet {
  static_assert(!std::is_reference<T>::value, "JoinSet requires owned task results");
  using Storage = _::TaskStorage<T>;
  using Value   = typename Storage::Value;
  using Stored  = typename Storage::Stored;

  struct Control {
    Option<_::TaskRef> task;
    PromiseWaker       wake;

    void abort() {
      if (task)
        task.as_deref()->request_abort();
      else
        _::TaskState::request_local(wake, true);
    }
  };

  struct Inbox;

  struct Entry : xList {
    Entry(Control control, const Arc<Inbox> &target) : control(std::move(control)), inbox(target) {}
    Entry         *next_ready = nullptr;
    Control        control;
    Arc<Inbox>     inbox;
    Option<Stored> result;
    _::Failure     error;
  };

  // The inbox reference moved from the driver to the entry. Keep the
  // same combined storage limit for inline jobs.
  static constexpr bool embed_entry =
    sizeof(Entry) <= _::kMaxInlineJoinBytes + sizeof(Arc<Inbox>) &&
    alignof(Entry) <= alignof(std::max_align_t);

  struct InlineEntry {
    alignas(Entry) unsigned char storage[sizeof(Entry)];

    Entry *make(Control control, const Arc<Inbox> &inbox) {
      return ::new (storage) Entry(std::move(control), inbox);
    }
  };

  struct HeapEntry {
    Entry *make(Control control, const Arc<Inbox> &inbox) {
      return _::promise::allocate<Entry>(nullptr, std::move(control), inbox);
    }
  };

  // An entry in the wake block can hold its last strong reference. Move
  // that reference out of the entry before destroying its payload.
  struct EntryAllocator {
    PromiseWaker keep;

    void deallocate(void *ptr, Layout layout) const noexcept {
      if (!embed_entry) _::PromiseNodeAllocator{}.deallocate(ptr, layout);
    }
  };
  using OwnedEntry = Own<Entry, EntryAllocator>;

  static OwnedEntry take_entry(Entry *entry) {
    return OwnedEntry(entry, EntryAllocator{std::move(entry->control.wake)});
  }

  // A circular FIFO transfers a whole batch with one pointer. Every
  // published entry has a non-null next_ready, including the last one.
  struct Completions {
    Entry *tail = nullptr;

    Completions()                               = default;
    Completions(const Completions &)            = delete;
    Completions &operator=(const Completions &) = delete;
    ~Completions() {
      while (tail)
        pop();
    }

    // The receiver normally takes a batch into an empty queue. On close
    // splice the last batch behind any unread results before dropping them.
    void append(Completions &source) {
      if (!source.tail) return;
      if (tail) std::swap(tail->next_ready, source.tail->next_ready);
      tail        = source.tail;
      source.tail = nullptr;
    }

    void push(Entry *entry) {
      entry->next_ready = tail ? tail->next_ready : entry;
      if (tail) tail->next_ready = entry;
      tail = entry;
    }

    OwnedEntry pop() {
      auto *entry = tail->next_ready;
      if (entry == tail)
        tail = nullptr;
      else
        tail->next_ready = entry->next_ready;
      return take_entry(entry);
    }
  };

  struct State;
  struct Next;

  // The set and its waits own the receiver. A late job keeps only the
  // inbox alive. Both control blocks share one allocation.
  struct ReceiverBlock {
    Arc<Inbox> keep;
    void       deallocate(void *, Layout) const noexcept {}
  };
  using Receiver = Arc<State, ReceiverBlock>;
  using WaitSlot = _::JoinWaitSlot<Receiver, Next>;

  struct State {
    explicit State(const Arc<Inbox> &target) : inbox(target) {
      xListInit(&running);
      xListInit(&aborting);
    }

    ~State() {
      // A publisher that loses the race with close destroys its own
      // entry. Never traverse the borrowed lists after closing.
      sys::_::SpinLock lock(inbox->gate);
      // A late publisher can skip the gate. Release the receiver's last
      // reads of the control handle before that publisher destroys it.
      inbox->closed.store(true, std::memory_order_release);
      ready.append(inbox->pending);
    }

    // Both lists borrow entries for cancellation and loop checks.
    // Always acquire the state gate before the inbox gate.
    sys::_::Mutex       gate;
    xList               running;
    Completions         ready;
    size_t              count = 0;
    std::atomic<bool>   occupied{false};
    std::atomic<Next *> consumer{nullptr};
    WaitSlot            slot;
    xList               aborting;
    Arc<Inbox>          inbox;

    Option<Control> next_abort() {
      sys::_::Lock lock(gate);
      while (!xListEmpty(&running)) {
        auto *entry = static_cast<Entry *>(running.next);
        xListDel(entry);
        xListAddTail(&aborting, entry);
        sys::_::SpinLock pending(inbox->gate);
        if (!entry->next_ready) return entry->control;
      }
      return none;
    }
  };

  struct Inbox {
    _::ArcTail::Slot<State, ReceiverBlock> receiver;

    // Keep publication away from the receiver's reference counts and
    // running list without over-aligning the allocation.
    sys::_::SpinMutex gate;
    std::atomic<bool> closed{false};
    Completions       pending;
    PromiseWaker      waiter;
  };

  static Receiver make_state() {
    auto inbox = Arc<Inbox>::make();
    return inbox->receiver.emplace(ReceiverBlock{inbox}, inbox);
  }

  struct Output {
    using ResultSlot = typename std::conditional<embed_entry, InlineEntry, HeapEntry>::type;

    Entry *entry;

    void operator()(Option<Stored> &&result, _::Failure error, bool) {
      auto &inbox = *entry->inbox;
      // Avoid invoking a user move constructor for a receiver already
      // gone. Only the check under the gate decides a race with close.
      if (std::is_trivially_move_constructible<Stored>::value ||
          !inbox.closed.load(std::memory_order_acquire)) {
        XPP_TRY {
          entry->result = std::move(result);
          entry->error  = std::move(error);
        }
        XPP_CATCH(...) {
          entry->error = _::current_failure();
        }
        sys::_::SpinLock lock(inbox.gate);
        if (!inbox.closed.load(std::memory_order_relaxed)) {
          inbox.pending.push(entry);
          auto notify = std::move(inbox.waiter);
          // The consumer can destroy both the entry and inbox after unlock.
          lock.unlock();
          notify.wake();
          return;
        }
      }
      auto discard = take_entry(entry);
    }
  };

  struct Next final : _::PromiseNode<Option<Value>> {
    explicit Next(State *state) noexcept : state(state) {}

    ~Next() override {
      // Only this wait can register itself. The gate protects transitions
      // and the atomic identity lets finished and unpolled waits skip it.
      if (state->consumer.load(std::memory_order_relaxed) != this) return;
      // Releasing a waker can invoke a callback that inspects the set.
      PromiseWaker     old;
      sys::_::Lock     lock(state->gate);
      sys::_::SpinLock pending(state->inbox->gate);
      state->consumer.store(nullptr, std::memory_order_relaxed);
      old = std::move(state->inbox->waiter);
    }

    bool receive(const PromiseContext &cx, sys::_::Lock &lock, PromiseWaker &old) {
      if (state->ready.tail) return true;
      auto            &inbox = *state->inbox;
      sys::_::SpinLock pending(inbox.gate);
      if (!inbox.pending.tail) {
        state->consumer.store(this, std::memory_order_relaxed);
        auto *waker = cx.available_waker();
        if (!waker) {
          // Installing a lazy wake route can allocate or reenter the set.
          // Reserve the consumer, then check the queue again under the gate.
          pending.unlock();
          lock.unlock();
          waker = &cx.waker();
          lock.lock();
          pending.lock();
        }
        if (!inbox.pending.tail) {
          old          = std::move(inbox.waiter);
          inbox.waiter = *waker;
          return false;
        }
      }
      // Publication takes the waiter in the same critical section.
      state->ready.append(inbox.pending);
      return true;
    }

    Option<Option<Value>> poll(const PromiseContext &cx) override {
      OwnedEntry           completed;
      PromiseWaker         old;
      {
        sys::_::Lock lock(state->gate);
        auto        *consumer = state->consumer.load(std::memory_order_relaxed);
        if (consumer && consumer != this)
          XPP_THROW_AS(std::logic_error, "another join_next() is pending");

        if (!state->count) return Option<Value>(none);
        if (!receive(cx, lock, old)) {
          cx.m_loop_pending = true;
          if (cx.m_blocking && !can_progress(state->running) && !can_progress(state->aborting))
            cx.m_undriven = true;
          return none;
        }
        auto *entry = state->ready.tail->next_ready;
        if (!entry->error) Storage::check(entry->control.wake.state()->loop.as_deref());
        state->consumer.store(nullptr, std::memory_order_relaxed);
        xListDel(entry);
        completed = state->ready.pop();
        --state->count;
      }
      if (completed->error) return cx.fail(std::move(completed->error));
      auto value = Storage::take(std::move(completed->result), cx);
      if (cx.failed()) return none;
      return Option<Option<Value>>(std::move(value));
    }

    static bool can_progress(const xList &tasks) {
      xList *item;
      xListForEach(item, &tasks) {
        auto *loop = static_cast<Entry *>(item)->control.wake.state()->loop.as_deref();
        if (!loop || loop->stopping() || !loop->is_owner() || loop->is_current_loop()) return true;
      }
      return false;
    }

    State *state;
  };

public:
  JoinSet() = default;
  explicit JoinSet(Scope scope) : m_scope(std::move(scope)) {}
  JoinSet(JoinSet &&) noexcept = default;
  JoinSet &operator=(JoinSet &&other) noexcept {
    if (this != &other) {
      // An unread value's destructor can reenter the destination. Install
      // the matching scope and receiver before dropping the old entries.
      JoinSet previous(std::move(*this));
      m_state = std::move(other.m_state);
      m_scope = std::move(other.m_scope);
    }
    return *this;
  }

  ~JoinSet() {
    // Discarding an unread value can reenter the set and add a new job.
    while (m_state)
      abort_group(std::move(m_state));
  }

  /// Submit an isolated task to the current runtime, or this standalone loop.
  template <class Func, class... Args> void spawn(Func &&fn, Args &&...args) {
    static_assert(!_::LocalResult<T>::value, "thread-local results require spawn_local");
    auto runtime = _::current_loop()->runtime();
    if (!runtime || !runtime.as_deref()->scheduler)
      return spawn_local(std::forward<Func>(fn), std::forward<Args>(args)...);
    prepare(nullptr, std::forward<Func>(fn), std::forward<Args>(args)...).schedule(runtime.take());
  }

  template <class Func, class... Args> void spawn_local(Func &&fn, Args &&...args) {
    spawn_on(Executor::current(), std::forward<Func>(fn), std::forward<Args>(args)...);
  }

  /// Construct loop-bound operations in fn on the selected executor.
  template <class Func, class... Args>
  void spawn_on(const Executor &executor, Func &&fn, Args &&...args) {
    prepare(&executor.m_loop, std::forward<Func>(fn), std::forward<Args>(args)...)
      .schedule(executor.m_loop);
  }

  /// An isolated task may migrate when submitted to a runtime.
  template <class Func, class... Args>
#if defined(__clang__)
  __attribute__((annotate("xpp::migratable_entry")))
#endif
  void
  spawn_on(const Runtime &runtime, Func &&fn, Args &&...args) {
    static_assert(!_::LocalResult<T>::value, "thread-local results require spawn_local");
    if (!runtime.m_state->scheduler)
      return spawn_on(runtime.executor(), std::forward<Func>(fn), std::forward<Args>(args)...);
    prepare(runtime, std::forward<Func>(fn), std::forward<Args>(args)...).schedule(runtime.m_state);
  }

  /// Some(value) for the next task, None for an empty set. A task error
  /// consumes only that entry. Dropping a pending wait leaves every entry.
  Promise<Option<Value>> join_next() {
    auto *node = WaitSlot::make(state());
    return Promise<Option<Value>>(_::OwnPromiseNode<Option<Value>>(node));
  }

  /// Signal all unfinished tasks. Continue joining to observe their exits.
  void abort_all() const {
    if (m_state) abort_group(m_state);
  }

  /// Count running tasks and completed results that have not been joined.
  size_t size() const {
    if (!m_state) return 0;
    sys::_::Lock lock(m_state->gate);
    return m_state->count;
  }

  bool empty() const {
    return size() == 0;
  }

private:
  using Driver = _::SpawnState<T, Output>;

  // Cancellation can synchronously wake a consumer. Retain the receiver
  // and each control handle across the unlocked notification.
  static void abort_group(Receiver group) {
    while (auto task = group->next_abort())
      task.unwrap().abort();
  }

  // A pinned destination supplies its clock through the loop. For shared
  // work, validate the target runtime's clock before linking a scoped job.
  struct Destination {
    Destination(const _::LoopRef *loop) : loop(loop) {}
    const _::LoopRef *loop;
#if X_SIMULATION
    Destination(const Runtime &runtime) : loop(nullptr), clock(runtime.m_state->clock.handle) {}
    xTestClock clock = xSimClock(xSimCurrent());
#else
    Destination(const Runtime &) : loop(nullptr) {}
#endif
  };

  template <class Func, class... Args>
  typename Driver::Owner prepare(Destination target, Func &&fn, Args &&...args) {
    auto &group      = state();
    auto  options    = m_scope ? m_scope.unwrap().child() : _::TaskOptions{};
#if X_SIMULATION
    options.shared_clock = target.clock;
#endif
    options.isolated = true;
    // Independent roots already isolate failures. Promote them to a task
    // tree on demand, just as spawn() does. Scoped jobs link immediately.
    options.lazy_root = !m_scope;
    auto task =
      Driver::make(target.loop, _::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...),
                   Output{nullptr}, options);
    task->output.entry = task.result_slot().make(Control{task->task, task->waker}, group->inbox);
    sys::_::Lock lock(group->gate);
    xListAddTail(&group->running, task->output.entry);
    ++group->count;
    return task;
  }

  const Receiver &state() {
    if (!m_state) m_state = make_state();
    return m_state;
  }

  Option<Scope> m_scope;
  Receiver      m_state = make_state();
};

} // namespace task

} // namespace xpp

#endif // XPP_TASK_JOIN_SET_H
