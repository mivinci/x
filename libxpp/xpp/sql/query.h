/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_QUERY_H
#define XPP_SQL_QUERY_H

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/arc.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/promise/relay.h>
#include <xpp/sql/connection.h>
#include <xpp/sql/decode.h>
#include <xpp/sql/encode.h>
#include <xpp/sql/error.h>
#include <xpp/sql/operation.h>
#include <xpp/sql/pool.h>
#include <xpp/sql/row.h>
#include <xpp/sql/state.h>
#include <xpp/sql/tracing.h>
#include <xpp/stream/core.h>
#include <xpp/stream/source.h>
#include <xpp/vec.h>

namespace xpp {
namespace sql {

class ExecuteResult {
public:
  explicit ExecuteResult(uint64_t affected) : m_affected(affected) {}
  uint64_t rows_affected() const noexcept {
    return m_affected;
  }

private:
  uint64_t m_affected;
};

namespace _ {

struct Target {
  Dialect                dialect;
  const char            *system;
  Option<Arc<PoolOwner>> pool;
  Option<LeaseRef>       connection;
  ArcWeak<Lease>         transaction;
  bool                   transactional;
};

struct Access {
  template <class DB> static Target target(const Pool<DB> &pool) {
    return {DB::dialect(), DB::driver()->name, pool.m_owner, none, {}, false};
  }

  template <class DB> static Target target(const Connection<DB> &conn) {
    return {DB::dialect(), DB::driver()->name, none, conn.m_lease, {}, false};
  }

  template <class DB> static Target target(const Transaction<DB> &tx) {
    ArcWeak<Lease> weak;
    if (tx.m_lease) weak = ArcWeak<Lease>(tx.m_lease);
    return {DB::dialect(), DB::driver()->name, none, none, std::move(weak), true};
  }
};

// All terminal operations share admission, ownership and row lifetimes.
// Driver fields stay borrowed only until the next call to poll().
class Cursor {
public:
  Cursor(Target target, Statement statement, Option<uint64_t> timeout)
      : m_target(std::move(target)), m_statement(std::move(statement)), m_timeout(timeout) {}

  ~Cursor() {
    finish(ErrorKind::Cancelled);
  }

  Option<Result<bool>> poll(const PromiseContext &cx) {
    if (!m_started) {
      if (!cx.has_budget()) return none;
      m_started = true;
#if X_TRACING
      m_trace.begin(m_target.system);
#endif
      auto checked = m_statement.finish(m_target.dialect);
      if (!checked) return Result<bool>(err, std::move(checked).unwrap_err());
      if (m_timeout && !m_timeout.unwrap())
        return Result<bool>(err, Error(ErrorKind::InvalidArgument, "invalid SQL timeout"));
      if (m_target.pool) {
#if X_TRACING
        m_trace.wait();
#endif
        m_wait = xpp::_::_extract_node(acquire(m_target.pool.take()));
      } else if (m_target.transactional) {
        m_target.connection = m_target.transaction.upgrade();
        if (!m_target.connection)
          return Result<bool>(err, Error(ErrorKind::TransactionClosed, "SQL transaction ended"));
      }
    }
    if (m_wait) {
      auto ready = m_wait->poll(cx);
      if (!ready) return none;
      m_wait.reset();
      auto result = std::move(ready).unwrap();
      if (!result) return Result<bool>(err, std::move(result).unwrap_err());
      m_target.connection = std::move(*result);
    }
    if (!m_command) {
      if (!m_target.connection) return Result<bool>(err, unavailable());
      auto lease   = m_target.connection.take();
      auto ms      = m_timeout.unwrap_or(lease->pool->limits.query_ms);
      auto request = start(lease, xSqlOp_Query, m_target.transactional, std::move(m_statement), ms);
      if (!request) return Result<bool>(err, std::move(request).unwrap_err());
      m_command = std::move(*request);
#if X_TRACING
      m_trace.execute();
#endif
    }
    auto result = m_command.unwrap().poll(cx);
#if X_TRACING
    if (result && result.unwrap() && *result.unwrap()) m_trace.row();
#endif
    return result;
  }

  const xSqlReply &row() const {
    return m_command.unwrap().row();
  }
  uint64_t affected() const {
    return m_command.unwrap().affected();
  }

  void finish(Option<ErrorKind> error = none) {
    // Release before returning Ready, even if a continuation keeps this
    // node alive while it polls the next acquisition on a size-one pool.
#if X_TRACING
    if (m_command && error) m_command.unwrap().trace_cleanup(m_trace.span);
    m_trace.finish(error);
#else
    (void)error;
#endif
    m_wait.reset();
    m_command           = none;
    m_target.connection = none;
    m_target.pool       = none;
  }

private:
  Target                                   m_target;
  Statement                                m_statement;
  Option<uint64_t>                         m_timeout;
  bool                                     m_started = false;
  xpp::_::OwnPromiseNode<Result<LeaseRef>> m_wait;
  Option<Command>                          m_command;
#if X_TRACING
  QueryTrace m_trace;
#endif
};

template <class T> using Decoder = Result<T> (*)(const xSqlField *, size_t);

template <class T> struct First {
  using Output = Option<T>;
  Option<T>    value;
  Result<void> row(const xSqlReply &reply, Decoder<T> decode) {
    if (value) return ok;
    auto item = decode(reply.fields, reply.count);
    if (!item) return err(std::move(item).unwrap_err());
    value = std::move(*item);
    return ok;
  }
  Result<Output> finish(uint64_t) {
    return ok(std::move(value));
  }
};

template <class T> struct One : First<T> {
  using Output = T;
  Result<T> finish(uint64_t) {
    if (!this->value) return err(Error(ErrorKind::NoRows, "SQL query returned no rows"));
    return ok(std::move(this->value).unwrap());
  }
};

template <class T> struct All {
  using Output = Vec<T>;
  Vec<T>       values;
  Result<void> row(const xSqlReply &reply, Decoder<T> decode) {
    auto item = decode(reply.fields, reply.count);
    if (!item) return err(std::move(item).unwrap_err());
    if (!values.try_push(std::move(*item))) return err(Error(ErrorKind::OutOfMemory, String()));
    return ok;
  }
  Result<Output> finish(uint64_t) {
    return ok(std::move(values));
  }
};

struct Discard {
  using Output = ExecuteResult;
  Result<void> row(const xSqlReply &, Decoder<Row>) {
    return ok;
  }
  Result<Output> finish(uint64_t n) {
    return ok(ExecuteResult(n));
  }
};

template <class T, class Collector>
struct Collect : xpp::_::PromiseNode<Result<typename Collector::Output>> {
  using Output = Result<typename Collector::Output>;
  Collect(Target target, Statement statement, Option<uint64_t> timeout, Decoder<T> decode)
      : cursor(std::move(target), std::move(statement), timeout), decode(decode) {}

  Option<Output> poll(const PromiseContext &cx) override {
    while (cx.has_budget()) {
      auto next = cursor.poll(cx);
      if (!next) return none;
      auto result = std::move(next).unwrap();
      if (!result) return fail(std::move(result).unwrap_err());
      if (!*result) {
        auto collected = collector.finish(cursor.affected());
        if (!collected) return fail(std::move(collected).unwrap_err());
        cursor.finish();
        return collected;
      }
      auto decoded = collector.row(cursor.row(), decode);
      if (!decoded) return fail(std::move(decoded).unwrap_err());
      cx.consume_budget();
    }
    return none;
  }

  Output fail(Error error) {
    cursor.finish(error.kind());
    return err(std::move(error));
  }

  Cursor     cursor;
  Decoder<T> decode;
  Collector  collector;
};

template <class T> struct Rows final : xpp::_::StreamSource<Result<T>> {
  using Item = Result<T>;
  Rows(Target target, Statement statement, Option<uint64_t> timeout, Decoder<T> decode)
      : cursor(std::move(target), std::move(statement), timeout), decode(decode) {}

  xpp::_::StreamStep<Item> poll_next(const PromiseContext &cx,
                                     xpp::_::StreamBudget &budget) override {
    if (eof) return Option<Item>(none);
    if (!budget.allow(cx)) return none;
    xpp::_::WaitRelay::Scope scope(cx, relay);
    if (relay.wake) (void)cx.waker();
    auto next = cursor.poll(cx);
    if (!next) return none;
    auto result = std::move(next).unwrap();
    if (result && !*result) {
      cursor.finish();
      return Option<Item>(none);
    }
    budget.consumed(cx);
    auto item = result ? decode(cursor.row().fields, cursor.row().count)
                       : Item(err, std::move(result).unwrap_err());
    if (!item) {
      cursor.finish(item.unwrap_err().kind());
      eof = true;
    }
    return Option<Item>(std::move(item));
  }

  void detach() noexcept override {
    if (relay.wake) relay.destination().take_waker();
  }

  xpp::_::WaitRelay relay;
  Cursor            cursor;
  Decoder<T>        decode;
  bool              eof = false;
};

} // namespace _

/// Single-use query. SQL text and parameter bytes are copied when supplied.
/// Execution starts on first poll, on the consumer's current runtime.
template <class T> class Query {
public:
  Query(_::Statement statement, _::Decoder<T> decode)
      : m_statement(std::move(statement)), m_decode(decode) {}

  /// Append trusted SQL syntax. Supply data with bind() or push_bind().
  template <class Text> Query &push(const Text &sql) & {
    m_statement.push(sql);
    return *this;
  }
  template <class Text> Query &&push(const Text &sql) && {
    return std::move(push(sql));
  }

  /// Bind an existing native parameter, in driver slot order.
  template <class Value> Query &bind(const Value &value) & {
    m_statement.bind(value);
    return *this;
  }
  template <class Value> Query &&bind(const Value &value) && {
    return std::move(bind(value));
  }

  /// Insert a native placeholder here and bind the supplied value.
  template <class Value> Query &push_bind(const Value &value) & {
    m_statement.push_bind(value);
    return *this;
  }
  template <class Value> Query &&push_bind(const Value &value) && {
    return std::move(push_bind(value));
  }

  Query &timeout(uint64_t ms) & {
    m_timeout = ms;
    return *this;
  }
  Query &&timeout(uint64_t ms) && {
    return std::move(timeout(ms));
  }

  template <class Db> Promise<Result<ExecuteResult>> execute(const Db &db) {
    return xpp::_::make_pending<Result<ExecuteResult>, _::Collect<Row, _::Discard>>(
      nullptr, _::Access::target(db), std::move(m_statement), m_timeout, nullptr);
  }

  template <class Db> Promise<Result<Option<T>>> fetch_optional(const Db &db) {
    return xpp::_::make_pending<Result<Option<T>>, _::Collect<T, _::First<T>>>(
      nullptr, _::Access::target(db), std::move(m_statement), m_timeout, m_decode);
  }

  template <class Db> Promise<Result<T>> fetch_one(const Db &db) {
    return xpp::_::make_pending<Result<T>, _::Collect<T, _::One<T>>>(
      nullptr, _::Access::target(db), std::move(m_statement), m_timeout, m_decode);
  }

  template <class Db> Promise<Result<Vec<T>>> fetch_all(const Db &db) {
    return xpp::_::make_pending<Result<Vec<T>>, _::Collect<T, _::All<T>>>(
      nullptr, _::Access::target(db), std::move(m_statement), m_timeout, m_decode);
  }

  /// Each pull delivers one owned value. A late error ends the stream
  /// after one Err. Dropping the stream retires an unfinished session.
  template <class Db> Stream<Result<T>> fetch(const Db &db) {
    return xpp::_::make_stream<Result<T>, _::Rows<T>>(_::Access::target(db), std::move(m_statement),
                                                      m_timeout, m_decode);
  }

private:
  _::Statement     m_statement;
  _::Decoder<T>    m_decode;
  Option<uint64_t> m_timeout;
};

template <class Text> Query<Row> query(const Text &text) {
  return Query<Row>(_::Statement(text), &_::decode_row<Row>);
}

template <class T, class Text> Query<T> query_as(const Text &text) {
  return Query<T>(_::Statement(text), &_::decode_row<T>);
}

template <class T, class Text> Query<T> query_scalar(const Text &text) {
  return Query<T>(_::Statement(text), &_::decode_scalar<T>);
}

} // namespace sql
} // namespace xpp

#endif // XPP_SQL_QUERY_H
