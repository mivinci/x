/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "bench.h"

#include <cerrno>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include <libpq-fe.h>
#include <xpp/allocator.h>
#include <xpp/handle.h>
#include <xpp/result.h>
#include <xpp/sys/internal.h>
#include <xpp/vec.h>

#include <x/base/thread.h>
#include <x/base/time.h>

namespace {

namespace sys = xpp::sys;

constexpr Oid  kInt8        = 20;
constexpr char kStatement[] = "xpg_1";

template <class T, void (*release)(T *)> struct PgDeleter {
  void deallocate(void *ptr, xpp::Layout) const noexcept {
    release(static_cast<T *>(ptr));
  }
};

using Connection  = xpp::OwnedHandle<PgDeleter<PGconn, PQfinish>>;
using QueryResult = xpp::OwnedHandle<PgDeleter<PGresult, PQclear>>;

bool read_int8(const PGresult *row, int index, int64_t &value) {
  if (PQnfields(row) != 1 || PQgetisnull(row, index, 0) || PQftype(row, 0) != kInt8 ||
      PQfformat(row, 0) != 0)
    return false;
  const char *text = PQgetvalue(row, index, 0);
  char       *end;
  errno = 0;
  value = std::strtoll(text, &end, 10);
  return !errno && end != text && !*end;
}

// A failed setup or thread creation releases even a partially populated barrier.
struct StartGate {
  explicit StartGate(uint32_t workers) : remaining(workers) {}

  sys::_::Mutex   mutex;
  sys::_::Condvar changed;
  uint32_t        remaining;
  bool            failed = false;

  bool arrive(bool ready) {
    sys::_::Lock lock(mutex);
    if (failed) return false;
    if (!ready) {
      failed = true;
    } else if (--remaining != 0) {
      changed.wait(lock, [this] { return failed || remaining == 0; });
      return !failed;
    }
    lock.unlock();
    changed.notify_all();
    return ready;
  }
};

struct Worker {
  Worker(StartGate &gate, const char *url, sql_bench::WorkerStats stats)
      : gate(gate), url(url), stats(stats) {}

  StartGate             &gate;
  const char            *url;
  sql_bench::WorkerStats stats;
  Connection             connection;
  xThread                thread{};
  bool                   success = false;

  bool prepare() {
    auto *conn = PQconnectdb(url);
    connection.reset(conn);
    if (!conn || PQstatus(conn) != CONNECTION_OK) return false;
    auto       *statement = PQprepare(conn, kStatement, stats.options.query(), 1, &kInt8);
    QueryResult result(statement);
    return statement && PQresultStatus(statement) == PGRES_COMMAND_OK;
  }

  bool execute(int64_t i, int64_t &sum) {
    // Match xpg's int8 text parameter and text result on the extended protocol.
    char number[21];
    std::snprintf(number, sizeof(number), "%" PRId64, i);
    const char *values[] = {number};
    auto       *conn     = static_cast<PGconn *>(connection.get());
    if (stats.options.rows == 1) {
      auto       *row = PQexecPrepared(conn, kStatement, 1, values, nullptr, nullptr, 0);
      QueryResult result(row);
      return row && PQresultStatus(row) == PGRES_TUPLES_OK && PQntuples(row) == 1 &&
             read_int8(row, 0, sum);
    }
    if (!PQsendQueryPrepared(conn, kStatement, 1, values, nullptr, nullptr, 0)) return false;
    auto      expected = PGRES_SINGLE_TUPLE;
    const int batch    = static_cast<int>(stats.options.prefetch);
    if (batch == 1) {
      if (!PQsetSingleRowMode(conn)) return false;
    } else {
#ifdef LIBPQ_HAS_CHUNK_MODE
      if (!PQsetChunkedRowsMode(conn, batch)) return false;
      expected = PGRES_TUPLES_CHUNK;
#else
      return false;
#endif
    }

    // Drain through the empty PGRES_TUPLES_OK and final NULL, including on error.
    uint32_t ordinal  = 0;
    bool     terminal = false;
    bool     valid    = true;
    sum               = 0;
    while (auto *row = PQgetResult(conn)) {
      QueryResult result(row);
      if (!valid || terminal) {
        valid = false;
        continue;
      }
      const int count = PQntuples(row);
      if (PQresultStatus(row) == PGRES_TUPLES_OK) {
        terminal = true;
        valid    = count == 0;
        continue;
      }
      valid = PQresultStatus(row) == expected && count > 0 && count <= batch;
      for (int j = 0; valid && j < count; ++j) {
        ++ordinal;
        int64_t value;
        valid = ordinal <= stats.options.rows && read_int8(row, j, value) && value == i + ordinal;
        if (valid) sum += value;
      }
    }
    return valid && terminal && ordinal == stats.options.rows;
  }

  bool queries(size_t count, bool timed) {
    for (size_t i = 0; i < count; ++i) {
      int64_t        sum;
      const uint64_t before = timed ? xMonoNs() : 0;
      if (!execute(static_cast<int64_t>(i), sum) || !stats.record(i, sum, timed, before))
        return false;
    }
    return true;
  }

  static void *run(void *arg) {
    auto      &worker     = *static_cast<Worker *>(arg);
    const bool warmed     = worker.prepare() && worker.queries(worker.stats.options.warmup, false);
    worker.stats.ready_ns = xMonoNs();
    if (worker.gate.arrive(warmed))
      worker.success = worker.queries(worker.stats.samples.size(), true);
    return nullptr;
  }
};

sql_bench::RunResult run_libpq(const char *url, sql_bench::Benchmark &bench) {
  const auto &options = bench.options;
  if (options.workers > 1 && !PQisthreadsafe()) return xpp::err("libpq lacks thread support");

  StartGate        gate(options.workers);
  xpp::Vec<Worker> workers;
  if (!workers.try_reserve(options.workers)) return xpp::err("worker allocation failed");
  for (size_t i = 0; i < options.workers; ++i)
    workers.push(Worker(gate, url, bench.worker_stats(i)));

  // Threads borrow stable worker slots. Keep all connections alive through the last join.
  size_t started = 0;
  for (auto &worker : workers) {
    if (xThreadCreate(&worker.thread, Worker::run, &worker) != 0) {
      gate.arrive(false);
      break;
    }
    ++started;
  }
  bool success = started == workers.len();
  for (size_t i = 0; i < started; ++i) {
    auto &worker = workers[i];
    xThreadJoin(worker.thread);
    if (!worker.success) success = false;
    bench.add(worker.stats);
  }
  if (!success) return xpp::err("worker or result validation failed");
  return xpp::ok;
}

} // namespace

int main(int argc, char **argv) {
  return sql_bench::run(argc, argv, "libpq", run_libpq);
}
