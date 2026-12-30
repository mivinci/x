/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_OPERATION_H
#define XPP_SQL_OPERATION_H

#include <atomic>
#include <cstdint>
#include <utility>

#include <xpp/arc.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/promise/adapter/core.h>
#include <xpp/promise/adapter/timer.h>
#include <xpp/promise/allocator.h>
#include <xpp/scheduler.h>
#include <xpp/sql/encode.h>
#include <xpp/sql/error.h>
#include <xpp/sql/state.h>
#include <xpp/task/state.h>
#include <xpp/task/work_pool.h>

#include <x/base/event.h>
#include <x/base/list.h>
#include <x/base/task.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif
#include <x/sql/driver.h>

namespace xpp {
namespace sql {
namespace _ {

inline Result<void> check_loop() {
  if (!xEventLoopCurrent())
    return err(Error(ErrorKind::InvalidArgument, "SQL requires an event loop"));
#if X_SIMULATION
  if (xSimCurrent()) return err(Error(ErrorKind::Unsupported, "native SQL in simulation"));
#endif
  return ok;
}

inline uint64_t now_ns() {
  return xTestClockNowNs(xEventLoopTestClock(xEventLoopCurrent()));
}

/// A native step can outlive its consumer. Keep all of its borrowed storage
/// and the connection permit until the last worker or fd registration retires.
struct Running {
  Running(LeaseRef lease, Own<Session> session, xSqlOp op, Statement statement, uint64_t ms)
      : lease(std::move(lease)), session(std::move(session)) {
    Session    &s            = *this->session;
    const auto &pool         = *this->lease->pool;
    s.statement              = std::move(statement);
    s.request.op             = op;
    s.request.url            = op == xSqlOp_Connect ? pool.url.c_str() : nullptr;
    s.request.sql            = s.statement.text();
    s.request.params         = s.statement.params();
    s.request.count          = s.statement.count();
    s.request.cache_capacity = pool.limits.cache;
    s.request.max_row_bytes  = pool.limits.row_bytes;
    s.request.timeout_ms     = ms;
    s.request.io_timeout_ms  = pool.limits.query_ms;
    s.request.prefetch_rows  = pool.limits.prefetch;
  }

  ~Running() {
    if (!session) return;
    // No terminal reply. The native session may still have results or a
    // transaction. Never deliver this handle to another command.
    session->dirty = true;
    if (session->request.op == xSqlOp_Connect) session->broken = true;
    lease->restore({}, false);
    PoolState::release(lease->pool, std::move(session));
  }

  void abandon() {
    cancelled.store(true, std::memory_order_release);
    auto &s = *session;
    s.cleanup.begin();
    if (s.request.op != xSqlOp_Connect && s.driver->interrupt) s.driver->interrupt(s.handle);
  }

  xSqlStep step() {
    auto &s = *session;
    s.reply = {};
    if (cancelled.load(std::memory_order_acquire)) {
      s.reply.error.kind = xSqlError_Cancelled;
      return xSqlStep_Error;
    }
    const auto *request = first ? &s.request : nullptr;
    first               = false;
    return s.driver->step(&s.handle, request, &s.reply);
  }

  Result<void> finish(xSqlStep step, bool transactional) {
    auto      &s           = *session;
    const bool transaction = s.reply.in_transaction;
    s.broken               = !s.reply.reusable || !s.handle;
    s.dirty                = transaction;
    const bool expected =
      s.request.op == xSqlOp_Begin || (s.request.op == xSqlOp_Query && transactional);
    Result<void> outcome = ok;
    if (step == xSqlStep_Error)
      outcome = err(Error(s.reply.error));
    else if (s.broken || expected != transaction)
      outcome = err(Error(ErrorKind::Protocol, "unexpected SQL transaction state"));

    s.statement = Statement();
    s.request   = {};
    if (s.broken || expected != transaction) {
      lease->restore({}, false);
      PoolState::release(lease->pool, std::move(session));
    } else {
      lease->restore(std::move(session), transaction);
    }
    return outcome;
  }

  LeaseRef          lease;
  Own<Session>      session;
  std::atomic<bool> cancelled{false};
  bool              first = true;
};

using RunRef = Arc<Running, xpp::_::SignalAllocator>;

// Use the same cancellable work ticket as WorkPool. Move the worker's
// reference onto the stack so it retires before the result is published.
struct BlockingStep {
  RunRef   run;
  xSqlStep operator()() {
    auto active = std::move(run);
    return active->step();
  }

  static Promise<xSqlStep> submit(const RunRef &run) {
    return xpp::adapt<xSqlStep, xpp::_::WorkPoolAdapter<xSqlStep, BlockingStep>>(
      run->lease->pool->workers, BlockingStep{run});
  }
};

// libpq can change sockets during startup. Retain the session until the
// owning loop has removed both registrations. Read, write and expiry
// share a single wake slot and the same absolute command deadline.
class Readiness final : public xpp::_::LoopTask, public xpp::_::ReadyTask {
public:
  using Ref = Arc<Readiness, xpp::_::SignalAllocator>;
  enum class Outcome {
    Ready,
    Failed,
    Expired,
    Cancelled
  };

  explicit Readiness(const RunRef &run)
      : m_owner(xpp::_::LoopState::get(xEventLoopCurrent())), m_run(run), m_signal(m_owner) {
    cancel   = [](LoopTask *task) { static_cast<Readiness *>(task)->finish(Outcome::Cancelled); };
    dispatch = [](xpp::_::ReadyTask *entry, bool) {
      auto *self = static_cast<Readiness *>(entry);
      auto  keep = self->m_queued.take();
      self->finish(Outcome::Cancelled);
    };
  }

  static Ref start(const RunRef &run, uint64_t deadline) {
    auto  watch           = Ref::make(run);
    auto &reply           = run->session->reply;
    watch->m_registration = watch;
    watch->m_owner->track(watch.get());
    watch->m_source =
      xEventAdd(reply.fd, reply.events | xEvent_LevelTriggered, &notify, watch.get());
    if (watch->m_source)
      watch->m_alarm = xTimerStartManagedAt(&expire, watch.get(), nullptr, deadline);
    if (!watch->m_alarm) watch->finish(Outcome::Failed);
    return watch;
  }

  Option<Outcome> poll(const PromiseContext &cx) {
    return m_signal.poll(cx);
  }

  static void stop(const Ref &self) {
    if (self->m_signal.state.ready()) return;
    self->m_signal.state.waker.take_waker();
    if (self->m_owner->is_current_loop()) return self->finish(Outcome::Cancelled);
    self->m_queued = self;
    if (!self->m_owner->enqueue(self.get())) self->m_queued = none;
  }

private:
  static void notify(int, xEventMask, void *arg) {
    XPP_TRY {
      static_cast<Readiness *>(arg)->finish(Outcome::Ready);
    }
    XPP_CATCH(...) {
      xpp::_::LoopDispatch::callback_failed();
    }
  }

  static void expire(void *arg) {
    auto *self    = static_cast<Readiness *>(arg);
    self->m_alarm = nullptr;
    XPP_TRY {
      self->finish(Outcome::Expired);
    }
    XPP_CATCH(...) {
      xpp::_::LoopDispatch::callback_failed();
    }
  }

  void finish(Outcome outcome) {
    // Only the owner loop publishes a result. It also serializes cancellation
    // with callbacks in the same dispatch batch and stops the timer locally.
    if (!m_registration) return;
    auto keep = m_registration.take();
    xListDel(this);
    if (m_alarm) xTimerStop(m_alarm);
    if (m_source && xEventDel(m_source) != xErrno_Ok && outcome == Outcome::Ready)
      outcome = Outcome::Failed;
    m_run                = none;
    m_signal.state.value = outcome;
    m_signal.state.publish();
  }

  struct Signal : xpp::_::PromiseNode<Outcome> {
    Option<Outcome> poll(const PromiseContext &cx) override {
      return xpp::_::poll_state(state, cx);
    }
    xpp::_::ResolveState<Outcome> state;
  };

  xpp::_::LoopRef               m_owner;
  Option<RunRef>                m_run;
  xpp::_::LoopBoundNode<Signal> m_signal;
  xEventSource                  m_source = nullptr;
  xTimer                        m_alarm  = nullptr;
  Option<Ref>                   m_registration, m_queued;
};

// One driver operation. Poll returns true for one borrowed row, false at
// the terminal acknowledgement. The next step invalidates the borrowed row.
class Command {
public:
  Command(const LeaseRef &lease, Own<Session> session, xSqlOp op, Statement statement,
          bool transactional, uint64_t timeout_ms)
      : m_run(RunRef::make(lease, std::move(session), op, std::move(statement), timeout_ms)),
        m_transactional(transactional) {}

  Command(Command &&) noexcept        = default;
  Command &operator=(Command &&)      = delete;
  Command(const Command &)            = delete;
  Command &operator=(const Command &) = delete;

  ~Command() {
    if (m_run && m_run->session) m_run->abandon();
    if (m_socket) Readiness::stop(m_socket.take());
  }

  const xSqlReply &row() const {
    return m_run->session->reply;
  }
  uint64_t affected() const {
    return m_affected;
  }
#if X_TRACING
  void trace_cleanup(const tracing::Span &parent) {
    if (m_run->session) m_run->session->trace.begin(parent);
  }
#endif

  Option<Result<bool>> poll(const PromiseContext &cx) {
    auto &s = *m_run->session;
    if (!m_deadline) {
      auto valid = check_loop();
      if (!valid) return Result<bool>(err, std::move(valid).unwrap_err());
      m_deadline = xpp::_::deadline_after(now_ns(), s.request.timeout_ms);
    } else if (!m_worker && !m_socket && now_ns() >= m_deadline) {
      // Time spent by a paused consumer counts against the same deadline.
      return expired();
    }
    while (cx.has_budget()) {
      if (m_socket) {
        auto ready = m_socket.as_deref()->poll(cx);
        if (!ready) return none;
        m_socket = none;
        if (ready.unwrap() == Readiness::Outcome::Cancelled) return cx.cancel();
        if (ready.unwrap() == Readiness::Outcome::Failed) {
          if (s.request.op == xSqlOp_Commit)
            return Result<bool>(err,
                                Error(ErrorKind::CommitUnknown, "lost SQL commit acknowledgement"));
          return Result<bool>(err, Error(ErrorKind::Protocol, "cannot watch SQL socket"));
        }
        if (ready.unwrap() == Readiness::Outcome::Expired || now_ns() >= m_deadline)
          return expired();
      }
      xSqlStep step;
      if (s.driver->blocking || s.request.op == xSqlOp_Connect) {
        if (!m_worker) m_worker = xpp::_::_extract_node(BlockingStep::submit(m_run));
        auto result = m_worker->poll(cx);
        if (!result) return pending(cx);
        m_worker.reset();
        step = result.unwrap();
      } else {
        step = m_run->step();
      }
      if (step == xSqlStep_Wait) {
        m_timer.reset();
        m_socket = Readiness::start(m_run, m_deadline);
        continue;
      }
      if (step == xSqlStep_Row) {
        if (now_ns() >= m_deadline) return expired();
        return Result<bool>(ok, true);
      }
      m_timer.reset();
      m_affected  = s.reply.affected;
      auto result = m_run->finish(step, m_transactional);
      if (!result) return Result<bool>(err, std::move(result).unwrap_err());
      return Result<bool>(ok, false);
    }
    return none;
  }

private:
  Option<Result<bool>> pending(const PromiseContext &cx) {
    if (cx.failed()) return none;
    if (!m_timer) {
      m_timer = xpp::_::_extract_node(
        xpp::_::adapt_on_loop<void, TimerAdapter>(xpp::_::TimerDeadline{m_deadline}));
    }
    if (m_timer->poll(cx)) return expired();
    return none;
  }

  Result<bool> expired() const {
    if (m_run->session->request.op == xSqlOp_Commit)
      return err(Error(ErrorKind::CommitUnknown, "SQL commit acknowledgement timed out"));
    return err(Error(ErrorKind::Timeout, "SQL operation timed out"));
  }

  RunRef                           m_run;
  bool                             m_transactional;
  uint64_t                         m_deadline = 0;
  uint64_t                         m_affected = 0;
  xpp::_::OwnPromiseNode<xSqlStep> m_worker;
  Option<Readiness::Ref>           m_socket;
  xpp::_::OwnPromiseNode<void>     m_timer;
};

} // namespace _
} // namespace sql
} // namespace xpp

#endif // XPP_SQL_OPERATION_H
