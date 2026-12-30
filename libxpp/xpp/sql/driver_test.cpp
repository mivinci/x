/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <cstdlib>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/serde/macros.h>
#include <xpp/sql.h>
#include <xpp/string.h>

#if XPP_SQL_MYSQL
#include <xpp/sql/mysql.h>
#endif
#if XPP_SQL_PG
#include <xpp/sql/postgres.h>
#endif
#if XPP_SQL_SQLITE
#include <xpp/sql/sqlite.h>
#endif

struct SqlDriverRecord {
  int64_t                  id;
  uint64_t                 quantity;
  bool                     active;
  double                   price;
  xpp::String              name;
  xpp::Bytes               payload;
  xpp::Option<xpp::String> note;
};
XPP_SERDE(SqlDriverRecord, (id), (quantity), (active), (price),
          (name, XPP_FIELD_RENAME(name, "display_name")), (payload), (note))

namespace {

namespace sql = xpp::sql;
using sql::ErrorKind;
using sql::query;
using sql::query_as;
using sql::query_scalar;
using xpp::Bytes;
using xpp::Option;
using xpp::String;

struct DriverConfig {
  const char *url_env;
  const char *blob_type;
  const char *native_predicate;
  int         duplicate_code;
  const char *duplicate_state;
};

template <class Pool> DriverConfig driver_config();

template <class Pool> class SqlDriver : public ::testing::Test {
protected:
  void SetUp() override {
    const char *url = driver.url_env ? std::getenv(driver.url_env) : ":memory:";
    if (!url || !*url) GTEST_SKIP() << "Set " << driver.url_env << " to run this fixture";

    auto opened = Pool::builder()
                    .max_connections(1)
                    .statement_cache_capacity(2)
                    .max_row_bytes(16)
                    .connect(url)
                    .await();
    ASSERT_TRUE(opened.is_ok());
    m_pool = std::move(*opened);
  }

  void TearDown() override {
    if (m_pool) EXPECT_TRUE(pool().close().await().is_ok());
  }

  Pool &pool() {
    return m_pool.unwrap();
  }

  const DriverConfig driver = driver_config<Pool>();

private:
  xpp::EventLoop m_loop;
  xpp::WaitScope m_scope{m_loop};
  Option<Pool>   m_pool;
};

template <class T, class U> void expect_value(const sql::Result<T> &result, const U &expected) {
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(*result, expected);
}

template <class T> void expect_error(const sql::Result<T> &result, ErrorKind kind) {
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), kind);
}

TYPED_TEST_SUITE_P(SqlDriver);

TYPED_TEST_P(SqlDriver, BoundValuesMapBySerdeName) {
  auto conn = this->pool().acquire().await();
  ASSERT_TRUE(conn.is_ok());
  auto created = query("CREATE TEMPORARY TABLE xpp_records (id BIGINT, quantity BIGINT, "
                       "active BOOLEAN, price DOUBLE PRECISION, label VARCHAR(40), "
                       "note VARCHAR(40), payload ")
                   .push(this->driver.blob_type)
                   .push(")")
                   .execute(*conn)
                   .await();
  ASSERT_TRUE(created.is_ok());

  const char name[] = "Zo\xc3\xab's ? $1";
  const auto bytes  = Bytes::from("\0\xff\x04", 3);

  auto inserted = query("INSERT INTO xpp_records VALUES (")
                    .push_bind(-5000000000LL)
                    .push(", ")
                    .push_bind(6000000000ULL)
                    .push(", ")
                    .push_bind(true)
                    .push(", ")
                    .push_bind(-1.25)
                    .push(", ")
                    .push_bind(name)
                    .push(", ")
                    .push_bind(Option<String>())
                    .push(", ")
                    .push_bind(bytes)
                    .push(")")
                    .execute(*conn)
                    .await();
  ASSERT_TRUE(inserted.is_ok());
  auto record = query_as<SqlDriverRecord>("SELECT payload, label AS display_name, note, "
                                          "price, active, quantity, id FROM xpp_records")
                  .fetch_one(*conn)
                  .await();
  ASSERT_TRUE(record.is_ok());
  EXPECT_EQ(record->id, -5000000000LL);
  EXPECT_EQ(record->quantity, 6000000000ULL);
  EXPECT_TRUE(record->active);
  EXPECT_DOUBLE_EQ(record->price, -1.25);
  EXPECT_EQ(record->name, name);
  EXPECT_EQ(record->payload, bytes);
  EXPECT_TRUE(record->note.is_none());
}

TYPED_TEST_P(SqlDriver, NativeAndGeneratedSlotsRespectBindOrder) {
  auto pool   = this->pool();
  auto native = query_scalar<int>("SELECT 42, 99 WHERE ")
                  .push(this->driver.native_predicate)
                  .bind(9)
                  .bind(4)
                  .fetch_one(pool)
                  .await();
  expect_value(native, 42);
  auto generated = query_scalar<int>("SELECT 17 WHERE ")
                     .push_bind(9)
                     .push(" > ")
                     .push_bind(4)
                     .fetch_one(pool)
                     .await();
  expect_value(generated, 17);
  expect_error(query("SELECT ").bind(9).push_bind(4).fetch_one(pool).await(),
               ErrorKind::InvalidArgument);
  expect_error(query("SELECT ").push_bind("\xff").fetch_one(pool).await(), ErrorKind::Encode);
}

TYPED_TEST_P(SqlDriver, NullEmptyAndAbsentAreDistinct) {
  auto &pool = this->pool();
  auto  null = query_scalar<Option<String>>("SELECT NULL").fetch_optional(pool).await();
  ASSERT_TRUE(null.is_ok() && null->is_some());
  EXPECT_TRUE(null->unwrap().is_none());
  auto empty = query_scalar<Option<String>>("SELECT ''").fetch_one(pool).await();
  ASSERT_TRUE(empty.is_ok() && empty->is_some());
  EXPECT_TRUE(empty->unwrap().empty());
  expect_error(query_scalar<String>("SELECT NULL").fetch_optional(pool).await(), ErrorKind::Decode);

  const char *no_rows = "SELECT 1 WHERE 1 = 0";
  auto        absent  = query_scalar<int>(no_rows).fetch_optional(pool).await();
  ASSERT_TRUE(absent.is_ok());
  EXPECT_TRUE(absent->is_none());
  expect_error(query(no_rows).fetch_one(pool).await(), ErrorKind::NoRows);
  auto all = query(no_rows).fetch_all(pool).await();
  ASSERT_TRUE(all.is_ok());
  EXPECT_TRUE(all->empty());
}

TYPED_TEST_P(SqlDriver, AffectedRowsAndNativeConstraintError) {
  auto conn = this->pool().acquire().await();
  ASSERT_TRUE(conn.is_ok());
  ASSERT_TRUE(query("CREATE TEMPORARY TABLE xpp_ids (id INTEGER PRIMARY KEY)")
                .execute(*conn)
                .await()
                .is_ok());
  auto inserted = query("INSERT INTO xpp_ids VALUES (1), (2), (3)").execute(*conn).await();
  ASSERT_TRUE(inserted.is_ok());
  EXPECT_EQ(inserted->rows_affected(), 3u);
  auto updated = query("UPDATE xpp_ids SET id = id + 10 WHERE id < 3").execute(*conn).await();
  ASSERT_TRUE(updated.is_ok());
  EXPECT_EQ(updated->rows_affected(), 2u);
  auto removed = query("DELETE FROM xpp_ids WHERE id = 1").execute(*conn).await();
  ASSERT_TRUE(removed.is_ok());
  EXPECT_EQ(removed->rows_affected(), 0u);

  auto duplicate = query("INSERT INTO xpp_ids VALUES (3)").execute(*conn).await();
  ASSERT_TRUE(duplicate.is_err());
  auto ids = query_scalar<int>("SELECT id FROM xpp_ids ORDER BY id").fetch_all(*conn).await();
  ASSERT_TRUE(ids.is_ok());
  ASSERT_EQ(ids->len(), 3u);
  EXPECT_EQ((*ids)[0], 3);
  EXPECT_EQ((*ids)[1], 11);
  EXPECT_EQ((*ids)[2], 12);

  const auto &error = duplicate.unwrap_err();
  EXPECT_EQ(error.kind(), ErrorKind::Database);
  EXPECT_EQ(error.code(), this->driver.duplicate_code);
  EXPECT_STREQ(error.sqlstate(), this->driver.duplicate_state);
  EXPECT_FALSE(error.message().empty());
}

TYPED_TEST_P(SqlDriver, RebindsCachedAndEvictedStatements) {
  auto conn = this->pool().acquire().await();
  ASSERT_TRUE(conn.is_ok());
  ASSERT_TRUE(
    query("CREATE TEMPORARY TABLE xpp_cache (id INTEGER)").execute(*conn).await().is_ok());

  // Reusing INSERT in a two-slot cache makes DELETE evict UPDATE.
  const char *insert = "INSERT INTO xpp_cache SELECT ";
  const char *update = "UPDATE xpp_cache SET id = id + ";
  struct Step {
    const char *sql;
    int         value;
  };
  const Step steps[] = {{insert, 1},
                        {update, 10},
                        {insert, 2},
                        {"DELETE FROM xpp_cache WHERE id = ", 11},
                        {update, 100}};
  for (const auto &step : steps) {
    SCOPED_TRACE(step.sql);
    auto result = query(step.sql).push_bind(step.value).execute(*conn).await();
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(result->rows_affected(), 1u);
  }
  expect_value(query_scalar<int>("SELECT id FROM xpp_cache").fetch_one(*conn).await(), 102);
}

TYPED_TEST_P(SqlDriver, CommitRollbackAndDrop) {
  auto       &pool   = this->pool();
  const char *create = "CREATE TEMPORARY TABLE IF NOT EXISTS xpp_tx (id INTEGER)";
  ASSERT_TRUE(query(create).execute(pool).await().is_ok());
  {
    auto tx = pool.begin().await();
    ASSERT_TRUE(tx.is_ok());
    ASSERT_TRUE(query("INSERT INTO xpp_tx VALUES (1)").execute(*tx).await().is_ok());
    ASSERT_TRUE(tx->commit().await().is_ok());
  }
  {
    auto tx = pool.begin().await();
    ASSERT_TRUE(tx.is_ok());
    ASSERT_TRUE(query("UPDATE xpp_tx SET id = 2").execute(*tx).await().is_ok());
    expect_value(query_scalar<int>("SELECT id FROM xpp_tx").fetch_one(*tx).await(), 2);
    ASSERT_TRUE(tx->rollback().await().is_ok());
  }
  expect_value(query_scalar<int>("SELECT id FROM xpp_tx").fetch_one(pool).await(), 1);
  auto waiting = pool.acquire().into_operation();
  {
    auto tx = pool.begin().await();
    ASSERT_TRUE(tx.is_ok());
    ASSERT_TRUE(query("INSERT INTO xpp_tx VALUES (3)").execute(*tx).await().is_ok());
    expect_value(query_scalar<int>("SELECT COUNT(*) FROM xpp_tx").fetch_one(*tx).await(), 2);
    auto stream = query_scalar<int>("SELECT id FROM xpp_tx ORDER BY id").fetch(*tx);
    auto row    = stream.next_result().await();
    ASSERT_TRUE(row && *row);
    EXPECT_EQ(row->unwrap(), 1);
    EXPECT_FALSE(xpp::timeout(0, waiting.wait()).await());
  }
  // A dropped transaction may roll back by disconnecting, losing the temporary table.
  auto conn = waiting.wait().await();
  ASSERT_TRUE(conn.is_ok());
  ASSERT_TRUE(query(create).execute(*conn).await().is_ok());
  expect_value(
    query_scalar<int>("SELECT COUNT(*) FROM xpp_tx WHERE id = 3").fetch_one(*conn).await(), 0);
}

TYPED_TEST_P(SqlDriver, StreamedRowsSurviveTheNextStepAndEof) {
  auto rows = query("SELECT 1 AS id, 'first' AS label UNION ALL SELECT 2, 'second' ORDER BY id")
                .fetch(this->pool());
  auto first = rows.next_result().await();
  ASSERT_TRUE(first.is_ok() && first->is_some());
  auto second = rows.next_result().await();
  ASSERT_TRUE(second.is_ok() && second->is_some());
  auto end = rows.next_result().await();
  ASSERT_TRUE(end.is_ok() && end->is_none());

  const sql::Row &one = first->unwrap();
  const sql::Row &two = second->unwrap();
  expect_value(one.get<int>(0), 1);
  expect_value(one.get<String>("label"), "first");
  expect_value(two.get<int>("id"), 2);
  expect_value(two.get<String>(1), "second");
  expect_error(one.get<Option<String>>("missing"), ErrorKind::Decode);
}

TYPED_TEST_P(SqlDriver, LaterDecodeErrorReachesCollectorAndStream) {
  auto       &pool = this->pool();
  const char *sql  = "SELECT 42 AS n UNION ALL SELECT 256 ORDER BY n";
  expect_value(query_scalar<uint8_t>(sql).fetch_one(pool).await(), 42);
  expect_error(query_scalar<uint8_t>(sql).fetch_all(pool).await(), ErrorKind::Decode);
  auto stream = query_scalar<uint8_t>(sql).fetch(pool);
  auto first  = stream.next_result().await();
  ASSERT_TRUE(first.is_ok() && first->is_some());
  EXPECT_EQ(first->unwrap(), 42);
  expect_error(stream.next_result().await(), ErrorKind::Decode);
  auto end = stream.next_result().await();
  ASSERT_TRUE(end.is_ok() && end->is_none());
}

TYPED_TEST_P(SqlDriver, RowByteLimitCountsColumnsTogether) {
  auto       &pool = this->pool();
  const char *sql  = "SELECT 1 AS id, '12345678', 'abcdefgh' "
                     "UNION ALL SELECT 2, '12345678', 'abcdefghi' ORDER BY id";
  expect_error(query(sql).fetch_all(pool).await(), ErrorKind::RowTooLarge);
  auto stream = query(sql).fetch(pool);
  auto first  = stream.next_result().await();
  ASSERT_TRUE(first.is_ok() && first->is_some());
  expect_error(stream.next_result().await(), ErrorKind::RowTooLarge);
}

REGISTER_TYPED_TEST_SUITE_P(SqlDriver, BoundValuesMapBySerdeName,
                            NativeAndGeneratedSlotsRespectBindOrder, NullEmptyAndAbsentAreDistinct,
                            AffectedRowsAndNativeConstraintError, RebindsCachedAndEvictedStatements,
                            CommitRollbackAndDrop, StreamedRowsSurviveTheNextStepAndEof,
                            LaterDecodeErrorReachesCollectorAndStream,
                            RowByteLimitCountsColumnsTogether);

#if XPP_SQL_SQLITE
template <> DriverConfig driver_config<sql::SqlitePool>() {
  return {nullptr, "BLOB", "?2 < ?1 AND ?2 = 4", 1555, ""}; // SQLITE_CONSTRAINT_PRIMARYKEY
}
INSTANTIATE_TYPED_TEST_SUITE_P(Sqlite, SqlDriver, sql::SqlitePool);
#endif

#if XPP_SQL_PG
template <> DriverConfig driver_config<sql::PgPool>() {
  return {"XPP_SQL_POSTGRES_URL", "BYTEA", "$2 < $1 AND $2 = 4", 7, "23505"}; // PGRES_FATAL_ERROR
}
INSTANTIATE_TYPED_TEST_SUITE_P(Postgres, SqlDriver, sql::PgPool);
#endif

#if XPP_SQL_MYSQL
template <> DriverConfig driver_config<sql::MySqlPool>() {
  return {"XPP_SQL_MYSQL_URL", "BLOB", "? = 9 AND ? = 4", 1062, "23000"}; // ER_DUP_ENTRY
}
INSTANTIATE_TYPED_TEST_SUITE_P(MySql, SqlDriver, sql::MySqlPool);

using SqlMySql = SqlDriver<sql::MySqlPool>;

TEST_F(SqlMySql, AutocommitChangesCannotLeakIntoTheNextBorrow) {
  expect_error(query("SET autocommit = 0").execute(pool()).await(), ErrorKind::Protocol);
  auto result = query_scalar<bool>("SELECT @@autocommit").fetch_one(pool()).await();
  ASSERT_TRUE(result);
  EXPECT_TRUE(*result);
}

TEST_F(SqlMySql, LateReplyAfterTimeoutCannotReachNextBorrower) {
  const char *sql = "SELECT SLEEP(?)";
  ASSERT_TRUE(query(sql).bind(0.0).execute(pool()).await());
  auto slow = query(sql).bind(0.25).timeout(25).fetch_one(pool());
  expect_error(slow.await(), ErrorKind::Timeout);
  auto next = xpp::timeout(5000, query_scalar<int>("SELECT 42").fetch_one(pool())).await();
  ASSERT_TRUE(next);
  expect_value(next.unwrap(), 42);
}
#endif

} // namespace
