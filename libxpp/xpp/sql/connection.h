/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_CONNECTION_H
#define XPP_SQL_CONNECTION_H

#include <cstdint>
#include <utility>

#include <xpp/arc.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/sql/error.h>
#include <xpp/sql/operation.h>
#include <xpp/sql/state.h>

namespace xpp {
namespace sql {

template <class DB> class Pool;

namespace _ {

inline Error unavailable() {
  return Error(ErrorKind::ConnectionClosed, "SQL connection unavailable");
}

inline Result<Command> start(const LeaseRef &lease, xSqlOp op, bool transactional,
                             Statement statement, uint64_t timeout_ms) {
  auto claimed = lease->claim(op, transactional);
  if (!claimed) return err(std::move(claimed).unwrap_err());
  return ok(
    Command(lease, std::move(*claimed), op, std::move(statement), transactional, timeout_ms));
}

struct Control : xpp::_::PromiseNode<Result<void>> {
  explicit Control(Command command) : command(std::move(command)) {}

  Option<Result<void>> poll(const PromiseContext &cx) override {
    auto done = command.unwrap().poll(cx);
    if (!done) return none;
    command     = none;
    auto result = std::move(done).unwrap();
    if (!result) return Result<void>(err, std::move(result).unwrap_err());
    if (*result)
      return Result<void>(err, Error(ErrorKind::Protocol, "unexpected row in SQL control command"));
    return Result<void>(ok);
  }
  Option<Command> command;
};

inline Promise<Result<void>> control(Command command) {
  return xpp::_::make_pending<Result<void>, Control>(nullptr, std::move(command));
}

// Only contested acquisitions need a queue registration, close listener and
// timeout. Never hold a semaphore permit while waiting for a second permit.
inline Promise<Result<Permit>> queued_slot(const PoolRef &pool) {
  auto slot = pool->slots.acquire_bounded(pool->limits.waiters)
                .then([](Option<Permit> acquired) -> Result<Permit> {
                  if (!acquired)
                    return err(Error(ErrorKind::PoolFull, "SQL connection wait queue full"));
                  return ok(std::move(acquired).unwrap());
                });
  auto closed = pool->closed.cancelled().then(
    []() -> Result<Permit> { return err(Error(ErrorKind::PoolClosed, "SQL pool closed")); });
  return xpp::timeout(pool->limits.acquire_ms, xpp::race(std::move(slot), std::move(closed)))
    .then([](Option<Result<Permit>> result) -> Result<Permit> {
      if (!result) return err(Error(ErrorKind::Timeout, "SQL connection acquisition timed out"));
      return std::move(result).unwrap();
    });
}

struct Acquire : xpp::_::PromiseNode<Result<LeaseRef>> {
  explicit Acquire(Arc<PoolOwner> handle) : owner(std::move(handle)), pool(owner->state) {}

  Option<Result<LeaseRef>> poll(const PromiseContext &cx) override {
    if (!cx.has_budget()) return none;
    if (!open) {
      auto valid = check_loop();
      if (!valid) return Result<LeaseRef>(err, std::move(valid).unwrap_err());
      if (pool->closed.is_cancelled()) {
        waiting.reset();
        return Result<LeaseRef>(err, Error(ErrorKind::PoolClosed, "SQL pool closed"));
      }
      if (!waiting) {
        auto permit = pool->slots.try_acquire();
        if (permit) return checkout(std::move(permit).unwrap(), cx, pool->limits.acquire_ms);
        started = now_ns();
        waiting = xpp::_::_extract_node(queued_slot(pool));
      }
      auto ready = waiting->poll(cx);
      if (!ready) return none;
      waiting.reset();
      auto permit = std::move(ready).unwrap();
      if (!permit) return Result<LeaseRef>(err, std::move(permit).unwrap_err());
      const auto elapsed = (now_ns() - started) / 1000000;
      if (elapsed >= pool->limits.acquire_ms)
        return Result<LeaseRef>(err,
                                Error(ErrorKind::Timeout, "SQL connection acquisition timed out"));
      return checkout(std::move(*permit), cx, pool->limits.acquire_ms - elapsed);
    }
    return connected(cx);
  }

  Option<Result<LeaseRef>> checkout(Permit permit, const PromiseContext &cx,
                                    uint64_t remaining_ms) {
    auto session = pool->checkout(std::move(permit));
    if (!session) return Result<LeaseRef>(err, std::move(session).unwrap_err());
    const bool reused = (*session)->handle != nullptr;
    auto       owned  = LeaseRef::try_make(pool, std::move(*session));
    if (!owned) {
      PoolState::release(pool, std::move(*session));
      return Result<LeaseRef>(err, Error(ErrorKind::OutOfMemory, String()));
    }
    if (reused) return Result<LeaseRef>(ok, std::move(*owned));
    auto request = start(*owned, xSqlOp_Connect, false, Statement(), remaining_ms);
    if (!request) return Result<LeaseRef>(err, std::move(request).unwrap_err());
    lease = std::move(*owned);
    open  = xpp::_::_extract_node(control(std::move(*request)));
    return connected(cx);
  }

  Option<Result<LeaseRef>> connected(const PromiseContext &cx) {
    auto ready = open->poll(cx);
    if (!ready) return none;
    open.reset();
    auto result = std::move(ready).unwrap();
    if (!result || pool->closed.is_cancelled()) {
      lease = none;
      if (!result) return Result<LeaseRef>(err, std::move(result).unwrap_err());
      return Result<LeaseRef>(err, Error(ErrorKind::PoolClosed, "SQL pool closed"));
    }
    return Result<LeaseRef>(ok, lease.take());
  }

  // The request can outlive the Pool value that created it.
  Arc<PoolOwner>                         owner;
  const PoolRef                         &pool;
  uint64_t                               started = 0;
  xpp::_::OwnPromiseNode<Result<Permit>> waiting;
  Option<LeaseRef>                       lease;
  xpp::_::OwnPromiseNode<Result<void>>   open;
};

inline Promise<Result<LeaseRef>> acquire(Arc<PoolOwner> owner) {
  return xpp::_::make_pending<Result<LeaseRef>, Acquire>(nullptr, std::move(owner));
}

struct Access;
template <class DB, class Func> struct TransactionScope;

} // namespace _

/// Exclusive lease. One command or cursor may own it at a time. Dropping
/// the handle returns it after the last started command has retired.
template <class DB> class Connection {
public:
  Connection(Connection &&) noexcept            = default;
  Connection &operator=(Connection &&) noexcept = default;
  Connection(const Connection &)                = delete;
  Connection &operator=(const Connection &)     = delete;

private:
  friend class Pool<DB>;
  friend struct _::Access;
  explicit Connection(_::LeaseRef lease) : m_lease(std::move(lease)) {}
  Option<_::LeaseRef> m_lease;
};

/// A transaction owns a single lease. Dropping it without an acknowledged
/// commit rolls back during asynchronous cleanup or discards the session.
template <class DB> class Transaction {
public:
  Transaction(Transaction &&) noexcept            = default;
  Transaction &operator=(Transaction &&) noexcept = default;
  Transaction(const Transaction &)                = delete;
  Transaction &operator=(const Transaction &)     = delete;

  Promise<Result<void>> commit() {
    return end(xSqlOp_Commit);
  }
  Promise<Result<void>> rollback() {
    return end(xSqlOp_Rollback);
  }

private:
  friend class Pool<DB>;
  friend struct _::Access;
  template <class, class> friend struct _::TransactionScope;
  explicit Transaction(_::LeaseRef lease) : m_lease(std::move(lease)) {}

  Promise<Result<void>> end(xSqlOp op) {
    if (!m_lease)
      return resolve(
        Result<void>(err, Error(ErrorKind::TransactionClosed, "SQL transaction ended")));
    auto lease   = std::move(m_lease);
    auto request = _::start(lease, op, true, _::Statement(), lease->pool->limits.query_ms);
    if (!request && request.unwrap_err().kind() == ErrorKind::Busy) m_lease = std::move(lease);
    if (!request) return resolve(Result<void>(err, std::move(request).unwrap_err()));
    return _::control(std::move(*request));
  }

  // Moving the lease into an end command consumes this transaction.
  _::LeaseRef m_lease;
};

} // namespace sql
} // namespace xpp

#endif // XPP_SQL_CONNECTION_H
