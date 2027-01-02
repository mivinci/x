/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sqlite.h"

#include <cstdint>
#include <utility>

#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/sql.h>
#include <xpp/string.h>
#include <xpp/test.h>

namespace {

using xpp::none;
using xpp::timeout;
using xpp::sql::ErrorKind;
using xpp::sql::query;
using xpp::sql::query_scalar;
using xpp::sql::SqlitePool;
using Transaction = xpp::sql::Transaction<xpp::sql::Sqlite>;

class Sqlite : public xpp::test::Fixture {
protected:
  void set_up() override {
    auto result = SqlitePool::builder().max_connections(1).connect(":memory:").await();
    ASSERT_TRUE(result);
    db = std::move(*result);
  }

  void tear_down() override {
    if (db) EXPECT_TRUE(pool().close().await());
  }

  SqlitePool &pool() {
    return db.unwrap();
  }

  xpp::EventLoop          loop;
  xpp::WaitScope          scope{loop};
  xpp::Option<SqlitePool> db;
};

TEST_F(Sqlite, DefaultMemoryPoolQueuesForTheSameDatabase) {
  auto db = SqlitePool::connect(":memory:").await();
  ASSERT_TRUE(db);
  auto first = db->acquire().await().ok();
  ASSERT_TRUE(first);
  ASSERT_TRUE(query("CREATE TABLE data AS SELECT 8 AS n").execute(first.unwrap()).await());
  auto read = query_scalar<int>("SELECT n FROM data").fetch_one(*db).into_operation();
  EXPECT_FALSE(timeout(0, read.wait()).await());
  first      = none;
  auto value = read.wait().await();
  ASSERT_TRUE(value);
  EXPECT_EQ(*value, 8);
  EXPECT_TRUE(db->close().await());
}

TEST_F(Sqlite, NamedQueryOwnsItsBoundTextAndIsSingleUse) {
  auto value = xpp::String::from_utf8("Ada");
  ASSERT_TRUE(value);
  auto statement =
    query_scalar<xpp::String>("SELECT ").push_bind(*value).push(" || ").push_bind("!").timeout(
      5000);
  value->push_str(" changed");
  auto first = statement.fetch_one(pool()).await();
  ASSERT_TRUE(first);
  EXPECT_EQ(*first, "Ada!");
  auto reused = statement.fetch_one(pool()).await();
  ASSERT_FALSE(reused);
  EXPECT_EQ(reused.unwrap_err().kind(), ErrorKind::InvalidArgument);
}

TEST_F(Sqlite, NativeSlotNamesAndIndicesHaveDifferentMeaning) {
  const char *sql[] = {"SELECT $2, $1, $2", "SELECT ?2, ?1, ?2"};
  for (int i = 0; i < 2; ++i) {
    auto row = query(sql[i]).bind(10).bind(20).fetch_one(pool()).await();
    ASSERT_TRUE(row);
    for (int j = 0; j < 3; ++j) {
      auto column = row->get<int>(j);
      ASSERT_TRUE(column);
      EXPECT_EQ(*column, (i + j) % 2 ? 20 : 10);
    }
  }
}

TEST_F(Sqlite, ScopedTransactionReleasesBeforeTheNextQuery) {
  ASSERT_TRUE(query("CREATE TABLE samples (id INTEGER PRIMARY KEY)").execute(pool()).await());
  bool started = false;
  auto write   = pool().with_transaction([&started](const Transaction &tx) {
    started = true;
    return query("INSERT INTO samples VALUES (1)").execute(tx);
  });
  EXPECT_FALSE(started);
  auto inserted = write.await();
  ASSERT_TRUE(inserted);
  EXPECT_EQ(inserted->rows_affected(), 1u);
  EXPECT_TRUE(started);

  // The failed write must release the only lease while the chain is still alive.
  auto read = pool()
                .with_transaction([](const Transaction &tx) {
                  return query("INSERT INTO samples VALUES (2)")
                    .execute(tx)
                    .and_then([&tx](xpp::sql::ExecuteResult) {
                      return query("INSERT INTO samples VALUES (1)").execute(tx);
                    });
                })
                .then([this](xpp::sql::Result<xpp::sql::ExecuteResult> result) {
                  EXPECT_TRUE(result.is_err());
                  if (!result) EXPECT_EQ(result.unwrap_err().kind(), ErrorKind::Database);
                  return query_scalar<int>("SELECT SUM(id) FROM samples").fetch_one(pool());
                });
  auto value = timeout(5000, std::move(read)).await();
  ASSERT_TRUE(value && value.unwrap());
  EXPECT_EQ(*value.unwrap(), 1);
}

TEST_F(Sqlite, ScopedTransactionReportsDeferredCommitFailure) {
  ASSERT_TRUE(query("PRAGMA foreign_keys = ON").execute(pool()).await());
  ASSERT_TRUE(query("CREATE TABLE nodes (id INTEGER PRIMARY KEY, parent INTEGER "
                    "REFERENCES nodes(id) DEFERRABLE INITIALLY DEFERRED)")
                .execute(pool())
                .await());
  bool inserted = false;
  auto result   = pool()
                  .with_transaction([&inserted](const Transaction &tx) {
                    return query("INSERT INTO nodes VALUES (1, 2)")
                      .execute(tx)
                      .map_ok([&inserted](xpp::sql::ExecuteResult row) {
                        inserted = row.rows_affected() == 1;
                      });
                  })
                  .await();
  ASSERT_TRUE(inserted);
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), ErrorKind::Database);
  auto count = query_scalar<int>("SELECT COUNT(*) FROM nodes").fetch_one(pool()).await();
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 0);
}

TEST_F(Sqlite, DroppingPendingTransactionRollsBackBeforeReuse) {
  ASSERT_TRUE(query("CREATE TABLE samples (id INTEGER)").execute(pool()).await());
  auto entered = xpp::async<bool>();
  auto pending = xpp::async<xpp::sql::Result<void>>();
  auto write   = pool().with_transaction([&](const Transaction &tx) {
    return query("INSERT INTO samples VALUES (1)")
      .execute(tx)
      .and_then([&](xpp::sql::ExecuteResult) {
        entered.second.resolve(true);
        return std::move(pending.first);
      });
  });
  auto done    = write.then([](xpp::sql::Result<void>) { return false; });
  auto dropped = timeout(5000, xpp::race(std::move(done), std::move(entered.first))).await();
  ASSERT_TRUE(dropped && dropped.unwrap());
  EXPECT_FALSE(pending.second.is_pending());
  auto count = query_scalar<int>("SELECT COUNT(*) FROM samples").fetch_one(pool()).await();
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 0);
}

TEST_F(Sqlite, AbandonedTransactionAndCursorRollbackBeforeQueuedReader) {
  ASSERT_TRUE(query("CREATE TABLE samples (id INTEGER)").execute(pool()).await());
  ASSERT_TRUE(query("INSERT INTO samples VALUES (1)").execute(pool()).await());
  auto reader = query_scalar<int>("SELECT SUM(id) FROM samples").fetch_one(pool()).into_operation();
  {
    auto tx = pool().begin().await();
    ASSERT_TRUE(tx);
    ASSERT_TRUE(query("INSERT INTO samples VALUES (2)").execute(*tx).await());
    auto rows  = query_scalar<int>("SELECT id FROM samples ORDER BY id").fetch(*tx);
    auto first = rows.next_result().await();
    ASSERT_TRUE(first && *first);
    EXPECT_EQ(first->unwrap(), 1);
    EXPECT_FALSE(timeout(0, reader.wait()).await());
    auto commit = tx->commit().await();
    ASSERT_FALSE(commit);
    EXPECT_EQ(commit.unwrap_err().kind(), ErrorKind::Busy);
  }
  auto after = reader.wait().await();
  ASSERT_TRUE(after);
  EXPECT_EQ(*after, 1);
  auto after_again = query_scalar<int>("SELECT count(*) FROM samples").fetch_one(pool()).await();
  ASSERT_TRUE(after_again);
  EXPECT_EQ(*after_again, 1);
}

TEST_F(Sqlite, AbandonedReturningWriteDoesNotCommitItsRemainingRows) {
  ASSERT_TRUE(query("CREATE TABLE samples (id INTEGER)").execute(pool()).await());
  {
    auto rows =
      query_scalar<int>("INSERT INTO samples VALUES (1),(2),(3) RETURNING id").fetch(pool());
    auto first = rows.next_result().await();
    ASSERT_TRUE(first && *first);
  }
  auto count = query_scalar<int>("SELECT count(*) FROM samples").fetch_one(pool()).await();
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 0);
}

TEST_F(Sqlite, QueryTimeoutInterruptsTheWorkerAndPreservesTheMemoryDatabase) {
  ASSERT_TRUE(query("CREATE TABLE state AS SELECT 27 AS id").execute(pool()).await());
  auto slow = query("WITH RECURSIVE count(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM count "
                    "WHERE n < 1000000000) SELECT SUM(n) FROM count")
                .timeout(20)
                .fetch_one(pool());
  auto result = timeout(5000, std::move(slow)).await();
  ASSERT_TRUE(result && result.unwrap().is_err());
  EXPECT_EQ(result.unwrap().unwrap_err().kind(), ErrorKind::Timeout);
  auto value = query_scalar<int>("SELECT id FROM state").fetch_one(pool()).await();
  ASSERT_TRUE(value);
  EXPECT_EQ(*value, 27);
}

TEST_F(Sqlite, BusyLeaseBecomesAvailableAtEndOfStream) {
  auto conn = pool().acquire().await();
  ASSERT_TRUE(conn);
  auto stream = query_scalar<int>("SELECT 1 UNION ALL SELECT 2").fetch(*conn);
  auto first  = stream.next_result().await();
  ASSERT_TRUE(first && *first);
  auto busy = query("SELECT 3").fetch_one(*conn).await();
  ASSERT_TRUE(busy.is_err());
  EXPECT_EQ(busy.unwrap_err().kind(), ErrorKind::Busy);
  auto second = stream.next_result().await();
  ASSERT_TRUE(second && *second);
  EXPECT_EQ(second->unwrap(), 2);
  auto end = stream.next_result().await();
  ASSERT_TRUE(end && end->is_none());
  auto third = query_scalar<int>("SELECT 3").fetch_one(*conn).await();
  ASSERT_TRUE(third);
  EXPECT_EQ(*third, 3);
}

TEST_F(Sqlite, DroppingAPullKeepsItsPlaceAndCanResumeOnTheSameRow) {
  auto held = pool().acquire().await().ok();
  ASSERT_TRUE(held);
  auto rows = query_scalar<int>("SELECT 13 UNION ALL SELECT 14").fetch(pool());
  EXPECT_FALSE(timeout(0, rows.next_result()).await());
  auto later = pool().acquire().into_operation();
  EXPECT_FALSE(timeout(0, later.wait()).await());
  held = none;
  EXPECT_FALSE(timeout(0, later.wait()).await());
  for (int i = 13; i <= 14; ++i) {
    auto result = rows.next_result().await();
    ASSERT_TRUE(result && *result);
    EXPECT_EQ(result->unwrap(), i);
  }
  auto end = rows.next_result().await();
  ASSERT_TRUE(end && end->is_none());
  EXPECT_TRUE(later.wait().await());
}

TEST_F(Sqlite, UnpolledQueryCannotExtendOrReenterAnEndedTransaction) {
  auto tx = pool().begin().await().ok();
  ASSERT_TRUE(tx);
  auto pending = query("SELECT 5").fetch_one(tx.unwrap());
  tx           = none;
  auto closed  = pending.await();
  ASSERT_FALSE(closed);
  EXPECT_EQ(closed.unwrap_err().kind(), ErrorKind::TransactionClosed);
  auto next = pool().begin().await();
  ASSERT_TRUE(next);
  EXPECT_TRUE(next->rollback().await());
}

TEST_F(Sqlite, StreamErrorOnlyEndsTheCurrentLease) {
  auto conn = pool().acquire().await();
  ASSERT_TRUE(conn);
  auto rows = query_scalar<uint8_t>("SELECT 256 UNION ALL SELECT 2").fetch(*conn);
  auto bad  = rows.next_result().await();
  ASSERT_FALSE(bad);
  EXPECT_EQ(bad.unwrap_err().kind(), ErrorKind::Decode);
  auto eof = rows.next_result().await();
  ASSERT_TRUE(eof && eof->is_none());
  auto closed = query("SELECT 3").fetch_one(*conn).await();
  ASSERT_FALSE(closed);
  EXPECT_EQ(closed.unwrap_err().kind(), ErrorKind::ConnectionClosed);
  EXPECT_TRUE(query("SELECT 4").fetch_one(pool()).await());
}

} // namespace
