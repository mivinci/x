/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "bench.h"

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/sql.h>
#include <xpp/sql/postgres.h>
#include <xpp/stream/core.h>
#include <xpp/sync/barrier.h>
#include <xpp/task/join_set.h>
#include <xpp/vec.h>

#include <x/base/time.h>

namespace {

namespace sql    = xpp::sql;
using Connection = sql::Connection<sql::Postgres>;
using xpp::Promise;
using xpp::sync::Barrier;
using WaitResult = xpp::Result<Barrier::WaitResult, xpp::sync::BarrierError>;

struct Worker {
  Worker(Barrier::Participant participant, sql_bench::WorkerStats stats)
      : barrier(std::move(participant)), stats(stats) {}

  Barrier::Participant    barrier;
  sql_bench::WorkerStats  stats;
  xpp::Option<Connection> connection;
  size_t                  index = 0;

  struct Sequence {
    int64_t next;
    int64_t sum;
  };

  Promise<bool> queries(size_t count, bool timed) {
    index     = 0;
    auto step = [this, count, timed]() -> Promise<bool> {
      const int64_t  i      = static_cast<int64_t>(index);
      const uint64_t before = timed ? xMonoNs() : 0;
      auto           record = [this, count, timed, before](int64_t sum) {
        return stats.record(index, sum, timed, before) && ++index < count;
      };
      auto query = sql::query_scalar<int64_t>(stats.options.query()).bind(i);
      if (stats.options.rows == 1) {
        return query.fetch_one(connection.unwrap()).then([record](sql::Result<int64_t> row) {
          return row && record(*row);
        });
      }
      return query.fetch(connection.unwrap())
        .fold(Sequence{i + 1, 0},
              [](Sequence state, sql::Result<int64_t> row) {
                if (!row || *row != state.next) return Sequence{-1, 0};
                return Sequence{state.next + 1, state.sum + *row};
              })
        .then([this, i, record](Sequence state) {
          return state.next == i + stats.options.rows + 1 && record(state.sum);
        });
    };
    return xpp::repeat_while(step).then([this, count] { return index == count; });
  }

  Promise<bool> run(sql::PgPool &pool) {
    return pool.acquire()
      .then([this](sql::Result<Connection> lease) {
        if (!lease) return xpp::resolve(false);
        connection = std::move(lease).ok();
        return queries(stats.options.warmup, false);
      })
      .then([this](bool warmed) {
        if (!warmed) return xpp::resolve(false);
        stats.ready_ns = xMonoNs();
        return barrier.wait().then([this](WaitResult ready) {
          if (!ready) return xpp::resolve(false);
          return queries(stats.samples.size(), true);
        });
      });
  }
};

bool measure(xpp::Runtime &runtime, sql::PgPool &pool, sql_bench::Benchmark &bench) {
  const auto      &options      = bench.options;
  const auto       executors    = runtime.executors();
  auto             participants = Barrier::participants(options.workers);
  xpp::Vec<Worker> workers;
  if (!workers.try_reserve(options.workers)) return false;
  for (size_t i = 0; i < options.workers; ++i)
    workers.push(Worker(std::move(participants[i]), bench.worker_stats(i)));

  // Tasks borrow stable slots. Retain every lease until all workers have joined.
  xpp::task::JoinSet<bool> jobs;
  for (size_t i = 0; i < options.workers; ++i) {
    auto &worker = workers[i];
    jobs.spawn_on(executors[i], [pool, &worker]() mutable { return worker.run(pool); });
  }
  bool success = true;
  while (!jobs.empty()) {
    auto result = jobs.join_next().into_result().await();
    if (success && (!result || !result->unwrap_or(false))) {
      // A failed acquire or warmup can leave peers suspended at the barrier.
      jobs.abort_all();
      success = false;
    }
  }
  if (!success) return false;

  for (const auto &worker : workers)
    bench.add(worker.stats);
  return true;
}

sql_bench::RunResult run_xpp(const char *url, sql_bench::Benchmark &bench) {
  const auto &options = bench.options;
  auto        runtime = xpp::Runtime::builder().workers(options.workers).build();
  if (!runtime) return xpp::err("runtime startup failed");
  xpp::EventLoop loop;
  if (!loop) return xpp::err("event loop startup failed");
  xpp::WaitScope scope(loop);
  auto           connected = sql::PgPool::builder()
                     .min_connections(options.workers)
                     .max_connections(options.workers)
                     .prefetch_rows(options.prefetch)
                     .statement_cache_capacity(1)
                     .connect(url)
                     .into_result()
                     .await();
  if (!connected || !*connected) return xpp::err("connection failed");
  auto      &pool    = **connected;
  const bool success = measure(*runtime, pool, bench);
  auto       closed  = pool.close().into_result().await();
  if (!success) return xpp::err("worker or result validation failed");
  if (!closed || !*closed) return xpp::err("pool close failed");
  return xpp::ok;
}

} // namespace

int main(int argc, char **argv) {
  return sql_bench::run(argc, argv, "XPP", run_xpp);
}
