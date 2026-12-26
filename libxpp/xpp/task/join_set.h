/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * join_set.h - Collect independently scheduled tasks in completion order.
 */

#ifndef XPP_TASK_JOIN_SET_H
#define XPP_TASK_JOIN_SET_H

#include <cstddef>
#include <exception>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/promise/error.h>
#include <xpp/runtime/core.h>
#include <xpp/runtime/executor.h>
#include <xpp/sys/mutex.h>
#include <xpp/task/scope.h>

#include <x/base/list.h>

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

  struct Entry : xList {
    explicit Entry(const _::TaskRef &task) : task(task) {}
    _::TaskRef         task;
    Option<Stored>     result;
    _::Failure         error;
  };

  using OwnedEntry = Own<Entry, _::PromiseNodeAllocator>;

  // Use the same aligned storage as promise nodes. In C++11 a container
  // allocator using plain operator new can misalign an over-aligned T.
  struct Queue : xList {
    Queue() {
      xListInit(this);
    }
    ~Queue() {
      while (!xListEmpty(this))
        pop();
    }
    OwnedEntry pop() {
      auto *entry = static_cast<Entry *>(next);
      xListDel(entry);
      return OwnedEntry(entry);
    }
  };

  struct Next;
  struct Entries {
    Queue                running;
    Queue                aborting;
    Queue                ready;
    size_t               count    = 0;
    Next                *consumer = nullptr;
    Option<PromiseWaker> waiter;
  };
  using State = sys::Mutex<Entries>;

  // Allocate an entry before submission. Only its producer writes the
  // payload. Publication moves the list node, never the user's value,
  // under the mutex. The group can be dropped while a producer runs.
  struct Output {
    ArcWeak<State> state;
    Entry         *entry;

    void operator()(Option<Stored> &&result, _::Failure error, bool) {
      auto  owner = state.upgrade();
      auto *group = owner.as_deref();
      if (!group || !entry) return;
      entry->result = std::move(result);
      entry->error  = std::move(error);
      Option<PromiseWaker> wake;
      {
        auto entries = group->lock();
        xListDel(entry);
        xListAddTail(&entries->ready, entry);
        entry = nullptr;
        wake  = std::move(entries->waiter);
      }
      if (wake) wake.unwrap().wake();
    }
  };

  struct Next final : _::PromiseNode<Option<Value>> {
    explicit Next(const Arc<State> &state) : state(state) {}

    ~Next() {
      Option<PromiseWaker> old;
      auto                 entries = state->lock();
      if (entries->consumer == this) {
        entries->consumer = nullptr;
        old               = std::move(entries->waiter);
      }
    }

    Option<Option<Value>> poll(const PromiseContext &cx) override {
      OwnedEntry           completed;
      Option<PromiseWaker> old;
      {
        auto entries = state->lock();
        if (entries->consumer && entries->consumer != this)
          XPP_THROW_AS(std::logic_error, "another join_next() is pending");

        if (xListEmpty(&entries->ready)) {
          if (!entries->count) return Option<Value>(none);
          const auto &wake  = cx.waker();
          old               = std::move(entries->waiter);
          entries->waiter   = wake;
          entries->consumer = this;
          // As with race(), any one drivable child is sufficient.
          cx.m_loop_pending = true;
          if (cx.m_blocking && !can_progress(entries->running) && !can_progress(entries->aborting))
            cx.m_undriven = true;
          return none;
        }
        auto *entry = static_cast<Entry *>(entries->ready.next);
        if (!entry->error) Storage::check(entry->task->waker().state()->loop.as_deref());
        entries->consumer = nullptr;
        old               = std::move(entries->waiter);
        completed         = entries->ready.pop();
        --entries->count;
      }
      if (completed->error) return cx.fail(std::move(completed->error));
      auto value = Storage::take(std::move(completed->result), cx);
      if (cx.failed()) return none;
      return Option<Option<Value>>(std::move(value));
    }

    static bool can_progress(const Queue &tasks) {
      xList *item;
      xListForEach(item, &tasks) {
        auto *loop = static_cast<Entry *>(item)->task->waker().state()->loop.as_deref();
        if (!loop || loop->stopping() || !loop->is_owner() || loop->is_current_loop()) return true;
      }
      return false;
    }

    Arc<State> state;
  };

public:
  JoinSet() = default;
  explicit JoinSet(Scope scope) : m_scope(std::move(scope)) {}
  JoinSet(JoinSet &&) noexcept = default;
  JoinSet &operator=(JoinSet &&other) noexcept {
    if (this != &other) {
      abort_all();
      m_state = std::move(other.m_state);
      m_scope = std::move(other.m_scope);
    }
    return *this;
  }

  ~JoinSet() {
    abort_all();
  }

  /// Submit an isolated task to the current runtime, or this standalone loop.
  template <class Func, class... Args> void spawn(Func &&fn, Args &&...args) {
    static_assert(!_::LocalResult<T>::value, "thread-local results require spawn_local");
    auto runtime = _::current_loop()->runtime();
    if (!runtime || !runtime.as_deref()->scheduler)
      return spawn_local(std::forward<Func>(fn), std::forward<Args>(args)...);
    prepare(nullptr, std::forward<Func>(fn), std::forward<Args>(args)...)
      ->schedule_shared(runtime.take());
  }

  template <class Func, class... Args> void spawn_local(Func &&fn, Args &&...args) {
    spawn_on(Executor::current(), std::forward<Func>(fn), std::forward<Args>(args)...);
  }

  /// Construct loop-bound operations in fn on the selected executor.
  template <class Func, class... Args>
  void spawn_on(const Executor &executor, Func &&fn, Args &&...args) {
    prepare(&executor.m_loop, std::forward<Func>(fn), std::forward<Args>(args)...)
      ->schedule(executor.m_loop);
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
    prepare(nullptr, std::forward<Func>(fn), std::forward<Args>(args)...)
      ->schedule_shared(runtime.m_state);
  }

  /// Some(value) for the next task, None for an empty set. A task error
  /// consumes only that entry. Dropping a pending wait leaves every entry.
  Promise<Option<Value>> join_next() {
    auto *node = _::promise::allocate<Next>(nullptr, state());
    return Promise<Option<Value>>(_::OwnPromiseNode<Option<Value>>(node));
  }

  /// Signal all unfinished tasks. Continue joining to observe their exits.
  void abort_all() const {
    if (!m_state) return;
    // A cancellation may synchronously wake a consumer. Publish the list
    // change first and retain the task across the unlocked notification.
    auto group = m_state;
    for (;;) {
      Option<_::TaskRef> task;
      {
        auto entries = group->lock();
        if (xListEmpty(&entries->running)) return;
        auto entry = entries->running.pop();
        task       = entry->task;
        xListAddTail(&entries->aborting, entry.release());
      }
      task.as_deref()->request_abort();
    }
  }

  /// Count running tasks and completed results that have not been joined.
  size_t size() const {
    if (!m_state) return 0;
    return m_state->lock()->count;
  }

  bool empty() const {
    return size() == 0;
  }

private:
  using Driver = _::SpawnState<T, Output>;

  template <class Func, class... Args>
  Driver *prepare(const _::LoopRef *loop, Func &&fn, Args &&...args) {
    auto &group      = state();
    auto  options    = m_scope ? m_scope.unwrap().child() : _::TaskOptions{};
    options.isolated = true;
    auto task =
      Driver::make(loop, _::defer_task(std::forward<Func>(fn), std::forward<Args>(args)...),
                   Output{Arc<State>::downgrade(group), nullptr}, options);
    OwnedEntry entry(_::promise::allocate<Entry>(nullptr, task->task.as_deref()->ref()));
    auto       entries = group->lock();
    task->output.entry = entry.release();
    xListAddTail(&entries->running, task->output.entry);
    ++entries->count;
    return task.release();
  }

  const Arc<State> &state() {
    if (!m_state) m_state = Arc<State>::make();
    return m_state;
  }

  Option<Scope> m_scope;
  Arc<State>    m_state = Arc<State>::make();
};

} // namespace task

} // namespace xpp

#endif // XPP_TASK_JOIN_SET_H
