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
#include <xpp/promise/adapter/core.h>
#include <xpp/promise/allocator.h>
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

// Bound the storage retained by a stale waker or an uncollected result.
constexpr size_t kMaxInlineJoinBytes = 192;

// JoinHandle and JoinSet each have one active consumer. Issuing a promise
// only reserves storage. Concurrent unpolled waits get their own slot.
// Keep the owner alive through destruction and the allocator's header lookup.
template <class Ref, class Node> struct JoinWaitSlot : PromiseNodeHeader::SharedStorage {
  Option<Ref>         owner;
  promise::Slot<Node> node;

  static void reuse(SharedStorage *storage) noexcept {
    auto keep = static_cast<JoinWaitSlot *>(storage)->owner.take();
    keep->occupied.store(false, std::memory_order_release);
  }

  static void destroy(SharedStorage *storage) noexcept {
    delete static_cast<JoinWaitSlot *>(storage);
  }

  static Node *make(Option<Ref> result) {
    auto *state  = result.as_deref();
    auto *waiter = &state->slot;
    // Pair with reuse() before overwriting the previous wait's storage.
    if (state->occupied.exchange(true, std::memory_order_acquire)) {
      waiter          = new_object<JoinWaitSlot>();
      waiter->release = &JoinWaitSlot::destroy;
    } else {
      waiter->release = &JoinWaitSlot::reuse;
    }
    waiter->owner = std::move(result);
    return waiter->node.emplace(waiter, state);
  }
};

template <class T> struct JoinState {
  using WaitSlot = JoinWaitSlot<JoinRef<T>, JoinWait<T>>;

  // First poll and publication modify the same byte. Either the publisher
  // sees Busy and checks the waker, or the consumer acquires Ready directly.
  enum : unsigned char {
    Busy  = 1,
    Ready = 2,
    Taken = 4
  };

  explicit JoinState(const Option<LoopRef> &owner) : loop(owner) {}

  ~JoinState() {
    if (report_unobserved) LoopDispatch::log_exception("task", exception);
  }

  bool ready() const {
    return (flags.load(std::memory_order_acquire) & Ready) != 0;
  }

  bool reserve() {
    auto previous = flags.fetch_or(Busy, std::memory_order_acquire);
    if (previous & (Busy | Taken))
      XPP_THROW_AS(std::logic_error,
                   previous & Taken ? "task result already consumed" : "another join is pending");
    return (previous & Ready) != 0;
  }

  void publish() {
    if (flags.fetch_or(Ready, std::memory_order_acq_rel) & Busy) waker.wake();
  }

  Failure                                 exception;
  Option<typename TaskStorage<T>::Stored> value;
  AtomicPromiseWaker                      waker;
  std::atomic<unsigned char>              flags{0};
  bool                                    report_unobserved = false;
  std::atomic<bool>                       occupied{false};
  Option<LoopRef>                         loop;
  WaitSlot slot;

  static Promise<T> wait(Option<JoinRef<T>> result) {
    return Promise<T>(OwnPromiseNode<T>(WaitSlot::make(std::move(result))));
  }
};

template <class T, bool Embed> struct JoinSlot {
  JoinRef<T> make_result(const WakeRef &owner) {
    return JoinRef<T>::make(owner->loop);
  }
};

template <class T> struct JoinSlot<T, true> {
  ArcTail::Slot<JoinState<T>, JoinAllocator> result;

  JoinRef<T> make_result(const WakeRef &owner) {
    return result.emplace(JoinAllocator{WeakWakeRef(owner)}, owner->loop);
  }
};

template <class T> struct JoinOutput {
  static constexpr bool embed_result =
    std::is_same<JoinAlloc<T>, JoinAllocator>::value &&
    sizeof(ArcInner<JoinState<T>, JoinAllocator>) <= kMaxInlineJoinBytes;
  using ResultSlot = JoinSlot<T, embed_result>;

  WeakJoinRef<T> destination;

  void operator()(Option<typename TaskStorage<T>::Stored> &&result, Failure error, bool secondary) {
    auto  owner = destination.upgrade();
    auto *state = owner.as_deref();
    if (!state) {
      if (secondary) LoopDispatch::log_exception("task", error);
      return;
    }
    // The driver publishes once, even if moving the result fails. Unlike
    // a shared resolver, it never races a second writer for this slot.
    XPP_DEBUG_ASSERT(!state->ready(), "task result published twice");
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
    // Clear the registration before releasing Busy. Keep Ready even if
    // the task finishes while this wait is being dropped.
    m_state->waker.take_waker();
    m_state->flags.fetch_and(State::Ready, std::memory_order_release);
  }

  Option<typename Storage::Value> poll(const PromiseContext &cx) override {
    const bool ready = m_active ? m_state->ready() : m_state->reserve();
    m_active         = true;
    // A rejected consumer must not claim the value. A terminal failure
    // carries no local value and can be delivered after the loop has gone.
    if (LocalResult<T>::value && (!ready || !m_state->exception))
      Storage::check(m_state->loop.as_deref());
    if (!ready && !ready_after_register(*m_state, cx)) {
      auto *owner = m_state->loop.as_deref();
      if (owner && !owner->stopping()) cx.pending_on(*owner);
      return none;
    }
    // A move or a failure handler can throw or reenter the handle.
    m_active = false;
    m_state->flags.store(State::Ready | State::Taken, std::memory_order_release);
    if (m_state->exception) {
      m_state->report_unobserved = false;
      return cx.fail(std::move(m_state->exception));
    }
    auto value = std::move(m_state->value);
    return Storage::take(std::move(value), cx);
  }

private:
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
  JoinHandle(JoinHandle &&) noexcept = default;
  JoinHandle &operator=(JoinHandle &&other) noexcept {
    if (this != &other) {
      JoinHandle previous(std::move(*this));
      m_result = std::move(other.m_result);
      m_task   = std::move(other.m_task);
      m_local  = std::move(other.m_local);
    }
    return *this;
  }
  ~JoinHandle() {
    detach();
  }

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
    // A result destructor can inspect the handle. Relinquish the result
    // and both control paths before releasing the last reference.
    auto previous = std::move(m_result);
    m_task = none;
    m_local.reset();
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
  JoinHandle(_::JoinRef<T> result, Option<_::TaskRef> task, PromiseWaker wake)
      : m_result(std::move(result)), m_task(std::move(task)) {
    if (!m_task) m_local = std::move(wake);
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
