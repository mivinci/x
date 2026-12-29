/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * owner.h - Use a loop-bound QUIC handle from tasks that change workers.
 *
 * The loop that created a C handle makes every protocol call on it. An
 * operation polled on that loop calls libx directly. Polled anywhere else,
 * it registers itself under the state's gate and queues the entry embedded
 * in the state. The loop then performs the call on its behalf. Requests
 * live inside pending promises and one entry covers any number of them.
 *
 * The loop never touches memory borrowed from the caller. A continuation
 * can release its captures before the operation it waited for, so such a
 * buffer is only safe inside a poll. Bytes cross threads in owned blocks.
 */

#ifndef XPP_QUIC_OWNER_H
#define XPP_QUIC_OWNER_H

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise/context.h>
#include <xpp/scheduler.h>
#include <xpp/sys/internal.h>
#include <xpp/task/state.h>

#include <x/base/list.h>
#include <x/quic/quic.h>

namespace xpp {
namespace quic {
namespace _ {

using sys::_::Lock;

// Wakers can run foreign code. Never fire or drop one under a gate.
inline void notify(Option<PromiseWaker> waker) noexcept {
  if (!waker) return;
  XPP_TRY {
    waker.unwrap().wake();
  }
  XPP_CATCH(...) {
    xpp::_::LoopDispatch::callback_failed();
  }
}

// An operation owns its direction from the first pending poll through
// completion or cancellation. A remote one asks the loop to do the work.
// A local one is only woken, and its next poll does the work itself.
struct WaitSlot {
  void check(const void *request) const {
    if (active && active != request)
      XPP_THROW_AS(std::logic_error, "another QUIC operation is pending");
  }

  Option<PromiseWaker> detach(const void *request) noexcept {
    if (active != request) return none;
    active = nullptr;
    remote = false;
    return waker.take();
  }

  void                *active = nullptr;
  bool                 remote = false;
  Option<PromiseWaker> waker;
};

// One of any number of concurrent operations, linked while it waits.
struct Request : xList {
  Request()                           = default;
  Request(const Request &)            = delete;
  Request &operator=(const Request &) = delete;

  Option<PromiseWaker> unlink() noexcept {
    if (linked) xListDel(this);
    linked = false;
    remote = false;
    return waker.take();
  }

  bool                 linked = false;
  bool                 remote = false;
  bool                 done   = false;
  xErrno               status = xErrno_Ok;
  Option<PromiseWaker> waker;
};

// Copies of outgoing bytes on their way to the loop, for all streams of a
// connection. They are released or handed to C the next time it runs.
struct Staging {
  explicit Staging(size_t limit) : limit(limit) {}

  size_t reserve(size_t want) {
    size_t current = used.load(std::memory_order_relaxed);
    size_t count;
    do {
      count = std::min(want, limit - current);
      if (!count) return 0;
    } while (!used.compare_exchange_weak(current, current + count, std::memory_order_relaxed));
    return count;
  }
  void release(size_t count) {
    used.fetch_sub(count, std::memory_order_relaxed);
  }

  const size_t        limit;
  std::atomic<size_t> used{0};
};

// Bind the loop for C calls made while its owner is running another one.
class Binding {
public:
  explicit Binding(xEventLoop loop) : m_entered(loop != xEventLoopCurrent()) {
    if (m_entered) xEventLoopEnter(loop);
  }
  ~Binding() {
    if (m_entered) xEventLoopLeave();
  }
  Binding(const Binding &)            = delete;
  Binding &operator=(const Binding &) = delete;

private:
  bool m_entered;
};

// Self supplies these hooks. All of them run on the owner's thread.
//   observe(raw, fn, arg), destroy(raw)  the matching C functions
//   opened()          take the first snapshot, before the state is shared
//   commands(lock)    run what other threads have posted
//   serve(lock, ev)   commands, requests and wakes. May release the lock
//   finished()        C has already reported the end of this handle
//   abandon()         drop items nobody claimed, without the gate
template <class Self, class H>
class Resident : protected xpp::_::ReadyTask, protected xpp::_::LoopTask {
public:
  using Handle = H;

  Resident() : owner(xpp::_::LoopState::get(xEventLoopCurrent())), loop(xEventLoopCurrent()) {
    dispatch = &on_ready;
    cancel   = &on_cancel;
  }
  Resident(const Resident &)            = delete;
  Resident &operator=(const Resident &) = delete;

  bool here() const {
    return owner->is_current_loop();
  }

  // A caller blocking the owner's thread on another loop would wait for
  // itself. Report the wrong binding, as for any loop-bound operation.
  bool reach(const PromiseContext &cx) const {
    if (!owner->is_owner() || owner->stopping() || here()) return true;
    return cx.require_loop(loop);
  }

  // Hold the gate for everything below, up to private.
  bool dead() const {
    return m_stopped || !handle;
  }

  void post() {
    if (m_queued || !m_alive) return;
    m_queued = m_alive;
    // A stopping loop settles every registered request in on_cancel.
    if (!owner->enqueue(this)) m_queued = none;
  }

  Option<PromiseWaker> park(WaitSlot &slot, void *request, PromiseWaker waker, bool remote) {
    if (remote && !slot.remote) post();
    slot.active   = request;
    slot.remote   = remote;
    auto replaced = slot.waker.take();
    slot.waker    = std::move(waker);
    return replaced;
  }

  Option<PromiseWaker> park(xList &list, Request &request, PromiseWaker waker, bool remote) {
    if (remote && !request.remote) post();
    if (!request.linked) xListAddTail(&list, &request);
    request.linked = true;
    request.remote = remote;
    auto replaced  = request.waker.take();
    request.waker  = std::move(waker);
    return replaced;
  }

  // Requests can be cancelled while the gate is open. They unlink
  // themselves, so take one at a time and never keep an iterator.
  static void wake_all(Lock &lock, xList &settled) {
    while (!xListEmpty(&settled)) {
      auto waker = static_cast<Request *>(settled.next)->unlink();
      lock.unlock();
      notify(std::move(waker));
      lock.lock();
    }
  }

  void attach(const Arc<Self> &self, H raw) {
    handle  = raw;
    m_alive = self;
    owner->track(this);
    m_tracked = true;
    Self::observe(raw, &on_event, &self_ref());
    self_ref().opened();
  }

  // The last handle and operation are gone. Another thread leaves the
  // rest to the loop, and its task joins once the C handle is released.
  void retire() noexcept {
    if (owner->is_owner()) {
      Lock lock(gate);
      if (!handle) return;
      // Destruction, like a posted command, can run from a nested loop.
      Binding binding(loop);
      self_ref().commands(lock);
      lock.unlock();
      release();
      return;
    }
    Lock lock(gate);
    if (!handle) return;
    m_retired = true;
    m_cleanup.begin();
    post();
  }

  const xpp::_::LoopRef owner;
  const xEventLoop      loop;
  sys::_::Mutex         gate;
  H                     handle = nullptr;

private:
  Self &self_ref() {
    return *static_cast<Self *>(this);
  }

  void release() noexcept {
    Option<Arc<Self>> keep;
    H                 raw;
    {
      Lock lock(gate);
      if (!handle) return;
      self_ref().snapshot();
      raw    = handle;
      handle = nullptr;
      keep   = std::move(m_alive);
      if (m_tracked) xListDel(static_cast<xpp::_::LoopTask *>(this));
      m_tracked = false;
    }
    Self::destroy(raw);
    self_ref().abandon();
    m_cleanup.finish();
  }

  static void on_ready(xpp::_::ReadyTask *entry, bool closing) {
    auto             &self = *static_cast<Resident *>(entry);
    Option<Arc<Self>> keep;
    bool              retired;
    {
      Lock lock(self.gate);
      keep    = std::move(self.m_queued);
      retired = self.m_retired;
      if (self.handle && !closing) self.self_ref().serve(lock, 0);
    }
    if (retired) self.release();
  }

  static void on_event(void *arg, unsigned events) {
    Resident         &self = *static_cast<Self *>(arg);
    Option<Arc<Self>> keep;
    bool              ended;
    {
      Lock lock(self.gate);
      keep  = self.m_alive;
      ended = self.m_stopped && (events & xQuicEvent_Closed);
      self.self_ref().serve(lock, events);
    }
    if (ended) self.release();
  }

  // The loop is being destroyed. Settle every waiter now. A live endpoint
  // cancels its sessions right after this and reports Closed, which is the
  // last chance to release them on this thread. Others must go at once.
  static void on_cancel(xpp::_::LoopTask *entry) {
    auto             &self = *static_cast<Resident *>(entry);
    Option<Arc<Self>> keep;
    bool              ended;
    {
      Lock lock(self.gate);
      keep = self.m_alive;
      xListDel(entry);
      self.m_tracked = false;
      self.m_stopped = true;
      ended          = self.self_ref().finished();
      self.self_ref().serve(lock, ~0u);
    }
    if (ended) self.release();
  }

  bool                m_tracked = false;
  bool                m_stopped = false;
  bool                m_retired = false;
  Option<Arc<Self>>   m_alive;  // while the C handle exists
  Option<Arc<Self>>   m_queued; // while the entry is in the loop's queue
  xpp::_::TaskCleanup m_cleanup;
};

/// Shared by a handle and its operations. Any thread may drop the last one.
template <class State> struct Lease {
  explicit Lease(Arc<State> state) : state(std::move(state)) {}
  ~Lease() {
    state->retire();
  }
  Lease(const Lease &)            = delete;
  Lease &operator=(const Lease &) = delete;

  Arc<State> state;
};

template <class State> using Ref = Arc<Lease<State>>;

// Take over a C handle on its loop, including when allocation fails.
template <class State, class... Args>
Ref<State> adopt(typename State::Handle raw, const Args &...args) {
  bool owned = false;
  XPP_TRY {
    auto ref = Ref<State>::make(Arc<State>::make(args...));
    owned    = true;
    ref->state->attach(ref->state, raw);
    return ref;
  }
  XPP_CATCH(...) {
    if (!owned) State::destroy(raw);
    XPP_RETHROW();
  }
}

// Try under the gate, then park. Creating a waker can run foreign code, so
// it happens in between. Only another thread can miss a change meanwhile.
template <class State, class Try, class Park>
bool settle(State &state, const PromiseContext &cx, Try attempt, Park park) {
  const bool here = state.here();
  {
    Lock lock(state.gate);
    if (attempt(here)) return true;
  }
  auto                 waker = cx.waker();
  Option<PromiseWaker> replaced;
  Lock                 lock(state.gate);
  if (!here && attempt(false)) return true;
  replaced = park(std::move(waker), !here);
  return false;
}

} // namespace _
} // namespace quic
} // namespace xpp

#endif // XPP_QUIC_OWNER_H
