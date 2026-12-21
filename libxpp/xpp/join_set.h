/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * join_set.h - Collect independently scheduled tasks in completion order.
 */

#ifndef XPP_JOIN_SET_H
#define XPP_JOIN_SET_H

#include <cstddef>
#include <exception>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <xpp/executor.h>
#include <xpp/loom/mutex.h>
#include <xpp/own.h>

#include <x/base/list.h>

namespace xpp {

/// A single consumer can add tasks and await the next completion. Tasks
/// run on their selected executors. Destroying the set requests abort
/// for all outstanding tasks, without blocking their owner threads.
template <class T> class JoinSet {
  static_assert(!std::is_reference<T>::value, "JoinSet requires owned task results");
  using Value = typename FixVoid<T>::Type;

  struct Entry : xList {
    explicit Entry(const PromiseWaker &waker) : waker(waker) {}
    PromiseWaker       waker;
    Option<Value>      result;
    std::exception_ptr error;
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
    Queue                ready;
    size_t               count    = 0;
    Next                *consumer = nullptr;
    Option<PromiseWaker> waiter;
  };
  using State = loom::Mutex<Entries>;

  // Allocate an entry before submission. Only its producer writes the
  // payload. Publication moves the list node, never the user's value,
  // under the mutex. The group can be dropped while a producer runs.
  struct Output {
    ArcWeak<State> state;
    Entry         *entry;

    void operator()(Option<Value> &&result, std::exception_ptr error) {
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
      auto entries = state->lock();
      if (entries->consumer == this) {
        entries->consumer = nullptr;
        entries->waiter   = none;
      }
    }

    Option<Option<Value>> poll(const PromiseContext &cx) override {
      OwnedEntry completed;
      {
        auto entries = state->lock();
        if (entries->consumer && entries->consumer != this)
          throw std::logic_error("another join_next() is pending");

        if (xListEmpty(&entries->ready)) {
          if (!entries->count) return Option<Value>(none);
          entries->waiter   = cx.waker();
          entries->consumer = this;
          // As with race(), any one drivable child is sufficient.
          cx.m_loop_pending = true;
          if (cx.m_blocking && !can_progress(*entries)) cx.m_undriven = true;
          return none;
        }
        entries->consumer = nullptr;
        entries->waiter   = none;
        completed         = entries->ready.pop();
        --entries->count;
      }
      if (completed->error) std::rethrow_exception(completed->error);
      return std::move(completed->result);
    }

    static bool can_progress(const Entries &entries) {
      xList *item;
      xListForEach(item, &entries.running) {
        auto *loop = static_cast<Entry *>(item)->waker.state()->loop.as_deref();
        if (!loop->is_owner() || loop->is_current_loop()) return true;
      }
      return false;
    }

    Arc<State> state;
  };

public:
  JoinSet()                    = default;
  JoinSet(JoinSet &&) noexcept = default;
  JoinSet &operator=(JoinSet &&other) noexcept {
    if (this != &other) {
      abort_all();
      m_state = std::move(other.m_state);
    }
    return *this;
  }

  ~JoinSet() {
    abort_all();
  }

  /// Submit a callable on the current loop. Return T or Promise<T>.
  template <class Func> void spawn(Func &&fn) {
    spawn_on(Executor::current(), std::forward<Func>(fn));
  }

  /// Construct loop-bound operations in fn on the selected executor.
  template <class Func> void spawn_on(const Executor &executor, Func &&fn) {
    using Driver      = _::SpawnState<T, Output>;
    auto       &group = state();
    Own<Driver> task(new Driver(executor.m_loop, xpp::lazy(std::forward<Func>(fn)),
                                Output{Arc<State>::downgrade(group), nullptr}));
    OwnedEntry  entry(_::promise::allocate<Entry>(nullptr, task->waker));
    {
      auto entries       = group->lock();
      task->output.entry = entry.release();
      xListAddTail(&entries->running, task->output.entry);
      ++entries->count;
    }
    task.release()->schedule(executor.m_loop);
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
    auto   entries = m_state->lock();
    xList *item;
    xListForEach(item, &entries->running) {
      static_cast<Entry *>(item)->waker.abort_task();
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
  const Arc<State> &state() {
    if (!m_state) m_state = Arc<State>::make();
    return m_state;
  }

  Arc<State> m_state = Arc<State>::make();
};

} // namespace xpp

#endif // XPP_JOIN_SET_H
