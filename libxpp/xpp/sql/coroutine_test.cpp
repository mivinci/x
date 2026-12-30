/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <utility>

#include <gtest/gtest.h>
#include <xpp/compiler.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/sql.h>
#include <xpp/sql/sqlite.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task/budget.h>

#if XPP_HAS_COROUTINES
namespace {

namespace sql  = xpp::sql;
namespace mpsc = xpp::sync::mpsc;
using xpp::Option;
using xpp::Promise;

constexpr int kRows = 129;

Promise<sql::Result<void>> write_samples(sql::SqlitePool pool) {
  auto tx = co_await pool.begin();
  if (!tx) co_return xpp::err(tx.unwrap_err());
  auto inserted = co_await sql::query("WITH RECURSIVE ids(n) AS (VALUES(1) UNION ALL "
                                      "SELECT n + 1 FROM ids WHERE n < ?1) "
                                      "INSERT INTO samples (id) SELECT n FROM ids")
                    .bind(kRows)
                    .execute(*tx);
  if (!inserted) co_return xpp::err(inserted.unwrap_err());
  co_await xpp::task::yield_now();
  co_return co_await tx->commit();
}

Promise<sql::Result<void>> prefetch(sql::SqlitePool pool, mpsc::Sender<int> output,
                                    xpp::PromiseResolver<bool> full) {
  auto rows = sql::query_scalar<int>("SELECT id FROM samples ORDER BY id").fetch(pool);
  for (;;) {
    // Reserve before pulling so the producer can be at most one row ahead.
    auto slot = co_await output.reserve();
    if (!slot) co_return xpp::ok;
    auto row  = co_await rows.next_result();
    bool sent = row && *row && slot->send(row->unwrap());
    // Wake the consumer even if the first pull failed or reached EOF.
    if (full.is_pending()) {
      auto extra = output.try_reserve();
      full.resolve(sent && extra.is_err() && extra.unwrap_err() == mpsc::ReserveError::Full);
    }
    if (!row) co_return xpp::err(row.unwrap_err());
    if (!sent) co_return xpp::ok;
  }
}

Promise<sql::Result<void>> read_samples(sql::SqlitePool pool, xpp::Executor peer) {
  EXPECT_FALSE(peer.is_current());
  auto created = co_await sql::query("CREATE TABLE samples (id INTEGER PRIMARY KEY, value INTEGER)")
                   .execute(pool);
  if (!created) co_return xpp::err(created.unwrap_err());

  const char *lookup = "SELECT value FROM samples WHERE id = ?1";
  auto missing       = co_await sql::query_scalar<Option<int>>(lookup).bind(1).fetch_optional(pool);
  EXPECT_TRUE(missing && missing->is_none());
  auto written = co_await peer.spawn(write_samples, pool).join();
  if (!written) co_return written;
  auto present = co_await sql::query_scalar<Option<int>>(lookup).bind(1).fetch_optional(pool);
  EXPECT_TRUE(present && present->is_some() && present->unwrap().is_none());

  auto pipe     = mpsc::channel<int>(1);
  auto full     = xpp::async<bool>();
  auto producer = peer.spawn(prefetch, pool, std::move(pipe.first), std::move(full.second));
  EXPECT_TRUE(co_await std::move(full.first));
  // A full buffer keeps the cursor on the only connection until we resume consumption.
  auto blocked = co_await sql::query_scalar<int>("SELECT 1").fetch_one(pool);
  EXPECT_TRUE(blocked.is_err() && blocked.unwrap_err().kind() == sql::ErrorKind::PoolFull);
  EXPECT_FALSE(producer.is_finished());

  int count = 0;
  while (auto id = co_await pipe.second.recv()) {
    ++count;
    EXPECT_EQ(id.unwrap(), count);
  }
  auto streamed = co_await producer.join();
  if (!streamed) co_return streamed;
  EXPECT_EQ(count, kRows);
  auto total = co_await sql::query_scalar<int>("SELECT count(*) FROM samples").fetch_one(pool);
  EXPECT_TRUE(total && *total == kRows);
  co_return xpp::ok;
}

Promise<sql::Result<void>> round_trip(xpp::Executor peer) {
  auto pool =
    co_await sql::SqlitePool::builder().max_connections(1).max_waiters(0).connect(":memory:");
  if (!pool) co_return xpp::err(pool.unwrap_err());
  auto result = co_await read_samples(*pool, peer);
  auto closed = co_await pool->close();
  EXPECT_TRUE(closed.is_ok());
  co_return result;
}

TEST(SqlCoroutine, SharedMemoryPoolHandsOffBetweenWorkersWithBoundedPrefetch) {
  auto runtime = xpp::Runtime::builder().workers(2).build();
  ASSERT_TRUE(runtime.is_ok());
  auto peer = runtime->executor();
  auto done =
    runtime->block_on([&] { return xpp::timeout(10000, round_trip(peer)).into_result(); });
  ASSERT_TRUE(done.is_ok());
  ASSERT_TRUE(done->is_some()) << "SQLite coroutine timed out";
  const auto &result = done->unwrap();
  ASSERT_TRUE(result.is_ok()) << result.unwrap_err().message().to_string();
}

} // namespace
#endif // XPP_HAS_COROUTINES
