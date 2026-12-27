/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * join.h - A single task result with independently cancellable waits.
 */

#ifndef XPP_TASK_JOIN_H
#define XPP_TASK_JOIN_H

#include <atomic>
#include <cstddef>
#include <type_traits>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/panic.h>
#include <xpp/promise/error.h>
#include <xpp/promise/waker.h>
#include <xpp/scheduler.h>
#include <xpp/task/result.h>

namespace xpp {
namespace _ {

// Arc calls deallocate only after the result, its waits and its last weak
// reference are gone. Reuse raw memory on that worker without tying the
// result's lifetime to a worker, the task body or a possibly stale waker.
struct JoinAllocator {
  // An embedded result has its own reference counts. The allocator releases
  // the surrounding storage after the last weak result reference is gone.
  WeakWakeRef block;

  Result<Span<uint8_t>, AllocError> allocate(Layout layout) const {
    return PoolWorker::allocate(layout);
  }

  void deallocate(void *ptr, Layout layout) const noexcept {
    if (block != WeakWakeRef()) return;
    PoolWorker::deallocate(ptr, layout);
  }
};

template <class T> struct JoinState;
// Keep Arc's padded allocation path for over-aligned values in C++11.
template <class T>
using JoinAlloc =
  typename std::conditional<(alignof(typename TaskStorage<T>::Stored) > alignof(std::max_align_t)),
                            GlobalAllocator, JoinAllocator>::type;
template <class T> using JoinRef     = Arc<JoinState<T>, JoinAlloc<T>>;
template <class T> using WeakJoinRef = ArcWeak<JoinState<T>, JoinAlloc<T>>;

template <class T> struct JoinState : ResolveState<typename TaskStorage<T>::Stored> {
  enum Access : unsigned char {
    Free,
    Busy,
    Taken
  };

  explicit JoinState(const LoopRef *owner) {
    if (owner) loop = *owner;
  }

  bool ready() const {
    return this->state.load(std::memory_order_acquire) == this->Ready;
  }

  Option<LoopRef>     loop;
  std::atomic<Access> access{Free};
  std::atomic<bool>   occupied{false};

  // The wait can be the last owner. Keep the reference outside the node
  // until its destructor and the allocator's header lookup have finished.
  struct WaitSlot : PromiseNodeHeader::SharedStorage {
    Option<JoinRef<T>>         owner;
    promise::Slot<JoinWait<T>> node;

    static void reuse(SharedStorage *storage) noexcept {
      auto keep = static_cast<WaitSlot *>(storage)->owner.take();
      keep->occupied.store(false, std::memory_order_release);
    }

    static void destroy(SharedStorage *storage) noexcept {
      delete static_cast<WaitSlot *>(storage);
    }
  } slot;

  static Promise<T> wait(Option<JoinRef<T>> result) {
    // Issuing a wait only claims storage. The first poll reserves the result.
    auto *state  = result.as_deref();
    auto *waiter = &state->slot;
    // Pair with reuse() before overwriting the previous wait's storage.
    if (state->occupied.exchange(true, std::memory_order_acquire)) {
      waiter          = new_object<WaitSlot>();
      waiter->release = &WaitSlot::destroy;
    } else {
      waiter->release = &WaitSlot::reuse;
    }
    waiter->owner = std::move(result);
    return Promise<T>(OwnPromiseNode<T>(waiter->node.emplace(waiter, state)));
  }
};

template <class T, bool Embed> struct JoinSlot {
  JoinRef<T> make_result(const LoopRef *loop, const WakeRef &) {
    return JoinRef<T>::make(loop);
  }
};

template <class T> struct JoinSlot<T, true> {
  ArcTail::Slot<JoinState<T>, JoinAllocator> result;

  JoinRef<T> make_result(const LoopRef *loop, const WakeRef &owner) {
    return result.emplace(JoinAllocator{WeakWakeRef(owner)}, loop);
  }
};

template <class T> struct JoinOutput {
  WeakJoinRef<T> destination;

  void operator()(Option<typename TaskStorage<T>::Stored> &&result, Failure error, bool secondary) {
    auto  owner = destination.upgrade();
    auto *state = owner.as_deref();
    if (!state) {
      if (secondary) LoopDispatch::log_exception("task", error);
      return;
    }
    if (!state->claim()) return;
    XPP_TRY {
      state->value             = std::move(result);
      state->exception         = std::move(error);
      state->report_unobserved = secondary;
    }
    XPP_CATCH(...) {
      state->exception = current_failure();
    }
    state->publish();
  }
};

template <class T> class JoinWait : public PromiseNode<T> {
  using State   = JoinState<T>;
  using Storage = TaskStorage<T>;

public:
  explicit JoinWait(State *state) noexcept : m_state(state) {}

  ~JoinWait() override {
    if (!m_active) return;
    // A new waiter may register as soon as it sees Free.
    m_state->waker.take_waker();
    m_state->access.store(State::Free, std::memory_order_release);
  }

  Option<typename Storage::Value> poll(const PromiseContext &cx) override {
    if (!m_active) {
      auto expected = State::Free;
      if (!m_state->access.compare_exchange_strong(expected, State::Busy,
                                                   std::memory_order_acquire))
        XPP_THROW_AS(std::logic_error, expected == State::Busy ? "another join is pending"
                                                               : "task result already consumed");
      m_active = true;
    }
    // A rejected consumer must not claim the value. A terminal failure
    // carries no local value and can be delivered after the loop has gone.
    if (LocalResult<T>::value && (!m_state->ready() || !m_state->exception))
      Storage::check(m_state->loop.as_deref());
    XPP_TRY {
      auto value = poll_state<typename Storage::Stored>(*m_state, cx);
      if (cx.failed()) {
        consume();
        return none;
      }
      if (!value) {
        auto *owner = m_state->loop.as_deref();
        if (owner && !owner->stopping()) cx.pending_on(*owner);
        return none;
      }
      consume();
      return Storage::take(std::move(value), cx);
    }
    XPP_CATCH(...) {
      consume();
      XPP_RETHROW();
    }
  }

private:
  void consume() {
    m_active = false;
    m_state->access.store(State::Taken, std::memory_order_release);
  }

  State *m_state;
  bool   m_active = false;
};

template <class T, bool Timed> class ScopeNode;

} // namespace _

namespace task {

/// A move-only task handle. Dropping it releases the result and control
/// rights. The task keeps its original runtime or scope membership.
template <class T> class JoinHandle {
public:
  JoinHandle(JoinHandle &&) noexcept            = default;
  JoinHandle &operator=(JoinHandle &&) noexcept = default;

  /// Only polling a wait reserves the result. Cancelling a pending wait
  /// releases that reservation. A value or failure can be taken once.
  Promise<T> join() const {
    if (!m_result) XPP_THROW_AS(std::logic_error, "join on empty task handle");
    return _::JoinState<T>::wait(m_result);
  }

  bool is_finished() const {
    return !m_result || m_result.as_deref()->ready();
  }

  void detach() noexcept {
    m_task = none;
    m_local.reset();
    m_result = none;
  }

  void cancel() const {
    if (m_task) m_task.as_deref()->request_cancel();
    if (m_local) _::TaskState::request_local(m_local, false);
  }

  void abort() const {
    if (m_task) m_task.as_deref()->request_abort();
    if (m_local) _::TaskState::request_local(m_local, true);
  }

private:
  JoinHandle(_::JoinRef<T> result, const Option<_::TaskRef> &task, const PromiseWaker &wake)
      : m_result(std::move(result)), m_task(task) {
    if (!task) m_local = wake;
  }

  Option<_::JoinRef<T>>      m_result;
  mutable Option<_::TaskRef> m_task;
  PromiseWaker               m_local;

  template <class U, class Output> friend struct _::SpawnState;
  template <class U, bool Timed> friend class _::ScopeNode;
};

#if XPP_HAS_COROUTINES
template <class T> PromiseAwaiter<T> operator co_await(const JoinHandle<T> &job) {
  return PromiseAwaiter<T>(job.join());
}
#endif

} // namespace task

} // namespace xpp

#endif // XPP_TASK_JOIN_H
