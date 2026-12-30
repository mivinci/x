/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_STATE_H
#define XPP_SQL_STATE_H

#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/sql/encode.h>
#include <xpp/sql/error.h>
#include <xpp/sql/tracing.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/semaphore.h>
#include <xpp/sys/internal.h>
#include <xpp/task/state.h>
#include <xpp/vec.h>

#include <x/base/task.h>
#include <x/sql/driver.h>

namespace xpp {
namespace sql {
namespace _ {

struct Options {
  size_t   capacity   = 10;
  size_t   minimum    = 1;
  size_t   waiters    = 256;
  size_t   cache      = 32;
  size_t   row_bytes  = 8 * 1024 * 1024;
  size_t   prefetch   = 1;
  uint64_t acquire_ms = 30000;
  uint64_t query_ms   = 30000;
};

struct PoolState;
using PoolRef = Arc<PoolState>;
using Permit  = sync::Semaphore::Permit;

// One allocation follows the physical session, even across handoffs. Native
// drivers can retain statement and parameter pointers until a terminal step.
struct Session {
  explicit Session(const xSqlDriver *driver) : driver(driver) {}
  ~Session() {
    if (handle) driver->destroy(handle);
  }

  Session(const Session &)            = delete;
  Session &operator=(const Session &) = delete;

  const xSqlDriver   *driver;
  xSqlSession         handle = nullptr;
  Statement           statement;
  xSqlRequest         request{};
  xSqlReply           reply{};
  Option<Permit>      permit;
  bool                dirty  = false;
  bool                broken = false;
  Option<PoolRef>     recycling;
  xpp::_::TaskCleanup cleanup;
#if X_TRACING
  CleanupTrace trace;
#endif
};

struct PoolState {
  PoolState(const xSqlDriver *driver, CString url, Options limits)
      : driver(driver), url(std::move(url)), limits(limits), slots(limits.capacity) {}

  ~PoolState() {
    xTaskGroupDestroy(workers);
  }

  bool init() {
    if (idle.try_reserve(limits.capacity).is_err()) return false;
    // Every admitted session has at most one active step. A callback can
    // publish the next step before libx retires the current worker ticket.
    xTaskGroupConf conf{limits.capacity, limits.capacity};
    workers = xTaskGroupCreate(&conf);
    return workers != nullptr;
  }

  Result<Own<Session>> checkout(Permit permit) {
    Own<Session> session;
    {
      sys::_::Lock lock(gate);
      if (closing) return err(Error(ErrorKind::PoolClosed, "SQL pool closed"));
      if (auto saved = idle.pop()) session = std::move(saved).unwrap();
      ++active;
    }
    if (!session) session.reset(new (std::nothrow) Session(driver));
    if (!session) {
      retire();
      return err(Error(ErrorKind::OutOfMemory, String()));
    }
    session->permit = std::move(permit);
    return ok(std::move(session));
  }

  // Release the permit after publishing the idle handle or after native
  // destruction. A permit wake may immediately consume the returned handle.
  bool park(Own<Session> &session) {
    Option<Permit> permit;
    {
      sys::_::Lock lock(gate);
      if (closing) return false;
      permit = session->permit.take();
      idle.push_unchecked(std::move(session));
      --active;
    }
    return true;
  }

  void retire() {
    bool done;
    {
      sys::_::Lock lock(gate);
      --active;
      done = closing && !active;
    }
    if (done) drained.cancel();
  }

  static void *reclaim(void *arg) {
    Own<Session> session(static_cast<Session *>(arg));
    auto         pool = session->recycling.take();
    // A join must observe both the native cleanup and the released slot.
    auto cleanup = std::move(session->cleanup);
#if X_TRACING
    auto trace = std::move(session->trace);
#endif
    if (!session->broken && session->dirty && pool->driver->reset && !pool->closed.is_cancelled() &&
        pool->driver->reset(session->handle)) {
      session->dirty     = false;
      session->statement = Statement();
      session->request   = {};
      if (pool->park(session)) {
#if X_TRACING
        trace.finish(true);
#endif
        return nullptr;
      }
    }
    session.reset();
#if X_TRACING
    trace.finish(false);
#endif
    pool->retire();
    return nullptr;
  }

  static void release(const PoolRef &pool, Own<Session> session) {
    if (!session) return;
    if (!session->handle) {
      session.reset();
      pool->retire();
      return;
    }
    if (!session->broken && !session->dirty && pool->park(session)) return;
#if X_TRACING
    if (session->dirty || session->broken) session->trace.begin(tracing::current_span());
#endif
    session->recycling = pool;
    session->cleanup.begin();
    auto *job = session.release();
    // A detached callback owns the slot, its permit, and a strong pool
    // reference through reset or destruction. Submission can finish inline.
    if (xTaskSubmitDetached(pool->workers, reclaim, nullptr, job, nullptr) == xErrno_Ok) return;
    // Even when the dedicated group cannot start a worker, keep blocking
    // driver teardown off the caller's loop if the shared pool can run it.
    if (xTaskSubmitDetached(xTaskGroupGlobal(), reclaim, nullptr, job, nullptr) != xErrno_Ok)
      reclaim(job);
  }

  static void close(const PoolRef &pool) {
    Vec<Own<Session>> idle;
    bool              done;
    {
      sys::_::Lock lock(pool->gate);
      if (pool->closing) return;
      pool->closing = true;
      idle          = std::move(pool->idle);
      pool->active += idle.len();
      done = !pool->active;
    }
    pool->closed.cancel();
    for (auto &session : idle)
      release(pool, std::move(session));
    if (done) pool->drained.cancel();
  }

  const xSqlDriver *const driver;
  const CString           url;
  const Options           limits;
  sync::Semaphore         slots;
  sync::CancellationToken closed, drained;
  xTaskGroup              workers = nullptr;

private:
  sys::_::Mutex     gate;
  Vec<Own<Session>> idle;
  size_t            active  = 0;
  bool              closing = false;
};

// Drop of the last pool handle stops admissions. Leases and cleanup
// callbacks retain PoolState without extending the lifetime of this handle.
struct PoolOwner {
  explicit PoolOwner(PoolRef state) : state(std::move(state)) {}
  ~PoolOwner() {
    PoolState::close(state);
  }
  PoolRef state;
};

struct Lease {
  Lease(PoolRef pool, Own<Session> session) : pool(std::move(pool)), session(std::move(session)) {}
  ~Lease() {
    PoolState::release(pool, std::move(session));
  }

  Result<Own<Session>> claim(xSqlOp op, bool transactional) {
    sys::_::Lock lock(gate);
    if (busy) return err(Error(ErrorKind::Busy, "SQL connection already in use"));
    if (!session || transactional != transaction) {
      if (transactional) return err(Error(ErrorKind::TransactionClosed, "SQL transaction ended"));
      return err(Error(ErrorKind::ConnectionClosed, "SQL connection closed"));
    }
    if (!session->handle && op != xSqlOp_Connect)
      return err(Error(ErrorKind::ConnectionClosed, "SQL connection unavailable"));
    busy = true;
    return ok(std::move(session));
  }

  void restore(Own<Session> returned, bool in_transaction) {
    sys::_::Lock lock(gate);
    session     = std::move(returned);
    busy        = false;
    transaction = in_transaction;
  }

  const PoolRef pool;

private:
  sys::_::Mutex gate;
  Own<Session>  session;
  bool          transaction = false;
  bool          busy        = false;
};

using LeaseRef = Arc<Lease>;

} // namespace _
} // namespace sql
} // namespace xpp

#endif // XPP_SQL_STATE_H
