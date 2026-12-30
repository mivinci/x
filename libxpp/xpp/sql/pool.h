/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_POOL_H
#define XPP_SQL_POOL_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/promise/allocator.h>
#include <xpp/sql/connection.h>
#include <xpp/sql/error.h>
#include <xpp/sql/state.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace xpp {
namespace sql {

template <class DB> class PoolBuilder;

namespace _ {

// and_then keeps its callable in place until the returned promise is destroyed.
// Store the transaction there so even C++11 callbacks can borrow it across polls.
template <class DB, class Func> struct TransactionScope {
  using Work   = xpp::_::StoredResult<Func, Transaction<DB> &>;
  using Output = typename Work::ValueType;
  using Body   = xpp::_::OwnPromiseNode<Output>;

  // Keep the result in the body's arena while the driver acknowledges the
  // transaction. The outer chain only needs space for the borrowed transaction.
  struct Finish final : xpp::_::PromiseNode<Output> {
    Finish(Body body, Transaction<DB> &tx) : body(std::move(body)), tx(tx) {}

    Option<Output> poll(const PromiseContext &cx) override {
      if (body) {
        outcome = body->poll(cx);
        if (!outcome || cx.failed()) return none;
        body.reset();
        auto owned = std::move(tx);
        // A callback that explicitly ended its transaction already consumed the lease.
        if (!owned.m_lease) return std::move(outcome);
        ending = xpp::_::_extract_node(outcome.unwrap() ? owned.commit() : owned.rollback());
      }

      XPP_IF_SOME(ended, ending->poll(cx)) {
        ending.reset();
        // A failed COMMIT replaces success. Preserve the body error on failed ROLLBACK.
        if (!*ended && outcome.unwrap()) {
          outcome = none;
          return Output(err, std::move(*ended).unwrap_err());
        }
        return std::move(outcome);
      }
      return none;
    }

    Body                                 body;
    Transaction<DB>                     &tx;
    Option<Output>                       outcome;
    xpp::_::OwnPromiseNode<Result<void>> ending;
  };

  Work operator()(Transaction<DB> tx) {
    active         = std::move(tx);
    auto &borrowed = active.unwrap();
    auto  body     = xpp::_::_extract_node(fn(borrowed));
    auto *pred     = body.get();
    return Work(Body(xpp::_::promise::append<Finish>(pred, std::move(body), borrowed)));
  }

  Option<Transaction<DB>> active;
  Func                    fn;
};

} // namespace _

/// Shared admission and idle sessions. All copies, including on different
/// runtime workers, draw from one limit. Each lease allows one active command.
template <class DB> class Pool {
public:
  static PoolBuilder<DB> builder() {
    return {};
  }
  template <class Url> static Promise<Result<Pool>> connect(Url &&url) {
    return builder().connect(std::forward<Url>(url));
  }

  /// Reserve a physical connection on first poll. The returned handle
  /// keeps it out of the idle pool until the last operation releases it.
  Promise<Result<Connection<DB>>> acquire() const {
    return _::acquire(m_owner).map_ok(
      [](_::LeaseRef lease) { return Connection<DB>(std::move(lease)); });
  }

  Promise<Result<Transaction<DB>>> begin() const {
    return _::acquire(m_owner).and_then([](_::LeaseRef lease) -> Promise<Result<Transaction<DB>>> {
      auto request =
        _::start(lease, xSqlOp_Begin, false, _::Statement(), lease->pool->limits.query_ms);
      if (!request) return resolve(Result<Transaction<DB>>(err, std::move(request).unwrap_err()));
      return _::control(std::move(*request))
        .then([lease](Result<void> result) mutable -> Result<Transaction<DB>> {
          auto owned = std::move(lease);
          if (!result) return err(std::move(result).unwrap_err());
          return ok(Transaction<DB>(std::move(owned)));
        });
    });
  }

  /// Begin on first poll and lend the transaction to fn on the polling task.
  /// Commit on Ok and roll back on Err. Deliver the value after commit succeeds.
  /// Dropping the body releases the transaction for cleanup before session reuse.
  template <class Func>
  auto with_transaction(Func &&fn) const -> xpp::_::StoredResult<Func, Transaction<DB> &> {
    using Scope = _::TransactionScope<DB, typename std::decay<Func>::type>;
    return begin().and_then(Scope{none, std::forward<Func>(fn)});
  }

  /// Stop new admissions immediately, wake queued callers, and wait for
  /// all leases and cleanup jobs. Release owned transactions before waiting.
  Promise<Result<void>> close() const {
    auto state = m_owner->state;
    _::PoolState::close(state);
    return state->drained.cancelled().then([]() -> Result<void> { return ok; });
  }

  bool is_closed() const {
    return m_owner->state->closed.is_cancelled();
  }

private:
  friend class PoolBuilder<DB>;
  friend struct _::Access;
  explicit Pool(_::PoolRef state) : m_owner(Arc<_::PoolOwner>::make(std::move(state))) {}
  Arc<_::PoolOwner> m_owner;
};

namespace _ {

// Hold every new lease until the warmup completes, so repeated acquisitions
// cannot all reuse the first session. A partial failure closes the entire pool.
template <class DB> struct Warmup : xpp::_::PromiseNode<Result<Pool<DB>>> {
  Warmup(Pool<DB> pool, size_t minimum) : pool(std::move(pool)), minimum(minimum) {}

  Option<Result<Pool<DB>>> poll(const PromiseContext &cx) override {
    while (opened.len() < minimum) {
      if (!cx.has_budget()) return none;
      if (!pending) pending = xpp::_::_extract_node(pool.acquire());
      auto result = pending->poll(cx);
      if (!result) return none;
      pending.reset();
      auto connection = std::move(result).unwrap();
      if (!connection) {
        pool.close();
        opened.clear();
        return Result<Pool<DB>>(err, std::move(connection).unwrap_err());
      }
      if (!opened.try_push(std::move(*connection))) {
        pool.close();
        opened.clear();
        return Result<Pool<DB>>(err, Error(ErrorKind::OutOfMemory, String()));
      }
      cx.consume_budget();
    }
    opened.clear();
    return Result<Pool<DB>>(ok, std::move(pool));
  }

  Pool<DB>                                       pool;
  const size_t                                   minimum;
  Vec<Connection<DB>>                            opened;
  xpp::_::OwnPromiseNode<Result<Connection<DB>>> pending;
};

} // namespace _

template <class DB> class PoolBuilder {
public:
  PoolBuilder &max_connections(size_t count) {
    m_options.capacity  = count;
    m_explicit_capacity = true;
    return *this;
  }
  /// Initial session count. Zero opens lazily on the first acquisition.
  PoolBuilder &min_connections(size_t count) {
    m_options.minimum = count;
    return *this;
  }
  PoolBuilder &max_waiters(size_t count) {
    m_options.waiters = count;
    return *this;
  }
  PoolBuilder &acquire_timeout(uint64_t ms) {
    m_options.acquire_ms = ms;
    return *this;
  }
  PoolBuilder &query_timeout(uint64_t ms) {
    m_options.query_ms = ms;
    return *this;
  }
  PoolBuilder &statement_cache_capacity(size_t n) {
    m_options.cache = n;
    return *this;
  }
  PoolBuilder &max_row_bytes(size_t n) {
    m_options.row_bytes = n;
    return *this;
  }
  /// Maximum rows in a native batch. libpq 17+ can wait for a batch
  /// before delivering its first row. Other drivers read one at a time.
  PoolBuilder &prefetch_rows(size_t count) {
    m_options.prefetch = count;
    return *this;
  }

  Promise<Result<Pool<DB>>> connect(const char *url) const {
    if (!url || !*url) return invalid();
    return connect(CString(url));
  }
  Promise<Result<Pool<DB>>> connect(Str url) const {
    auto text = CString::from_str(url);
    if (!text) return invalid();
    return connect(std::move(*text));
  }
  Promise<Result<Pool<DB>>> connect(const String &url) const {
    return connect(url.as_str());
  }

  /// Copies the URL. Start connecting on first poll on a native event loop.
  Promise<Result<Pool<DB>>> connect(CString url) const {
    auto options = m_options;
    // Two plain :memory: sessions are different databases. Keep a default
    // pool on one session even when a second task arrives during a query.
    if (!m_explicit_capacity && options.minimum <= 1 && DB::dialect() == _::Dialect::Sqlite &&
        std::strcmp(url.c_str(), ":memory:") == 0)
      options.capacity = 1;
    if (url.empty() || !options.capacity || options.capacity < options.minimum ||
        options.capacity > static_cast<size_t>((std::numeric_limits<long>::max)()) / 2 ||
        !options.acquire_ms || !options.query_ms || !options.row_bytes || !options.prefetch ||
        options.prefetch > (std::numeric_limits<int>::max)())
      return invalid();
    auto state = _::PoolRef::try_make(DB::driver(), std::move(url), options);
    if (!state || !(*state)->init())
      return resolve(Result<Pool<DB>>(err, Error(ErrorKind::OutOfMemory, String())));
    return xpp::_::make_pending<Result<Pool<DB>>, _::Warmup<DB>>(
      nullptr, Pool<DB>(std::move(*state)), options.minimum);
  }

private:
  static Promise<Result<Pool<DB>>> invalid() {
    return resolve(
      Result<Pool<DB>>(err, Error(ErrorKind::InvalidArgument, "invalid SQL pool configuration")));
  }
  _::Options m_options;
  bool       m_explicit_capacity = false;
};

} // namespace sql
} // namespace xpp

#endif // XPP_SQL_POOL_H
