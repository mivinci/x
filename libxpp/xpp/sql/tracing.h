/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_TRACING_H
#define XPP_SQL_TRACING_H

#if X_TRACING

#include <cstdint>

#include <xpp/option.h>
#include <xpp/sql/error.h>
#include <xpp/tracing/span.h>

#include <x/base/time.h>

namespace xpp {
namespace sql {
namespace _ {

// Stable, low-cardinality labels only. Driver diagnostics can contain
// statement text, parameter values or connection details.
inline const char *error_type(ErrorKind kind) {
  switch (kind) {
  case ErrorKind::Database:
    return "database";
  case ErrorKind::Connect:
    return "connect";
  case ErrorKind::InvalidArgument:
    return "invalid_argument";
  case ErrorKind::Encode:
    return "encode";
  case ErrorKind::Decode:
    return "decode";
  case ErrorKind::OutOfMemory:
    return "out_of_memory";
  case ErrorKind::Timeout:
    return "timeout";
  case ErrorKind::Cancelled:
    return "cancelled";
  case ErrorKind::CommitUnknown:
    return "commit_unknown";
  case ErrorKind::Protocol:
    return "protocol";
  case ErrorKind::Unsupported:
    return "unsupported";
  case ErrorKind::RowTooLarge:
    return "row_too_large";
  case ErrorKind::NoRows:
    return "no_rows";
  case ErrorKind::PoolClosed:
    return "pool_closed";
  case ErrorKind::PoolFull:
    return "pool_full";
  case ErrorKind::Busy:
    return "busy";
  case ErrorKind::TransactionClosed:
    return "transaction_closed";
  case ErrorKind::ConnectionClosed:
    return "connection_closed";
  }
  return "unknown";
}

struct QueryTrace {
  void begin(const char *system) {
    auto subscriber = tracing::current();
    if (!subscriber) return;
    span = tracing::Span::create(
      subscriber, tracing::current_span(), tracing::Metadata(tracing::Level::Info), "sql.query",
      tracing::fields({{"db.system.name", system}}), tracing::SpanRole::SqlClient);
    if (span && span.context().distributed() && !span.context().sampled()) span = {};
  }

  void wait() {
    if (span) waiting = xMonoNs();
  }
  void execute() {
    if (span) executing = xMonoNs();
  }
  void row() {
    if (span && ++rows == 1) first = xMonoNs() - executing;
  }
  void finish(Option<ErrorKind> error) {
    if (!span) return;
    auto end = xMonoNs();
    if (waiting) span.record("db.pool.wait_ns", (executing ? executing : end) - waiting);
    if (executing) {
      span.record({{"db.execution_ns", end - executing}, {"db.response.returned_rows", rows}});
      if (rows) span.record("db.first_row_ns", first);
    }
    if (error) span.record("error.type", error_type(error.unwrap()));
    span.finish(error ? 1 : 0);
    span = {};
  }

  tracing::Span span;
  uint64_t      waiting   = 0;
  uint64_t      executing = 0;
  uint64_t      first     = 0;
  uint64_t      rows      = 0;
};

// Start before offloading an abandoned command. The worker can finish the
// child after the caller has observed a timeout and left its parent scope.
struct CleanupTrace {
  void begin(const tracing::Span &parent) {
    if (!parent || span) return;
    span = tracing::Span::create(parent.subscriber(), parent,
                                 tracing::Metadata(tracing::Level::Info), "sql.cleanup", {});
    if (span) started = xMonoNs();
  }
  void finish(bool reused) {
    if (!span) return;
    span.record({{"db.cleanup_ns", xMonoNs() - started}, {"db.connection.reused", reused}});
    span.finish();
    span = {};
  }
  tracing::Span span;
  uint64_t      started = 0;
};

} // namespace _
} // namespace sql
} // namespace xpp

#endif // X_TRACING

#endif // XPP_SQL_TRACING_H
