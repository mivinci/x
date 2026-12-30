/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * group.h - coordinated startup and bounded shutdown of local services.
 */

#ifndef XPP_SERVICE_GROUP_H
#define XPP_SERVICE_GROUP_H

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/task/join_set.h>
#include <xpp/task/scope.h>
#include <xpp/task/spawn.h>
#include <xpp/task/state.h>
#include <xpp/vec.h>

namespace xpp {

/// Each service has its own readiness latch and shares a stop request with
/// its siblings. Copies can signal readiness from a different worker.
class ServiceContext {
public:
  void ready() const {
    m_ready.cancel();
  }

  Promise<void> shutdown() const {
    return m_stop.cancelled();
  }

  bool stopping() const {
    return m_stop.is_cancelled();
  }

private:
  template <class E> friend class ServiceGroup;
  explicit ServiceContext(sync::CancellationToken stop) : m_stop(std::move(stop)) {}

  sync::CancellationToken m_ready;
  sync::CancellationToken m_stop;
};

enum class ServiceGroupErrorKind {
  Empty,
  StartupTimeout,
  Exited,
  Service,
  DrainTimeout
};

template <class E> struct ServiceGroupError {
  ServiceGroupErrorKind kind;
  Option<E>             cause; // Present for Service, including errors during drain.
};

namespace _ {

template <class E> struct GroupMember {
  Promise<Result<void, E>> service;
  OwnPromiseNode<void>     ready;
};

template <class E> struct GroupRun {
  using Outcome = Result<void, ServiceGroupError<E>>;
  Promise<Outcome> operator()(task::Scope scope);

  Vec<GroupMember<E>>     members;
  sync::CancellationToken stop;
  OwnPromiseNode<void>    announce;
  Promise<void>           shutdown;
  uint64_t                startup_ms = UINT64_MAX;
  uint64_t                grace_ms   = 0;
};

template <class E> class GroupDriver : public PromiseNode<typename GroupRun<E>::Outcome> {
  using Outcome = typename GroupRun<E>::Outcome;
  using Status  = Result<void, E>;
  using Kind    = ServiceGroupErrorKind;

public:
  GroupDriver(GroupRun<E> input, task::Scope scope)
      : m_input(std::move(input)), m_jobs(std::move(scope)),
        m_shutdown(_extract_node(race(std::move(m_input.shutdown), task::cancelled()))) {}

  Option<Outcome> poll(const PromiseContext &cx) override {
    if (!m_input.stop.is_cancelled() && m_shutdown->poll(cx)) {
      if (!m_started) return Outcome(ok);
      drain();
    }
    if (cx.failed()) return none;
    if (!m_started) {
      if (m_input.members.empty()) return fail(Kind::Empty);
      if (!m_input.startup_ms) return fail(Kind::StartupTimeout);
      m_started = true;
      set_timer(m_input.startup_ms);
      for (auto &member : m_input.members)
        m_jobs.spawn_local(std::move(member.service));
    }

    // A completed service takes precedence over its own ready signal.
    while (!m_jobs.empty()) {
      if (!m_next) m_next = _extract_node(m_jobs.join_next());
      XPP_IF_SOME(next, m_next->poll(cx)) {
        m_next.reset();
        XPP_IF_SOME(status, *next) {
          if (!*status && !m_failure)
            m_failure = ServiceGroupError<E>{Kind::Service, std::move(*status).unwrap_err()};
          if (!m_input.stop.is_cancelled()) {
            if (!m_failure) m_failure = ServiceGroupError<E>{Kind::Exited, none};
            drain();
          }
        }
        continue;
      }
      if (cx.failed()) return none;
      break;
    }
    if (m_jobs.empty()) return finish();

    if (!m_input.stop.is_cancelled()) {
      if (m_timer && m_timer->poll(cx)) {
        m_failure = ServiceGroupError<E>{Kind::StartupTimeout, none};
        drain();
      } else if (!cx.failed()) {
        announce(cx);
        return none;
      }
    }
    if (cx.failed()) return none;
    if (!m_input.grace_ms || (m_timer && m_timer->poll(cx))) {
      // The enclosing scope joins the aborted subtrees, including cleanup
      // posted to a different loop, before it publishes this result.
      m_jobs.abort_all();
      if (!m_failure) return fail(Kind::DrainTimeout);
      return finish();
    }
    return none;
  }

private:
  void set_timer(uint64_t ms) {
    m_timer.reset();
    if (ms && ms != UINT64_MAX) m_timer = _extract_node(after(ms));
  }

  void drain() {
    set_timer(m_input.grace_ms);
    m_input.stop.cancel();
  }

  void announce(const PromiseContext &cx) {
    // Readiness is sticky. Only the first outstanding latch needs a waker.
    while (m_ready < m_input.members.len()) {
      auto &wait = m_input.members[m_ready].ready;
      if (!wait->poll(cx)) return;
      wait.reset();
      ++m_ready;
    }
    m_timer.reset();
    if (m_input.announce && m_input.announce->poll(cx)) m_input.announce.reset();
  }

  static Outcome fail(Kind kind) {
    return Outcome(err, ServiceGroupError<E>{kind, none});
  }

  Outcome finish() {
    XPP_IF_SOME(failure, m_failure) {
      return Outcome(err, std::move(*failure));
    }
    return Outcome(ok);
  }

  GroupRun<E>                    m_input;
  task::JoinSet<Status>          m_jobs;
  OwnPromiseNode<void>           m_shutdown;
  OwnPromiseNode<void>           m_timer;
  OwnPromiseNode<Option<Status>> m_next;
  Option<ServiceGroupError<E>>   m_failure;
  size_t                         m_ready   = 0;
  bool                           m_started = false;
};

template <class E>
Promise<typename GroupRun<E>::Outcome> GroupRun<E>::operator()(task::Scope scope) {
  return make_pending<Outcome, GroupDriver<E>>(nullptr, std::move(*this), std::move(scope));
}

} // namespace _

/// Start a set of long-lived services on the loop that first polls run().
/// Factories take ServiceContext and return Result<void, E> or its promise.
/// A service must stay alive until shutdown. A failure stops its siblings
/// and preserves the first error even if another service exhausts the grace
/// period. Dropping run() requests cancellation of the entire task scope.
template <class E = io::Error> class ServiceGroup {
public:
  template <class F> ServiceGroup &add(F &&start) {
    ServiceContext context(m_input.stop);
    auto           ready   = context.m_ready.cancelled();
    auto           service = lazy(_::defer_task(std::forward<F>(start), std::move(context)));
    m_input.members.push({std::move(service), _::_extract_node(std::move(ready))});
    return *this;
  }

  /// Run once on the group loop after every member reports readiness.
  template <class F> ServiceGroup &on_ready(F &&notify) {
    m_input.announce = _::_extract_node(lazy(std::forward<F>(notify)));
    return *this;
  }

  /// The default startup wait is unlimited. Zero skips every factory.
  ServiceGroup &startup_timeout(uint64_t ms) {
    m_input.startup_ms = ms;
    return *this;
  }

  /// A ready shutdown skips startup. The drain deadline starts at the first
  /// shutdown request or failure. Zero aborts outstanding services immediately.
  Promise<Result<void, ServiceGroupError<E>>> run(Promise<void> shutdown, uint64_t grace_ms) && {
    m_input.shutdown = std::move(shutdown);
    m_input.grace_ms = grace_ms;
    return task::scope(std::move(m_input), grace_ms);
  }

private:
  _::GroupRun<E> m_input;
};

} // namespace xpp

#endif // XPP_SERVICE_GROUP_H
