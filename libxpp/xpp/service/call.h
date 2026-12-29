/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SERVICE_CALL_H
#define XPP_SERVICE_CALL_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/service/error.h>
#include <xpp/service/limits.h>
#include <xpp/sync/semaphore.h>
#include <xpp/task/state.h>

#include <x/base/event.h>
#include <x/base/trace.h>

namespace xpp {
class ServicePolicy;
namespace _ {

/// Non-template state shared by all handler signatures. The polling owner
/// alone touches this state. The semaphore owns cross-thread wakeups.
class ServiceCall {
  using Permit    = sync::Semaphore::Permit;
  using Admission = Result<bool, ServiceErrorKind>;
  enum class Stage {
    Fresh,
    Waiting,
    Running,
    Backoff,
    Done
  };

public:
  explicit ServiceCall(ServiceConfig config) : m_config(std::move(config)) {}
  explicit ServiceCall(const ServicePolicy &policy);

  ~ServiceCall() {
    // The containing node destroys the handler promise first.
    finish(kDropped);
  }

  static constexpr uint64_t kSuccess = 0;
  static constexpr uint64_t kDropped = 6;
  static constexpr uint64_t kFailure = 7;

  void begin(uint64_t deadline_ns = UINT64_MAX) {
    if (m_stage != Stage::Fresh) return;
    m_stage            = Stage::Waiting;
    const auto timeout = m_config ? m_config.as_deref()->timeout_ms : UINT64_MAX;
    m_deadline         = std::min(deadline_ns, TaskPollScope::deadline_ns());
    if (!timeout) {
      m_deadline = 0;
    } else if (timeout != UINT64_MAX || m_deadline != UINT64_MAX) {
      m_clock = xEventLoopTestClock(xEventLoopCurrent());
      if (m_clock) xRetain(m_clock);
      if (timeout != UINT64_MAX)
        m_deadline = std::min(m_deadline, deadline_after(xTestClockNowNs(m_clock), timeout));
    }
#if X_TRACING
    m_trace = xTraceCurrent();
    if (m_trace.sink) {
      xTraceRetain(m_trace);
      m_id = xTraceNextId();
      X_TRACE_AT(m_trace, xTraceKind_ServiceBegin, m_id, timeout);
    }
#endif
  }

  uint64_t deadline() const {
    return m_deadline;
  }

  TaskPollScope::Children &children() {
    return m_children;
  }

  bool expired() const {
    return m_deadline != UINT64_MAX && xTestClockNowNs(m_clock) >= m_deadline;
  }

  // Ok(false) means the FIFO or backoff registered a wakeup.
  Admission admit(RacePoll &race) {
    if (m_stage == Stage::Running) return ok(true);
    if (m_stage == Stage::Backoff) {
      if (!race.poll(m_alarm)) return ok(false);
      m_alarm.reset();
      m_stage = Stage::Waiting;
    }
    auto *limits = m_config.as_deref();
    if (limits) {
      if (limits->slots) {
        auto acquired = acquire(*limits, race);
        if (!acquired || !*acquired) return acquired;
      }
      if (expired()) return err(ServiceErrorKind::TimedOut);
      if (auto *circuit = limits->circuit.as_deref()) {
        m_ticket = circuit->enter();
        if (!m_ticket) return err(ServiceErrorKind::CircuitOpen);
      }
      if (auto *rate = limits->rate.as_deref()) {
        if (!rate->admit()) return err(ServiceErrorKind::RateLimited);
      }
    }
    m_stage = Stage::Running;
    X_TRACE_AT(m_trace, xTraceKind_ServiceAdmit, m_id, m_attempt);
    return ok(true);
  }

  // Only a suspended call needs a timer. A backoff reuses this slot and
  // always wakes by the original deadline, even after several retries.
  bool deadline_ready(RacePoll &race) {
    if (m_deadline == UINT64_MAX || m_stage == Stage::Backoff) return false;
    if (!m_alarm) arm(m_deadline);
    return race.poll(m_alarm).is_some();
  }

  void retry(uint64_t delay_ms) {
    X_TRACE_AT(m_trace, xTraceKind_ServiceRetry, m_id, delay_ms);
#if X_TRACING
    ++m_attempt;
#endif
    if (delay_ms) {
      m_stage = Stage::Backoff;
      arm(std::min(m_deadline, deadline_after(service_now_ns(), delay_ms)));
    }
  }

  Option<Permit> take_permit() {
    return m_permit.take();
  }

  void release(uint64_t status) {
    if (!m_children.empty()) {
      if (status == kSuccess)
        m_children.clear();
      else
        TaskPollScope::abort(m_children);
    }
    if (m_ticket) {
      using Outcome = ServiceCircuit::Outcome;
      auto result   = Outcome::Abandoned;
      if (m_stage == Stage::Running) {
        if (status == kSuccess)
          result = Outcome::Success;
        else if (status == static_cast<uint64_t>(ServiceErrorKind::Handler) ||
                 status == static_cast<uint64_t>(ServiceErrorKind::TimedOut))
          result = Outcome::Failure;
      }
      m_config.as_deref()->circuit.as_deref()->leave(m_ticket, result);
      m_ticket = 0;
    }
    m_permit = none;
    m_stage  = Stage::Waiting;
  }

  void finish(uint64_t status) {
    if (m_stage == Stage::Fresh || m_stage == Stage::Done) return;
    m_alarm.reset();
    m_wait.reset();
    if (m_ticket || m_permit || !m_children.empty()) release(status);
    if (m_clock) xRelease(m_clock);
    m_stage = Stage::Done;
#if X_TRACING
    if (m_trace.sink) {
      X_TRACE_AT(m_trace, xTraceKind_ServiceEnd, m_id, status);
      xTraceRelease(m_trace);
    }
#endif
  }

private:
  void arm(uint64_t ns) {
    m_alarm = _extract_node(adapt_on_loop<void, TimerAdapter>(TimerDeadline{ns}));
  }

  Admission acquire(ServiceLimits &limits, RacePoll &race) {
    const bool first = !m_wait;
    if (first) {
      auto &slots = limits.slots.unwrap();
      m_permit    = slots.try_acquire();
      if (m_permit) return ok(true);
      if (limits.circuit && limits.circuit.as_deref()->blocked())
        return err(ServiceErrorKind::CircuitOpen);
      const size_t capacity = limits.max_waiters.unwrap_or(SIZE_MAX);
      if (!capacity) return err(ServiceErrorKind::Overloaded);
      m_wait = _extract_node(slots.acquire_bounded(capacity));
    }
    auto grant = race.poll(m_wait);
    if (!grant) {
      if (first) X_TRACE_AT(m_trace, xTraceKind_ServiceQueue, m_id, m_attempt);
      return ok(false);
    }
    m_permit = std::move(grant).unwrap();
    m_wait.reset();
    if (!m_permit) return err(ServiceErrorKind::Overloaded);
    return ok(true);
  }

  ServiceConfig                  m_config;
  TaskPollScope::Children        m_children;
  xTestClock                     m_clock    = nullptr;
  Stage                          m_stage    = Stage::Fresh;
  uint64_t                       m_deadline = UINT64_MAX;
  uint64_t                       m_ticket   = 0;
  Option<Permit>                 m_permit;
  OwnPromiseNode<Option<Permit>> m_wait;
  OwnPromiseNode<void>           m_alarm;
#if X_TRACING
  xTraceContext m_trace   = {};
  uint64_t      m_id      = 0;
  uint64_t      m_attempt = 1;
#endif
};

} // namespace _

/// Absolute nanoseconds on the current runtime clock. Nested service calls
/// see the earliest enclosing timeout or structured task deadline.
inline Option<uint64_t> service_deadline_ns() {
  const auto due = _::TaskPollScope::deadline_ns();
  if (due == UINT64_MAX) return none;
  return due;
}

} // namespace xpp

#endif // XPP_SERVICE_CALL_H
