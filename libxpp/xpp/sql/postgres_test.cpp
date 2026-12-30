/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdlib>
#include <initializer_list>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/sql.h>
#include <xpp/sql/postgres.h>
#include <xpp/stream/core.h>

namespace {

using xpp::sql::ErrorKind;
using xpp::sql::PgPool;
using xpp::sql::query;
using xpp::sql::query_scalar;

constexpr int kWaitMs = 5000;

class SqlPostgres : public ::testing::Test {
protected:
  void SetUp() override {
    if (!url || !*url) GTEST_SKIP() << "Set XPP_SQL_POSTGRES_URL to run this fixture";
    auto builder = PgPool::builder();
    builder.max_connections(1).statement_cache_capacity(4).acquire_timeout(kWaitMs);
    m_pool = builder.connect(url).await().ok();
    ASSERT_TRUE(m_pool);
  }

  void TearDown() override {
    if (!m_pool) return;
    auto closed = xpp::timeout(kWaitMs, pool().close()).await();
    EXPECT_TRUE(closed && closed.unwrap().is_ok());
  }

  PgPool &pool() {
    return m_pool.unwrap();
  }

  void expect_reusable() {
    auto result = query_scalar<int>("SELECT 42").fetch_one(pool()).await();
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(*result, 42);
  }

  const char *url = std::getenv("XPP_SQL_POSTGRES_URL");

private:
  xpp::EventLoop      m_loop;
  xpp::WaitScope      m_scope{m_loop};
  xpp::Option<PgPool> m_pool;
};

TEST_F(SqlPostgres, StreamDeliversRowsThenOneServerError) {
  auto rows =
    query_scalar<int>("SELECT 6 / i FROM generate_series(2, 0, -1) AS g(i)").fetch(pool());
  for (int expected : {3, 6}) {
    auto row = rows.next_result().await();
    ASSERT_TRUE(row.is_ok() && row->is_some());
    EXPECT_EQ(row->unwrap(), expected);
  }
  auto failed = rows.next_result().await();
  ASSERT_TRUE(failed.is_err());
  EXPECT_EQ(failed.unwrap_err().kind(), ErrorKind::Database);
  EXPECT_STREQ(failed.unwrap_err().sqlstate(), "22012");
  auto end = rows.next_result().await();
  ASSERT_TRUE(end.is_ok() && end->is_none());
  expect_reusable();
}

TEST_F(SqlPostgres, DeallocateAllInvalidatesCachedSelect) {
  auto conn = pool().acquire().await();
  ASSERT_TRUE(conn.is_ok());
  const char *select = "SELECT $1::integer";
  auto        first  = query_scalar<int>(select).bind(1).fetch_one(*conn).await();
  ASSERT_TRUE(first.is_ok());
  EXPECT_EQ(*first, 1);
  auto cached =
    query_scalar<int>("SELECT count(*) FROM pg_prepared_statements WHERE statement = $1")
      .bind(select)
      .fetch_one(*conn)
      .await();
  ASSERT_TRUE(cached.is_ok());
  ASSERT_EQ(*cached, 1);
  ASSERT_TRUE(query("DEALLOCATE ALL").execute(*conn).await().is_ok());
  for (int value : {2, 3}) {
    auto result = query_scalar<int>(select).bind(value).fetch_one(*conn).await();
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(*result, value);
  }
}

TEST_F(SqlPostgres, PrefetchedRowsOwnTheirBlobsAndRetainPerRowLimits) {
  auto db =
    PgPool::builder().max_connections(1).prefetch_rows(4).max_row_bytes(3).connect(url).await();
  ASSERT_TRUE(db);
  auto rows = query("SELECT i, CASE WHEN i = 3 THEN NULL ELSE repeat('x', 3)::bytea END "
                    "FROM generate_series(1, 11) AS g(i) ORDER BY i")
                .fetch_all(*db)
                .await();
  ASSERT_TRUE(rows);
  ASSERT_EQ(rows->len(), 11u);
  for (size_t i = 0; i < rows->len(); ++i) {
    auto id = (*rows)[i].get<size_t>(0);
    ASSERT_TRUE(id);
    EXPECT_EQ(*id, i + 1);
    auto blob = (*rows)[i].get<xpp::Option<xpp::Bytes>>(1);
    ASSERT_TRUE(blob);
    if (i == 2) {
      EXPECT_TRUE(blob->is_none());
    } else {
      ASSERT_TRUE(blob->is_some());
      EXPECT_EQ(blob->unwrap(), xpp::Bytes::from("xxx"));
    }
  }
  auto stream = query("SELECT repeat('x', CASE WHEN i = 6 THEN 4 ELSE 3 END)::bytea "
                      "FROM generate_series(1, 12) AS g(i) ORDER BY i")
                  .fetch(*db);
  for (int i = 0; i < 5; ++i) {
    auto row = stream.next_result().await();
    ASSERT_TRUE(row && *row);
  }
  auto late = stream.next_result().await();
  ASSERT_FALSE(late);
  EXPECT_EQ(late.unwrap_err().kind(), ErrorKind::RowTooLarge);
  auto eof = stream.next_result().await();
  ASSERT_TRUE(eof && eof->is_none());
  EXPECT_TRUE(query("SELECT 1").fetch_one(*db).await());
  EXPECT_TRUE(db->close().await());
}

TEST_F(SqlPostgres, GeneratedSlotsLeaveJsonOperatorsAndQuotedLiteralsIntact) {
  auto present = query_scalar<bool>("SELECT '{\"flag\":true}'::jsonb ? ")
                   .push_bind("flag")
                   .push(" AND '?' = '?'")
                   .fetch_one(pool())
                   .await();
  ASSERT_TRUE(present);
  EXPECT_TRUE(*present);
}

TEST_F(SqlPostgres, ServerRollbackIsNotACommitAcknowledgement) {
  auto tx = pool().begin().await();
  ASSERT_TRUE(tx);
  auto failed = query("SELECT 1 / 0").execute(*tx).await();
  ASSERT_TRUE(failed.is_err());
  EXPECT_STREQ(failed.unwrap_err().sqlstate(), "22012");
  auto commit = tx->commit().await();
  ASSERT_TRUE(commit.is_err());
  EXPECT_EQ(commit.unwrap_err().kind(), ErrorKind::Database);
  expect_reusable();
}

TEST_F(SqlPostgres, QueryTimeoutReleasesTheOnlySlot) {
  // Prepare first so the short deadline covers execution of pg_sleep.
  const char *sleep = "SELECT pg_sleep($1)";
  ASSERT_TRUE(query(sleep).bind(0.0).execute(pool()).await().is_ok());
  auto pending = query(sleep).bind(10.0).timeout(100).execute(pool());
  auto result  = xpp::timeout(kWaitMs, std::move(pending)).await();
  ASSERT_TRUE(result && result.unwrap().is_err());
  EXPECT_EQ(result.unwrap().unwrap_err().kind(), ErrorKind::Timeout);
  expect_reusable();
}

TEST_F(SqlPostgres, DroppingStreamOnAnotherWorkerRetiresTheOriginalLoopWatch) {
  auto runtime = xpp::Runtime::builder().workers(1).build();
  ASSERT_TRUE(runtime);
  const char *sql = "SELECT 1 FROM pg_sleep($1)";
  ASSERT_TRUE(query(sql).bind(0.0).execute(pool()).await());
  auto rows = query_scalar<int>(sql).bind(10.0).fetch(pool());
  ASSERT_FALSE(xpp::timeout(0, rows.next_result()).await());
  // Drop on a worker while the socket and its timer belong to this loop.
  auto dropped = runtime->spawn([](xpp::Stream<xpp::sql::Result<int>>) {}, std::move(rows));
  auto done    = xpp::timeout(kWaitMs, dropped.join().into_result()).await();
  ASSERT_TRUE(done && done.unwrap().is_ok());
  expect_reusable();
}

TEST_F(SqlPostgres, RuntimeShutdownCancelsActiveSocketWait) {
  auto pid = query_scalar<int>("SELECT pg_backend_pid()").fetch_one(pool()).await();
  ASSERT_TRUE(pid.is_ok());
  auto observer = PgPool::connect(url).await();
  ASSERT_TRUE(observer.is_ok());
  auto runtime = xpp::Runtime::builder().workers(1).build();
  ASSERT_TRUE(runtime.is_ok());
  auto job =
    runtime->spawn([](PgPool db) { return query("SELECT pg_sleep(10)").execute(db); }, pool());

  // Wait for this backend to enter pg_sleep, past acquisition and preparation.
  for (int attempt = 0;; ++attempt) {
    auto sleeping = query_scalar<bool>("SELECT EXISTS (SELECT FROM pg_stat_activity "
                                       "WHERE pid = $1 AND wait_event = 'PgSleep')")
                      .bind(*pid)
                      .fetch_one(*observer)
                      .await();
    ASSERT_TRUE(sleeping.is_ok());
    if (*sleeping) break;
    ASSERT_FALSE(job.is_finished());
    ASSERT_LT(attempt, 200) << "Backend never entered pg_sleep";
    xpp::after(10).await();
  }
  runtime->shutdown();
  auto joined = xpp::timeout(kWaitMs, job.join().into_result()).await();
  ASSERT_TRUE(joined && joined.unwrap().is_err());
  EXPECT_EQ(joined.unwrap().unwrap_err(), xpp::AsyncError::Cancelled);
  expect_reusable();
  EXPECT_TRUE(observer->close().await().is_ok());
}

} // namespace
