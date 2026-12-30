/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "encode.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/option.h>
#include <xpp/span.h>
#include <xpp/sql/error.h>
#include <xpp/string.h>

#include <x/sql/driver.h>

namespace {

using xpp::Bytes;
using xpp::Option;
using xpp::Span;
using xpp::Str;
using xpp::String;
using xpp::sql::ErrorKind;
using xpp::sql::Result;
using xpp::sql::_::Dialect;
using xpp::sql::_::Statement;

static_assert(!std::is_copy_constructible<Statement>::value, "driver views have one owner");
static_assert(std::is_nothrow_move_constructible<Statement>::value, "moves transfer storage");

void expect_buffer(const xSqlValue &param, xSqlType type, const char *bytes, size_t size) {
  ASSERT_EQ(param.type, type);
  ASSERT_EQ(param.size, size);
  ASSERT_NE(param.as.data, nullptr);
  EXPECT_EQ(std::memcmp(param.as.data, bytes, size), 0);
}

void expect_error(const Result<void> &result, ErrorKind kind) {
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), kind);
  EXPECT_FALSE(result.unwrap_err().message().empty());
}

TEST(SqlEncode, DefaultStatementHasNoQueryOrParameters) {
  Statement empty;
  EXPECT_EQ(empty.text(), nullptr);
  EXPECT_EQ(empty.params(), nullptr);
  EXPECT_EQ(empty.count(), 0u);

  Statement query("SELECT 1");
  ASSERT_TRUE(query.finish(Dialect::Sqlite).is_ok());
  EXPECT_STREQ(query.text(), "SELECT 1");
  EXPECT_EQ(query.params(), nullptr);
  EXPECT_EQ(query.count(), 0u);
}

TEST(SqlEncode, NativeSqliteSlotsKeepTheirOrderAndCanRepeat) {
  Statement stmt("SELECT ?2, ?1, ?2, '?'");
  stmt.bind(-19);
  stmt.bind("second");
  ASSERT_TRUE(stmt.finish(Dialect::Sqlite).is_ok());
  EXPECT_STREQ(stmt.text(), "SELECT ?2, ?1, ?2, '?'");
  ASSERT_EQ(stmt.count(), 2u);
  ASSERT_EQ(stmt.params()[0].type, xSqlType_Int);
  EXPECT_EQ(stmt.params()[0].as.integer, -19);
  expect_buffer(stmt.params()[1], xSqlType_Text, "second", 6);
}

TEST(SqlEncode, PostgresQuestionMarkOperatorsRemainTrustedSql) {
  Statement native("SELECT doc ? $1, doc ?| $2, doc ?& $2");
  native.bind("key");
  native.bind("{a,b}");
  ASSERT_TRUE(native.finish(Dialect::Postgres).is_ok());
  EXPECT_STREQ(native.text(), "SELECT doc ? $1, doc ?| $2, doc ?& $2");
  EXPECT_EQ(native.count(), 2u);

  Statement stmt("SELECT doc ? ");
  stmt.push_bind("key");
  stmt.push(", doc ?| ");
  stmt.push_bind("{a,b}");
  stmt.push(", doc ?& ");
  stmt.push_bind("{c,d}");
  stmt.push(", '?', '$1' /* ? */");
  ASSERT_TRUE(stmt.finish(Dialect::Postgres).is_ok());
  EXPECT_STREQ(stmt.text(), "SELECT doc ? $1, doc ?| $2, doc ?& $3, '?', '$1' /* ? */");
  ASSERT_EQ(stmt.count(), 3u);
  expect_buffer(stmt.params()[2], xSqlType_Text, "{c,d}", 5);
}

TEST(SqlEncode, GeneratedExpressionCanStartAndEndWithAParameter) {
  Statement stmt;
  stmt.push_bind(12);
  stmt.push(" + ");
  stmt.push_bind(34);
  ASSERT_TRUE(stmt.finish(Dialect::Postgres).is_ok());
  EXPECT_STREQ(stmt.text(), "$1 + $2");
  EXPECT_EQ(stmt.count(), 2u);
  expect_error(stmt.finish(Dialect::MySql), ErrorKind::InvalidArgument);
}

TEST(SqlEncode, GeneratedSlotsCrossDecimalBoundariesAtTheInsertionPoints) {
  const Dialect dialects[] = {Dialect::Postgres, Dialect::Sqlite, Dialect::MySql};
  const size_t  count      = 101;
  for (auto dialect : dialects) {
    Statement stmt("SELECT ");
    for (size_t i = 1; i <= count; ++i) {
      if (i != 1) stmt.push(", ");
      stmt.push_bind(i);
    }
    ASSERT_TRUE(stmt.finish(dialect).is_ok());
    ASSERT_EQ(stmt.count(), count);
    const char *sql = stmt.text();
    ASSERT_EQ(std::strncmp(sql, "SELECT ", 7), 0);
    sql += 7;
    for (size_t i = 1; i <= count; ++i) {
      char slot[16] = "?";
      if (dialect != Dialect::MySql)
        std::snprintf(slot, sizeof(slot), "%c%zu", dialect == Dialect::Postgres ? '$' : '?', i);
      ASSERT_EQ(std::strncmp(sql, slot, std::strlen(slot)), 0);
      sql += std::strlen(slot);
      if (i != count) {
        ASSERT_EQ(std::strncmp(sql, ", ", 2), 0);
        sql += 2;
      }
      ASSERT_EQ(stmt.params()[i - 1].type, xSqlType_UInt);
      EXPECT_EQ(stmt.params()[i - 1].as.uinteger, i);
    }
    EXPECT_STREQ(sql, "");
  }
}

TEST(SqlEncode, OwnsFragmentsAndValuesAcrossGrowthAndMoves) {
  Statement   owner;
  xSqlRequest request{};
  {
    char prefix[] = "SELECT ";
    auto text     = Str::from_utf8(prefix);
    ASSERT_TRUE(text.is_ok());
    Statement stmt(*text);
    prefix[0] = 'X';

    char key[] = "k\xc3\xa9y";
    stmt.push_bind(key);
    key[0] = 'X';
    stmt.push(String::from_utf8_lossy(", "));
    char note[] = {'a', '\0', 'b'};
    auto view   = Str::from_utf8(note, sizeof(note));
    ASSERT_TRUE(view.is_ok());
    stmt.push_bind(*view);
    note[0] = 'X';

    auto comma = Str::from_utf8(", ");
    ASSERT_TRUE(comma.is_ok());
    stmt.push(*comma);
    stmt.push_bind(42);
    stmt.push(", ");
    uint8_t raw[] = {0xff, 0, 3};
    stmt.push_bind(Span<const uint8_t>(raw));
    raw[0] = 0;

    Statement moved(std::move(stmt));
    moved.push(", ");
    moved.push_bind(Bytes::from("\0\xff", 2));
    moved.push(", ");
    moved.push_bind(xpp::some(String::from_utf8_lossy("a longer temporary string")));
    moved.push(String::from_utf8_lossy(" AS title FROM records WHERE enabled = 1"));
    ASSERT_TRUE(moved.finish(Dialect::Sqlite).is_ok());
    request.sql    = moved.text();
    request.params = moved.params();
    request.count  = moved.count();
    owner          = std::move(moved);
  }

  ASSERT_EQ(request.sql, owner.text());
  ASSERT_EQ(request.params, owner.params());
  EXPECT_STREQ(request.sql,
               "SELECT ?1, ?2, ?3, ?4, ?5, ?6 AS title FROM records WHERE enabled = 1");
  ASSERT_EQ(request.count, 6u);
  expect_buffer(request.params[0], xSqlType_Text, "k\xc3\xa9y", 4);
  expect_buffer(request.params[1], xSqlType_Text, "a\0b", 3);
  ASSERT_EQ(request.params[2].type, xSqlType_Int);
  EXPECT_EQ(request.params[2].as.integer, 42);
  expect_buffer(request.params[3], xSqlType_Blob, "\xff\0\x03", 3);
  expect_buffer(request.params[4], xSqlType_Blob, "\0\xff", 2);
  expect_buffer(request.params[5], xSqlType_Text, "a longer temporary string", 25);
}

TEST(SqlEncode, PreservesNumericTypesAndRange) {
  Statement stmt(String::from_utf8_lossy("SELECT ?, ?, ?, ?, ?, ?, ?, ?"));
  stmt.bind(true);
  stmt.bind(INT64_MIN);
  stmt.bind(UINT64_MAX);
  stmt.bind(static_cast<int8_t>(-7));
  stmt.bind(xpp::some(static_cast<uint16_t>(65535)));
  stmt.bind(0.25f);
  stmt.bind(-1.5);
  stmt.bind(2.75L);
  ASSERT_TRUE(stmt.finish(Dialect::MySql).is_ok());
  EXPECT_STREQ(stmt.text(), "SELECT ?, ?, ?, ?, ?, ?, ?, ?");
  ASSERT_EQ(stmt.count(), 8u);
  const auto *params = stmt.params();
  ASSERT_EQ(params[0].type, xSqlType_Bool);
  EXPECT_TRUE(params[0].as.boolean);
  ASSERT_EQ(params[1].type, xSqlType_Int);
  EXPECT_EQ(params[1].as.integer, INT64_MIN);
  ASSERT_EQ(params[2].type, xSqlType_UInt);
  EXPECT_EQ(params[2].as.uinteger, UINT64_MAX);
  ASSERT_EQ(params[3].type, xSqlType_Int);
  EXPECT_EQ(params[3].as.integer, -7);
  ASSERT_EQ(params[4].type, xSqlType_UInt);
  EXPECT_EQ(params[4].as.uinteger, 65535u);
  for (size_t i = 5; i < stmt.count(); ++i)
    ASSERT_EQ(params[i].type, xSqlType_Real);
  EXPECT_DOUBLE_EQ(params[5].as.real, 0.25);
  EXPECT_DOUBLE_EQ(params[6].as.real, -1.5);
  EXPECT_DOUBLE_EQ(params[7].as.real, 2.75);
}

TEST(SqlEncode, EmptyBuffersRemainDistinctFromNull) {
  Statement stmt("SELECT ?, ?, ?, ?, ?, ?, ?, ?");
  stmt.bind(nullptr);
  stmt.bind(xpp::none);
  stmt.bind(Option<String>());
  stmt.bind(static_cast<const char *>(nullptr));
  stmt.bind("");
  stmt.bind(String());
  stmt.bind(Bytes());
  stmt.bind(Span<const uint8_t>());
  ASSERT_TRUE(stmt.finish(Dialect::MySql).is_ok());
  ASSERT_EQ(stmt.count(), 8u);
  for (size_t i = 0; i < 4; ++i)
    EXPECT_EQ(stmt.params()[i].type, xSqlType_Null);
  expect_buffer(stmt.params()[4], xSqlType_Text, "", 0);
  expect_buffer(stmt.params()[5], xSqlType_Text, "", 0);
  expect_buffer(stmt.params()[6], xSqlType_Blob, "", 0);
  expect_buffer(stmt.params()[7], xSqlType_Blob, "", 0);
}

TEST(SqlEncode, MixingNativeAndGeneratedSlotsFailsInEitherOrder) {
  Statement native("SELECT ?1, ");
  native.bind(1);
  native.push_bind(2);
  expect_error(native.finish(Dialect::Sqlite), ErrorKind::InvalidArgument);
  Statement generated("SELECT ");
  generated.push_bind(1);
  generated.push(", $2");
  generated.bind(2);
  expect_error(generated.finish(Dialect::Postgres), ErrorKind::InvalidArgument);
}

TEST(SqlEncode, RejectsEmptyNullInvalidUtf8AndEmbeddedNulInSql) {
  const auto invalid = ErrorKind::InvalidArgument;
  expect_error(Statement("").finish(Dialect::MySql), invalid);
  expect_error(Statement(nullptr).finish(Dialect::Sqlite), invalid);
  expect_error(Statement("\xc0\x80").finish(Dialect::Postgres), invalid);
  auto nul = Str::from_utf8("a\0b", 3);
  ASSERT_TRUE(nul.is_ok());
  expect_error(Statement(nul->to_string()).finish(Dialect::Sqlite), invalid);
  Statement stmt("SELECT ");
  stmt.push_bind(1);
  stmt.push(*nul);
  expect_error(stmt.finish(Dialect::Postgres), invalid);
  Statement missing("SELECT 1");
  missing.push(nullptr);
  expect_error(missing.finish(Dialect::MySql), invalid);
}

template <class T> void expect_encode_error(const T &value) {
  Statement stmt("SELECT ");
  stmt.push_bind(value);
  stmt.push(nullptr);
  expect_error(stmt.finish(Dialect::Sqlite), ErrorKind::Encode);
}

TEST(SqlEncode, RetainsFirstEncodingErrorUntilFinish) {
  expect_encode_error("\xed\xa0\x80");
  expect_encode_error(xpp::some("\xff"));
  expect_encode_error(Span<const uint8_t>(nullptr, 1));
  const uint8_t byte = 0;
  expect_encode_error(Span<const uint8_t>(&byte, SIZE_MAX));
  expect_encode_error(std::numeric_limits<double>::infinity());
  expect_encode_error(std::numeric_limits<float>::quiet_NaN());
}

} // namespace
