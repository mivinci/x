/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * state.h - Task ownership, cancellation and completion barriers.
 */

#ifndef XPP_TASK_STATE_H
#define XPP_TASK_STATE_H

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise/error.h>
#include <xpp/promise/waker.h>
#include <xpp/scheduler.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sys/internal.h>
#include <xpp/task/local.h>
#include <xpp/vec.h>

#include <x/base/event.h>
#include <x/base/scheduler.h>
#include <x/base/task.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

namespace xpp {
namespace _ {

using TaskRef = Arc<TaskState>;

// A handler runs on its caller's task. Track only the children it adds
// during its polls, so abandoning one branch cannot stop a sibling's work.
// A scoped task keeps its normal parent and cleanup barrier.
class TaskPollScope {
public:
  using Children = Vec<ArcWeak<TaskState>>;

  TaskPollScope(uint64_t deadline, Children &children)
      : m_outer(top()), m_depth(xEventLoopRunDepth()), m_deadline(deadline), m_children(children) {
    top() = this;
  }
  ~TaskPollScope() {
    top() = m_outer;
  }
  TaskPollScope(const TaskPollScope &)            = delete;
  TaskPollScope &operator=(const TaskPollScope &) = delete;

  static uint64_t deadline_ns();
  static void     abort(Children &children);

private:
  friend class TaskState;

  static TaskPollScope *&top() {
    static thread_local TaskPollScope *binding = nullptr;
    return binding;
  }
  static TaskPollScope *current() {
    auto *scope = top();
    return scope && scope->m_depth == xEventLoopRunDepth() ? scope : nullptr;
  }

  void track(const TaskRef &task) {
    for (auto *scope = this; scope && scope->m_depth == m_depth; scope = scope->m_outer) {
      auto &list = scope->m_children;
      if (!list.empty() && list.len() == list.capacity())
        list.retain([](const ArcWeak<TaskState> &child) { return !child.is_expired(); });
      list.push(ArcWeak<TaskState>(task));
    }
  }

  TaskPollScope *m_outer;
  unsigned       m_depth;
  uint64_t       m_deadline;
  Children      &m_children;
};

// All branches in one tree must compare time in the same clock domain.
// Timer callbacks are hints. Every decision also reads the clock under
// the tree lock, including the last cleanup and failure publication.
struct TaskTree {
  using StartTimer = decltype(&xTimerStartManagedAt);

  TaskTree(xTestClock handle, StartTimer start) : clock(handle), start_timer(start) {}
  sys::_::Mutex    gate;
  const TimerClock clock;
  const StartTimer start_timer;
};

struct TaskOptions {
#if X_SIMULATION
  // Lazy roots are promoted on their running worker. Eager submissions
  // override this with the target clock before crossing a runtime boundary.
  xTestClock shared_clock = xSimClock(xSimCurrent());
#else
  xTestClock shared_clock = nullptr;
#endif
  TaskTree::StartTimer start_timer = &xTimerStartManagedAt;
  TaskState           *parent      = nullptr;
  bool                 lazy_root   = false;
  bool                 isolated    = false;
  bool                 scope       = false;
  bool                 service     = false;
  uint64_t             timeout_ms  = UINT64_MAX;
  uint64_t             grace_ms    = 0;
};

inline uint64_t deadline_after(uint64_t now, uint64_t ms) {
  return ms > (UINT64_MAX - now) / 1000000 ? UINT64_MAX : now + ms * 1000000;
}

// The runtime gate serializes cancellation registration with shutdown.
// Take it before the tree lock and release both before invoking a waker,
// destructor or result sink. The entry can outlive its native runnable.
struct RuntimeEntry : xList {
  Option<RuntimeRef>   pool;
  TaskState           *task = nullptr;
  const PromiseWaker  *wake = nullptr;

  bool admit(const RuntimeRef *runtime, TaskState *state, const PromiseWaker &waker,
             bool hold_worker);
  void track_root(const RuntimeState *runtime, const PromiseWaker &waker);

  void retire() {
    if (!pool) return;
    sys::_::Lock lock(pool.as_deref()->gate);
    if (wake) xListDel(this);
  }
};

#if XPP_FIBER
struct FiberEntry : xList {
  WakeRef        *wake;
  bool            linked = false;
};
#endif

class TaskState : public xList {
  enum Request {
    None,
    Cancel,
    Abort
  };

  // Reserve notices without allocating on cancellation. While a notice
  // is linked it holds its own reference. Upgrades reuse that notice.
  struct Notices {
    TaskState *head = nullptr;

    void push(TaskState *task) {
      if (task->m_notice) return;
      task->m_notice = task->m_self.upgrade();
      task->m_next   = head;
      head           = task;
    }

    void send() {
      while (head) {
        auto        *task = head;
        sys::_::Lock lock(task->m_tree->gate);
        auto         keep = task->m_notice.take();
        head              = task->m_next;
        auto request      = task->m_request;
        auto signal       = task->m_cancel;
        lock.unlock();
#if XPP_FIBER
        if (request == Abort) task->abort_fibers();
#endif
        task->m_waker.stop_task(request == Abort);
        if (signal) signal.unwrap().cancel();
      }
    }
  };

  static Arc<TaskTree> tree_for(const PromiseWaker &waker, const TaskOptions &options) {
    auto *loop  = waker.state()->loop.as_deref();
    auto  clock = loop ? loop->clock.handle : options.shared_clock;
    if (!options.parent) return Arc<TaskTree>::make(clock, options.start_timer);
    const auto &tree = options.parent->m_tree;
    if (tree->clock.handle != clock)
      XPP_THROW_AS(std::logic_error, "scoped tasks must share their parent's timer clock");
    return tree;
  }

public:
  TaskState(const PromiseWaker &waker, const TaskOptions &options)
      : m_waker(waker), m_tree(tree_for(waker, options)),
        m_boundary(!options.parent || options.scope || options.isolated),
        m_service(options.service), m_grace(options.grace_ms) {
    xListInit(&m_children);
#if XPP_FIBER
    xListInit(&m_fibers);
#endif
    if (auto *parent = options.parent) {
      m_parent         = parent->ref();
      m_deadline       = parent->m_deadline;
      m_deadline_owner = parent->m_deadline_owner;
      m_scope          = parent->m_scope;
      m_poll_deadline  = parent->m_poll_deadline;
    }
    if (options.scope || !options.parent) m_scope = this;
    if (options.scope && options.timeout_ms != UINT64_MAX) {
      uint64_t deadline = deadline_after(m_tree->clock.now(), options.timeout_ms);
      if (!m_deadline_owner || deadline < m_deadline) {
        m_deadline       = deadline;
        m_deadline_owner = this;
      }
    }
  }

  static TaskRef create(const PromiseWaker &waker, const TaskOptions &options, void *driver,
                        void (*publish)(void *, Failure)) {
    auto task       = TaskRef::make(waker, options);
    task->m_self    = ArcWeak<TaskState>(task);
    task->m_driver  = driver;
    task->m_publish = publish;
    if (options.parent || options.scope) {
      if (auto *scope = TaskPollScope::current()) {
        task->m_poll_deadline = std::min(task->m_poll_deadline, scope->m_deadline);
        // A nested scope already owns its cancellation and grace period.
        if (!options.scope) scope->track(task);
      }
    }
    return task;
  }

  TaskRef ref() const {
    return m_self.upgrade().take();
  }

  TaskState *scope() const {
    return m_scope;
  }

  // A caller's budget is visible to downstream calls. Only the owning
  // task scope can expire the tree or start its cleanup grace period.
  uint64_t deadline_ns() const noexcept {
    return std::min(m_deadline, m_poll_deadline);
  }

  bool in_scope(const ArcWeak<TaskState> &group) const {
    return m_scope->m_self == group;
  }

  bool migratable() const {
    return !m_waker.state()->loop;
  }

  bool is_cancelled() const {
    return m_waker.state()->stop_requested.load(std::memory_order_acquire);
  }

  // A cancellation check never allocates. Only a task that actually
  // sleeps on cancellation needs its own waiter list.
  Promise<void> cancelled() {
    sys::_::Lock lock(m_tree->gate);
    if (m_request != None) {
      lock.unlock();
      return xpp::resolve();
    }
    if (!m_cancel) m_cancel = sync::CancellationToken();
    auto token = m_cancel.unwrap();
    lock.unlock();
    return token.cancelled();
  }

  const PromiseWaker &waker() const {
    return m_waker;
  }

  static TaskState *scope_owner(const PromiseWaker &wake) {
    if (auto *root = TaskContext::local_root())
      return root->wake_state() == wake.state() ? TaskContext::task() : nullptr;
    auto *current = TaskContext::current_task();
    // A dispatched HTTP handler is a child of the connection's request
    // task. Only members of that very scope may obtain its capability.
    if (!current || current->m_scope->m_waker.state() != wake.state()) return nullptr;
    return current->m_scope;
  }

  bool secondary_failure() const {
    return m_secondary_failure;
  }

  // The driver keeps the root alive until unlink. A request arriving
  // before promotion is picked up by link_local().
  static void request_local(const PromiseWaker &wake, bool abort) {
    auto               *state = wake.state();
    sys::_::SpinLock    lock(state->root_gate);
    if (state->local_root) {
      auto task = state->local_root->ref();
      lock.unlock();
      task->request(abort ? Abort : Cancel);
      return;
    }
    state->stop_requested.store(true, std::memory_order_release);
    if (abort) state->local_abort = true;
    lock.unlock();
    wake.stop_task(abort);
  }

  void link_local() {
    auto               *state = m_waker.state();
    sys::_::SpinLock    lock(state->root_gate);
    state->local_root = this;
    bool stop         = state->stop_requested.load(std::memory_order_relaxed);
    bool abort        = state->local_abort;
    lock.unlock();
    if (stop) request(abort ? Abort : Cancel);
  }

  void unlink_local() {
    auto               *state = m_waker.state();
    sys::_::SpinLock    lock(state->root_gate);
    state->local_root = nullptr;
  }

  void request_abort() {
    request(Abort);
  }
  void request_cancel() {
    request(Cancel);
  }

  // Dropping a running scope ends the wait. Its parent still owns the
  // scope through teardown, including any asynchronous cleanup period.
  void abandon_scope() {
    Notices  notices;
    uint64_t due = 0;
    {
      sys::_::Lock lock(m_tree->gate);
      if (!m_settled && m_request != Abort) due = stop_group_locked(m_tree->clock.now(), notices);
    }
    notices.send();
    if (due) arm(due);
  }

  bool may_poll() {
    if (m_deadline_owner && m_tree->clock.now() >= m_deadline) {
      m_deadline_owner->expire(false);
      // A grace period lets an already-running task clean up. A factory
      // that never started has nothing to unwind.
      if (!m_polled) return false;
    }
    m_polled = true;
    return !m_waker.state()->aborted.load(std::memory_order_acquire);
  }

  // Stop accepting children before destroying the body. A genuine fault
  // reaches the nearest boundary immediately, even for an unobserved join.
  void closing(Failure error, bool aborted) {
    Notices         notices;
    Option<TaskRef> timer;
    uint64_t        due       = 0;
    bool            cancelled = aborted;
    bool            log_now   = false;
    if (error && is_cancelled_join(error)) cancelled = true;
    {
      sys::_::Lock lock(m_tree->gate);
      m_accepting = false;
      m_error     = error;
      if (cancelled) {
        m_cancelled = true;
        mark_locked(Abort, notices);
      } else if (error) {
        TaskState *group = this;
        while (!group->m_boundary)
          group = group->m_parent.as_deref();
        if (!group->m_failure && !group->m_expired) {
          uint64_t now = m_tree->clock.now();
          if (group->m_deadline_owner == group && now >= group->m_deadline) {
            group->m_expired = true;
          } else {
            group->m_failure = error;
          }
          due = group->stop_group_locked(group->m_expired ? group->m_deadline : now, notices);
          if (due) timer = group->ref();
        }
        // Joining a failed child forwards its original failure. Only a
        // distinct sibling failure needs separate observation or logging.
        if (error != group->m_failure) {
          log_now             = group == this;
          m_secondary_failure = !log_now;
        }
      }
    }
    notices.send();
    if (timer) timer.as_deref()->arm(due);
    if (log_now) LoopDispatch::log_exception("task", error);
  }

  void body_done(void (*discard_result)(void *)) {
    m_discard_result = discard_result;
    settle(ref(), true);
  }

  void add_cleanup() {
    sys::_::Lock lock(m_tree->gate);
    XPP_ASSERT(!m_settled, "cleanup after task completion");
    ++m_cleanup;
  }

  void cleanup_done() {
    auto keep = ref();
    {
      sys::_::Lock lock(m_tree->gate);
      XPP_ASSERT(m_cleanup, "unbalanced task cleanup");
      --m_cleanup;
    }
    settle(std::move(keep));
  }

#if XPP_FIBER
  // A fiber is an independently parked stack on this task's loop.
  // Its closure has to be destroyed before the task can publish a join.
  bool track_fiber(FiberEntry &entry, WakeRef &wake) {
    sys::_::Lock lock(m_tree->gate);
    if (!m_accepting) return false;
    m_had_fibers = true;
    ++m_active_fibers;
    entry.wake   = &wake;
    entry.linked = true;
    xListAddHead(&m_fibers, &entry);
    return true;
  }

  // Called after closing admission. A fiber can be unwinding on another
  // worker and still borrow the factory which returned its promise.
  bool defer_body_drop(void (*drop)(void *), RuntimeState *shared) {
    if (!m_had_fibers) return false;
    sys::_::Lock lock(m_tree->gate);
    if (!m_active_fibers) return false;
    // The scheduler can finish this runnable as soon as we return. Take
    // the worker use before the last fiber can pick up the drop callback.
    if (shared) shared->worker_uses.fetch_add(1, std::memory_order_relaxed);
    m_drop_body = drop;
    return true;
  }

  void release_fiber(FiberEntry &entry) {
    sys::_::Lock lock(m_tree->gate);
    if (entry.linked) xListDel(&entry);
    if (--m_active_fibers || !m_drop_body) return;
    auto drop = m_drop_body;
    lock.unlock();
    drop(m_driver);
  }
#endif

private:
#if XPP_FIBER
  void abort_fibers() {
    sys::_::Lock lock(m_tree->gate);
    while (!xListEmpty(&m_fibers)) {
      auto *entry = static_cast<FiberEntry *>(m_fibers.next);
      xListDel(entry);
      entry->linked = false;
      PromiseWaker wake(*entry->wake);
      lock.unlock();
      wake.abort_task();
      lock.lock();
    }
  }
#endif
  friend struct RuntimeEntry;

  bool link_parent() {
    if (auto *parent = m_parent.as_deref()) {
      sys::_::Lock lock(m_tree->gate);
      if (!parent->m_accepting) return false;
      if (m_service) {
        parent->m_services_pending = true;
        xListAddHead(&parent->m_children, this);
      } else {
        xListAddTail(&parent->m_children, this);
      }
    }
    return true;
  }

  void request(Request level) {
    Notices notices;
    {
      sys::_::Lock lock(m_tree->gate);
      mark_locked(level, notices);
    }
    notices.send();
  }

  // Iterative preorder, with parent links providing the return path.
  // A marked node has already closed admission for its entire subtree.
  void mark_locked(Request level, Notices &notices) {
    TaskState *current = this;
    for (;;) {
      if (!current->m_settled && current->m_request < level) {
        current->m_request = level;
        current->m_waker.state()->stop_requested.store(true, std::memory_order_release);
        current->m_accepting = false;
        if (level == Abort && (current->m_waker.state()->blocking || current->m_body_done ||
                               current->m_drop_body || !xListEmpty(&current->m_children)))
          current->m_cancelled = true;
        notices.push(current);
        if (!xListEmpty(&current->m_children)) {
          current = static_cast<TaskState *>(current->m_children.next);
          continue;
        }
      }
      while (current != this && current->next == &current->m_parent.as_deref()->m_children)
        current = current->m_parent.as_deref();
      if (current == this) break;
      current = static_cast<TaskState *>(current->next);
    }
  }

  uint64_t stop_group_locked(uint64_t when, Notices &notices) {
    uint64_t due = deadline_after(when, m_grace);
    if (due < m_abort_at) m_abort_at = due;
    bool now = !m_grace || m_tree->clock.now() >= m_abort_at;
    mark_locked(now ? Abort : Cancel, notices);
    return now ? 0 : m_abort_at;
  }

  // The parent has closed admission and only direct service branches remain.
  // Cancel each whole branch, including work started by the service itself.
  void mark_services_locked(Request level, Notices &notices) {
    for (auto *it = m_children.next; it != &m_children; it = it->next)
      static_cast<TaskState *>(it)->mark_locked(level, notices);
  }

  void expire_services(uint64_t deadline = 0) {
    Notices      notices;
    sys::_::Lock lock(m_tree->gate);
    m_service_timer = nullptr;
    if (m_settled || m_request == Abort) return;
    if (deadline && m_tree->clock.now() < deadline) {
      lock.unlock();
      return arm(deadline, true);
    }
    mark_services_locked(Abort, notices);
    lock.unlock();
    notices.send();
  }

  void expire(bool fired) {
    Notices  notices;
    uint64_t due = 0;
    {
      sys::_::Lock lock(m_tree->gate);
      if (fired) m_timer = nullptr;
      if (m_settled || m_request == Abort) return;
      uint64_t now = m_tree->clock.now();
      if (m_deadline_owner == this && !m_expired && !m_failure && now >= m_deadline) {
        m_expired = true;
        due       = stop_group_locked(m_deadline, notices);
      } else if (now >= m_abort_at) {
        mark_locked(Abort, notices);
      } else if (fired) {
        due = (m_failure || m_expired) ? m_abort_at : std::min(m_abort_at, m_deadline);
      }
    }
    notices.send();
    if (due) arm(due);
  }

  // A scope owns its timer on the loop it was started on. A child may
  // report failure on another worker, so changing the timer is a loop job.
  struct Alarm : ReadyTask {
    Alarm(TaskRef task, uint64_t deadline, bool services)
        : task(std::move(task)), deadline(deadline), services(services) {
      dispatch = &start;
    }
    static void start(ReadyTask *entry, bool closing) {
      Own<Alarm> alarm(static_cast<Alarm *>(entry));
      auto      &task = *alarm->task;
      if (closing) {
        if (alarm->services)
          task.expire_services();
        else
          task.request_abort();
        return;
      }
      sys::_::Lock lock(task.m_tree->gate);
      if (task.m_settled || task.m_request == Abort) return;
      // Posted timer updates can arrive out of order. A late update
      // cannot extend a shorter grace period already selected by a peer.
      uint64_t due   = std::min(alarm->deadline, task.m_abort_at);
      xTimer   timer = task.m_tree->start_timer(&fire, alarm.get(), &cancel, due);
      if (!timer) {
        lock.unlock();
        if (alarm->services)
          task.expire_services();
        else
          task.alarm_failed();
        return;
      }
      auto &slot = alarm->services ? task.m_service_timer : task.m_timer;
      alarm.release();
      xTimer old = slot;
      slot       = timer;
      lock.unlock();
      if (old) xTimerStop(old);
    }
    static void fire(void *arg) {
      Own<Alarm> alarm(static_cast<Alarm *>(arg));
      if (alarm->services)
        alarm->task->expire_services(alarm->deadline);
      else
        alarm->task->expire(true);
    }
    static void cancel(void *arg) {
      delete static_cast<Alarm *>(arg);
    }
    TaskRef  task;
    uint64_t deadline;
    bool     services;
  };

  void alarm_failed() {
    Notices notices;
    auto    failure = async_failure(AsyncError::OutOfMemory);
    {
      sys::_::Lock lock(m_tree->gate);
      if (m_settled || m_request == Abort) return;
      if (!m_failure && !m_expired) m_failure = std::move(failure);
      mark_locked(Abort, notices);
    }
    notices.send();
  }

  void arm(uint64_t due, bool services = false) {
    // A migrating parent borrows the pinned scope's reactor. Take a strong
    // reference before the last service can unlink this parent from the tree.
    Option<LoopRef> scope_loop;
    auto           *owner = m_waker.state()->loop.as_deref();
    if (services) {
      sys::_::Lock lock(m_tree->gate);
      if (m_settled || m_request == Abort) return;
      scope_loop = m_scope->m_waker.state()->loop;
      owner      = scope_loop.as_deref();
    }
    if (!owner && services) return expire_services();
    XPP_ASSERT(owner, "a scope timer needs an owning loop");
    auto *alarm = new (std::nothrow) Alarm(ref(), due, services);
    if (!alarm) {
      if (services)
        expire_services();
      else
        alarm_failed();
    } else if (owner->is_current_loop()) {
      Alarm::start(alarm, false);
    } else if (!owner->enqueue(alarm)) {
      Alarm::start(alarm, true);
    }
  }

  // Delivery can release the last child of a completed parent. Collapse
  // that chain iteratively and never invoke user code under the tree lock.
  static void settle(TaskRef current, bool finish_body = false) {
    for (;;) {
      auto        &task = *current;
      sys::_::Lock lock(task.m_tree->gate);
      if (finish_body) {
        task.m_body_done = true;
        finish_body      = false;
      }
      if (task.m_settled || !task.m_body_done) return;
      if (!xListEmpty(&task.m_children)) {
        // Ordinary children go at the tail, services at the head. The last
        // ordinary subtree to leave starts one grace period for all services.
        if (!task.m_services_pending || task.m_request == Abort ||
            !static_cast<TaskState *>(task.m_children.prev)->m_service)
          return;
        task.m_services_pending = false;
        auto    grace           = task.m_scope->m_grace;
        auto    due             = grace ? deadline_after(task.m_tree->clock.now(), grace) : 0;
        Notices notices;
        task.mark_services_locked(grace ? Cancel : Abort, notices);
        lock.unlock();
        notices.send();
        if (due) task.arm(due, true);
        return;
      }
      if (task.m_cleanup) return;
      if (!task.m_failure && task.m_deadline_owner == &task &&
          task.m_tree->clock.now() >= task.m_deadline)
        task.m_expired = true;
      // A child fault, deadline or abort can supersede a successful body.
      // Its undeliverable value may itself own a remote registration. Keep
      // a ticket while dropping it, then include any resulting cleanup.
      if (task.m_discard_result && (task.m_failure || task.m_expired || task.m_cancelled)) {
        auto discard          = task.m_discard_result;
        task.m_discard_result = nullptr;
        ++task.m_cleanup;
        lock.unlock();
        discard(task.m_driver);
        lock.lock();
        --task.m_cleanup;
        continue;
      }
      task.m_settled = true;
      auto error     = task.m_failure ? task.m_failure : task.m_error;
      bool expired   = task.m_expired;
      bool cancelled = task.m_cancelled;
      auto timer     = task.m_timer;
      auto services  = task.m_service_timer;
      lock.unlock();
      if (timer) xTimerStop(timer);
      if (services) xTimerStop(services);
      if (expired)
        error = scope_expired();
      else if (!error && cancelled)
        error = cancelled_join();
      task.m_publish(task.m_driver, std::move(error));
      // Only the thread that set m_settled can unlink this task.
      if (!task.m_parent) return;
      lock.lock();
      xListDel(&task);
      auto parent = task.m_parent.take();
      lock.unlock();
      current = std::move(parent);
    }
  }

  ArcWeak<TaskState>              m_self;
  PromiseWaker                    m_waker;
  Option<sync::CancellationToken> m_cancel;
  Arc<TaskTree>                   m_tree;
  Option<TaskRef>                 m_parent;
  xList                           m_children;
#if XPP_FIBER
  xList  m_fibers;
  size_t m_active_fibers = 0;
  bool   m_had_fibers    = false;
#endif
  void (*m_drop_body)(void *)                   = nullptr;
  void *m_driver                                = nullptr;
  void (*m_publish)(void *, Failure)            = nullptr;
  void (*m_discard_result)(void *)              = nullptr;

  bool m_boundary;
  bool m_service;
  bool m_services_pending  = false;
  bool m_accepting         = true;
  bool m_body_done         = false;
  bool m_settled           = false;
  bool m_cancelled         = false;
  bool m_secondary_failure = false;
  // Ancestors remain linked until this task has stopped polling.
  TaskState         *m_scope          = nullptr;
  TaskState         *m_deadline_owner = nullptr;
  bool               m_polled         = false;
  bool               m_expired        = false;
  Request            m_request        = None;
  size_t             m_cleanup        = 0;
  TaskState         *m_next           = nullptr;
  Option<TaskRef>    m_notice;
  Failure            m_error;
  Failure            m_failure;

  uint64_t m_grace;
  uint64_t m_deadline      = UINT64_MAX;
  uint64_t m_poll_deadline = UINT64_MAX;
  uint64_t m_abort_at      = UINT64_MAX;
  xTimer   m_timer         = nullptr;
  xTimer   m_service_timer = nullptr;
};

inline uint64_t TaskPollScope::deadline_ns() {
  auto *scope = current();
  if (scope) return scope->m_deadline;
  auto *task = TaskContext::current_task();
  return task ? task->deadline_ns() : UINT64_MAX;
}

inline void TaskPollScope::abort(Children &children) {
  auto owned = std::move(children);
  for (auto &weak : owned) {
    auto task = weak.upgrade();
    if (task) task.as_deref()->request_abort();
  }
}

inline bool RuntimeEntry::admit(const RuntimeRef *runtime, TaskState *state,
                                const PromiseWaker &waker, bool hold_worker) {
  {
    auto        *target = runtime ? runtime->get() : nullptr;
    sys::_::Lock lock;
    if (target) {
      lock = sys::_::Lock(target->gate);
      if (target->closed.load(std::memory_order_acquire)) return false;
    }
    if (state && !state->link_parent()) return false;
    if (target) {
      pool = *runtime;
      task = state;
      wake = &waker;
      if (hold_worker) target->worker_uses.fetch_add(1, std::memory_order_relaxed);
      xListAddTail(&target->tasks, this);
    }
  }
  if (state && state->m_deadline_owner == state) state->arm(state->m_deadline);
  return true;
}

// An independent shared root observes cooperative shutdown directly and
// libx aborts its runnable on forced stop. Only a cancellation tree or a
// cleanup outliving that runnable needs a separate C++ cancellation entry.
inline void RuntimeEntry::track_root(const RuntimeState *runtime, const PromiseWaker &waker) {
  if (!runtime || pool) return;
  // The submitting caller or the worker owns the runtime through finish.
  // Hold our own reference only when cancellation can outlast that call.
  pool = runtime->self.upgrade();
  XPP_ASSERT(pool, "shared task lost its runtime during promotion");
  auto        *target = pool.as_deref();
  sys::_::Lock lock(target->gate);
  bool         stopping = target->closed.load(std::memory_order_acquire);
  bool         force    = stopping && target->aborting.load(std::memory_order_acquire);
  if (!force) {
    wake = &waker;
    xListAddTail(stopping ? &target->cancelling : &target->tasks, this);
  }
  lock.unlock();
  if (stopping) TaskState::request_local(waker, force);
}

// Arm on each loop so a long poll on one worker cannot prevent the other
// workers from aborting on time. An alarm can only shorten the grace period.
// The loop retains its RuntimeState through its last timer dispatch.
struct ShutdownAlarm : ReadyTask {
  explicit ShutdownAlarm(RuntimeState *pool) : pool(pool) {
    dispatch = [](ReadyTask *entry, bool closing) {
      Own<ShutdownAlarm> alarm(static_cast<ShutdownAlarm *>(entry));
      if (!closing) check(alarm->pool);
    };
  }

  static void check(void *arg) {
    auto        *pool = static_cast<RuntimeState *>(arg);
    sys::_::Lock lock(pool->gate);
    if (pool->aborting) return;
    auto due = pool->abort_at;
    lock.unlock();
    if (pool->clock.now() < due && xTimerStartManagedAt(&check, pool, nullptr, due)) return;
    pool->request_stop();
  }

  RuntimeState *pool;
};

inline void RuntimeState::request_stop(uint64_t grace_ms) {
  const bool   force = grace_ms == 0;
  const auto   due   = force ? 0 : deadline_after(clock.now(), grace_ms);
  sys::_::Lock lock(gate);
  if (aborting) return;
  const bool first = !closed.exchange(true, std::memory_order_acq_rel);
  if (force) {
    aborting = true;
  } else {
    if (!first && due >= abort_at) return;
    abort_at = due;
    lock.unlock();
    for (const auto &worker : workers) {
      auto loop = worker.upgrade();
      if (!loop) continue;
      auto *alarm = new (std::nothrow) ShutdownAlarm(this);
      if (!alarm) {
        request_stop();
        break;
      }
      if (!loop.as_deref()->enqueue(alarm)) delete alarm;
    }
    if (!first) return;
    lock.lock();
  }

  // A cooperative stop retains every entry for possible escalation.
  // Retiring an entry unlinks it from whichever list owns it. Release the
  // gate before sending notices and dropping the last task reference.
  while (force || !aborting) {
    xList *list = force && xListEmpty(&tasks) ? &cancelling : &tasks;
    if (xListEmpty(list)) break;
    auto *entry = static_cast<RuntimeEntry *>(list->next);
    xListDel(entry);
    const auto *root = entry->wake;
    if (force)
      entry->wake = nullptr;
    else
      xListAddTail(&cancelling, entry);
    if (!entry->task) {
      auto wake = *root;
      lock.unlock();
      TaskState::request_local(wake, force);
    } else {
      auto task = entry->task->ref();
      lock.unlock();
      if (force)
        task->request_abort();
      else
        task->request_cancel();
    }
    lock.lock();
  }
  lock.unlock();
  if (force) xSchedulerStop(scheduler);
  if (!first) return;
  if (auto group = blocking_group.load(std::memory_order_acquire)) xTaskGroupStop(group);
  if (!scheduler) return release_worker_use();
  // Each attached worker owns a RuntimeRef until it leaves its loop. The
  // callback can run inline, including when a worker initiates shutdown.
  auto rc = xSchedulerClose(
    scheduler, [](void *arg) { static_cast<RuntimeState *>(arg)->release_worker_use(); }, this);
  XPP_ASSERT(rc == xErrno_Ok, "runtime scheduler already closed");
}

// A cleanup posted to an owning reactor must acknowledge completion before
// join can publish. Capture the ticket before publishing the cleanup job.
class TaskCleanup {
public:
  TaskCleanup()                               = default;
  TaskCleanup(const TaskCleanup &)            = delete;
  TaskCleanup &operator=(const TaskCleanup &) = delete;
  // A worker can keep the acknowledgement on its stack while returning
  // the object that carried the ticket to a concurrent pool.
  TaskCleanup(TaskCleanup &&other) noexcept
      : m_task(std::move(other.m_task)), m_root(other.m_root) {
    other.m_root = nullptr;
  }
  ~TaskCleanup() {
    finish();
  }

  void begin() noexcept {
    if (m_task || m_root) return;
    m_root = TaskContext::local_root();
    if (m_root) {
      m_root->retain();
      return;
    }
    auto *current = TaskContext::task();
    if (!current) return;
    current->add_cleanup();
    m_task = current->ref();
  }

  void finish() {
    if (m_root) {
      auto *root = m_root;
      m_root     = nullptr;
      return root->release();
    }
    if (m_task) m_task.take()->cleanup_done();
  }

private:
  Option<TaskRef> m_task;
  LocalRoot      *m_root = nullptr;
};

} // namespace _

namespace task {

inline bool is_cancelled() {
  if (auto *root = _::TaskContext::local_root())
    return root->wake_state()->stop_requested.load(std::memory_order_acquire) ||
           (root->runtime && root->runtime->closed.load(std::memory_order_acquire));
  auto *current = _::TaskContext::task();
  return current && current->is_cancelled();
}

/// Wait for the current task's cooperative stop signal.
inline Promise<void> cancelled() {
  auto *current = _::TaskContext::task();
  if (!current) XPP_THROW_AS(std::logic_error, "task::cancelled requires a running task");
  return current->cancelled();
}

} // namespace task
} // namespace xpp

#endif // XPP_TASK_STATE_H
