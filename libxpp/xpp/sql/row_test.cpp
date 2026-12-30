/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "row.h"

#include <cstddef>
#include <cstdint>
#include <limits>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/option.h>
#include <xpp/serde/macros.h>
#include <xpp/sql/decode.h>
#include <xpp/sql/error.h>
#include <xpp/string.h>

#include <x/sql/driver.h>

struct SqlAccount {
  uint64_t                 id;
  xpp::String              name;
  xpp::Option<xpp::String> email;
  bool                     active;
  double                   balance;
  xpp::Bytes               avatar;
  int32_t                  version;
  int32_t                  local;
};
XPP_SERDE(SqlAccount, (id), (name, XPP_FIELD_RENAME(name, "display_name")), (email), (active),
          (balance), (avatar), (version, XPP_FIELD_DEFAULT(version, 7)),
          (local, XPP_FIELD_SKIP(local)))

struct SqlNote {
  xpp::Option<xpp::String> note;
};
XPP_SERDE(SqlNote, (note))

namespace {

using xpp::Bytes;
using xpp::Option;
using xpp::Str;
using xpp::String;
using xpp::sql::ErrorKind;
using xpp::sql::Result;
using xpp::sql::Row;
using xpp::sql::_::decode_row;
using xpp::sql::_::decode_scalar;

xSqlField integer(const char *name, int64_t n) {
  xSqlField field{name, {}};
  field.value.type       = xSqlType_Int;
  field.value.as.integer = n;
  return field;
}

xSqlField unsigned_integer(const char *name, uint64_t n) {
  xSqlField field{name, {}};
  field.value.type        = xSqlType_UInt;
  field.value.as.uinteger = n;
  return field;
}

xSqlField real(const char *name, double n) {
  xSqlField field{name, {}};
  field.value.type    = xSqlType_Real;
  field.value.as.real = n;
  return field;
}

xSqlField buffer(const char *name, xSqlType type, const void *data, size_t size) {
  xSqlField field{name, {}};
  field.value.type    = type;
  field.value.as.data = data;
  field.value.size    = size;
  return field;
}

template <class T> void expect_decode_error(const Result<T> &result) {
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), ErrorKind::Decode);
  EXPECT_FALSE(result.unwrap_err().message().empty());
}

TEST(SqlRow, OwnsNamesAndBuffersAcrossDriverReuseAndRowCopies) {
  char      name[]   = "title";
  char      text[]   = {'a', '\0', 'b'};
  uint8_t   blob[]   = {0xff, 0, 4};
  xSqlField fields[] = {integer("id", 42), buffer(name, xSqlType_Text, text, sizeof(text)),
                        buffer("data", xSqlType_Blob, blob, sizeof(blob))};
  auto      snapshot = decode_row<Row>(fields, 3);
  ASSERT_TRUE(snapshot.is_ok());
  name[0]                    = 'x';
  text[0]                    = 'y';
  blob[0]                    = 0;
  fields[0].value.as.integer = -1;

  Row row             = *snapshot;
  *snapshot           = Row();
  const char *key     = "data";
  auto        id      = row.get<int>(0);
  auto        title   = row.get<String>("title");
  auto        data    = row.get<Bytes>(key);
  auto        id_name = Str::from_utf8("id");
  ASSERT_TRUE(id_name.is_ok());
  auto named = row.get<int64_t>(*id_name);
  row        = Row();

  ASSERT_TRUE(id.is_ok());
  EXPECT_EQ(*id, 42);
  ASSERT_TRUE(named.is_ok());
  EXPECT_EQ(*named, 42);
  ASSERT_TRUE(title.is_ok());
  ASSERT_EQ(title->len(), 3u);
  EXPECT_EQ(title->as_bytes()[0], 'a');
  EXPECT_EQ(title->as_bytes()[1], 0);
  EXPECT_EQ(title->as_bytes()[2], 'b');
  ASSERT_TRUE(data.is_ok());
  EXPECT_EQ(*data, Bytes::from("\xff\0\x04", 3));
}

TEST(SqlRow, ReorderedNativeColumnsUseSerdeNamesDefaultsAndSkips) {
  char      name[]   = "Zo\xc3\xab";
  uint8_t   blob[]   = {0, 0xff};
  xSqlField fields[] = {buffer("avatar", xSqlType_Blob, blob, sizeof(blob)),
                        integer("active", 1),
                        {"email", {}},
                        real("balance", 1.25),
                        integer("extra", -1),
                        unsigned_integer("id", UINT64_MAX),
                        buffer("display_name", xSqlType_Text, name, sizeof(name) - 1),
                        integer("local", 99)};
  auto      account  = decode_row<SqlAccount>(fields, 8);
  ASSERT_TRUE(account.is_ok());
  name[0] = 'X';
  blob[1] = 0;
  EXPECT_EQ(account->id, UINT64_MAX);
  EXPECT_EQ(account->name, "Zo\xc3\xab");
  EXPECT_TRUE(account->email.is_none());
  EXPECT_TRUE(account->active);
  EXPECT_DOUBLE_EQ(account->balance, 1.25);
  EXPECT_EQ(account->avatar, Bytes::from("\0\xff", 2));
  EXPECT_EQ(account->version, 7);
  EXPECT_EQ(account->local, 0);
}

TEST(SqlRow, NullableRequiresAPresentColumnAndPreservesEmptyValues) {
  xSqlField fields[] = {{"note", {}},
                        buffer("empty", xSqlType_Text, nullptr, 0),
                        buffer("data", xSqlType_Blob, nullptr, 0)};
  auto      note     = decode_row<SqlNote>(fields, 3);
  ASSERT_TRUE(note.is_ok());
  EXPECT_TRUE(note->note.is_none());
  auto missing = decode_row<SqlNote>(fields + 1, 2);
  ASSERT_TRUE(missing.is_err());
  EXPECT_EQ(missing.unwrap_err().kind(), ErrorKind::Decode);
  EXPECT_TRUE(missing.unwrap_err().message().to_string().contains("note"));

  auto row = Row::copy(fields, 3);
  ASSERT_TRUE(row.is_ok());
  auto null_text  = row->get<Option<String>>("note");
  auto empty_text = row->get<Option<String>>("empty");
  auto empty_blob = row->get<Option<Bytes>>("data");
  ASSERT_TRUE(null_text.is_ok());
  EXPECT_TRUE(null_text->is_none());
  ASSERT_TRUE(empty_text.is_ok() && empty_text->is_some());
  EXPECT_TRUE(empty_text->unwrap().empty());
  ASSERT_TRUE(empty_blob.is_ok() && empty_blob->is_some());
  EXPECT_TRUE(empty_blob->unwrap().empty());
  expect_decode_error(row->get<String>("note"));
  expect_decode_error(row->get<Option<String>>("missing"));
  expect_decode_error(row->get<Option<String>>(3));
  expect_decode_error(row->get<int>(SIZE_MAX));
}

TEST(SqlRow, ScalarReadsOnlyTheFirstColumnAndOwnsNullableValues) {
  char      text[]    = "hi";
  uint8_t   blob[]    = {4, 0, 8};
  xSqlField fields[]  = {{"v", {}}, integer("v", 3)};
  auto      null_blob = decode_scalar<Option<Bytes>>(fields, 2);
  ASSERT_TRUE(null_blob.is_ok());
  EXPECT_TRUE(null_blob->is_none());
  expect_decode_error(decode_scalar<Bytes>(fields, 2));
  fields[0]  = buffer("v", xSqlType_Text, text, 2);
  auto title = decode_scalar<Option<String>>(fields, 2);
  fields[0]  = buffer("v", xSqlType_Blob, blob, 3);
  auto data  = decode_scalar<Bytes>(fields, 2);
  text[0]    = 'x';
  blob[2]    = 9;
  ASSERT_TRUE(title.is_ok() && title->is_some());
  EXPECT_EQ(title->unwrap(), "hi");
  ASSERT_TRUE(data.is_ok());
  EXPECT_EQ(*data, Bytes::from("\x04\0\x08", 3));
  expect_decode_error(decode_scalar<Option<String>>(fields, 2));
}

TEST(SqlRow, AmbiguousNamesFailButIndicesStillWork) {
  xSqlField fields[] = {buffer("note", xSqlType_Text, "a", 1), {"note", {}}};
  auto      row      = Row::copy(fields, 2);
  ASSERT_TRUE(row.is_ok());
  auto first = row->get<String>(0);
  ASSERT_TRUE(first.is_ok());
  EXPECT_EQ(*first, "a");
  auto last = row->get<Option<String>>(1);
  ASSERT_TRUE(last.is_ok());
  EXPECT_TRUE(last->is_none());
  expect_decode_error(row->get<Option<String>>("note"));
  expect_decode_error(decode_row<SqlNote>(fields, 2));
}

TEST(SqlRow, ChecksSignedAndUnsignedLimitsBeforeConversion) {
  auto field = integer("n", INT64_MIN);
  auto min   = decode_scalar<int64_t>(&field, 1);
  ASSERT_TRUE(min.is_ok());
  EXPECT_EQ(*min, INT64_MIN);
  expect_decode_error(decode_scalar<uint64_t>(&field, 1));
  expect_decode_error(decode_scalar<int32_t>(&field, 1));
  field.value.as.integer = -128;
  auto small             = decode_scalar<int8_t>(&field, 1);
  ASSERT_TRUE(small.is_ok());
  EXPECT_EQ(*small, -128);
  field.value.as.integer = 256;
  expect_decode_error(decode_scalar<Option<uint8_t>>(&field, 1));
  field = unsigned_integer("n", UINT64_MAX);
  expect_decode_error(decode_scalar<int64_t>(&field, 1));
  expect_decode_error(decode_scalar<uint32_t>(&field, 1));
  field.value.as.uinteger = INT32_MAX;
  auto max                = decode_scalar<int32_t>(&field, 1);
  ASSERT_TRUE(max.is_ok());
  EXPECT_EQ(*max, INT32_MAX);
}

TEST(SqlRow, RestrictsBooleansRealsAndColumnTypes) {
  auto field = integer("note", 0);
  auto zero  = decode_scalar<bool>(&field, 1);
  ASSERT_TRUE(zero.is_ok());
  EXPECT_FALSE(*zero);
  field.value.as.integer = 2;
  expect_decode_error(decode_scalar<bool>(&field, 1));
  expect_decode_error(decode_row<SqlNote>(&field, 1));
  field = unsigned_integer("note", UINT64_MAX);
  expect_decode_error(decode_scalar<bool>(&field, 1));
  field.value.type       = xSqlType_Bool;
  field.value.as.boolean = true;
  auto flag              = decode_scalar<bool>(&field, 1);
  ASSERT_TRUE(flag.is_ok());
  EXPECT_TRUE(*flag);
  field     = real("note", 0.5);
  auto half = decode_scalar<float>(&field, 1);
  ASSERT_TRUE(half.is_ok());
  EXPECT_FLOAT_EQ(*half, 0.5f);
  expect_decode_error(decode_scalar<int>(&field, 1));
  field.value.as.real = (std::numeric_limits<double>::max)();
  expect_decode_error(decode_scalar<float>(&field, 1));
  field.value.as.real = std::numeric_limits<double>::min();
  expect_decode_error(decode_scalar<float>(&field, 1));
  field.value.as.real = std::numeric_limits<double>::infinity();
  expect_decode_error(decode_scalar<double>(&field, 1));
  field = buffer("note", xSqlType_Text, "42", 2);
  expect_decode_error(decode_scalar<int>(&field, 1));
  expect_decode_error(decode_scalar<Bytes>(&field, 1));
}

TEST(SqlRow, RejectsInvalidUtf8AndMalformedDriverBuffers) {
  auto field = buffer("note", xSqlType_Text, "\xc0\x80", 2);
  expect_decode_error(Row::copy(&field, 1));
  expect_decode_error(decode_row<SqlNote>(&field, 1));
  expect_decode_error(decode_scalar<String>(&field, 1));
  field = buffer("\xff", xSqlType_Text, "abc", 3);
  expect_decode_error(Row::copy(&field, 1));
  expect_decode_error(decode_row<SqlNote>(&field, 1));
  field = buffer("note", xSqlType_Blob, nullptr, 1);
  expect_decode_error(Row::copy(&field, 1));
  expect_decode_error(decode_scalar<Bytes>(&field, 1));
  field = buffer("note", xSqlType_Text, "x", SIZE_MAX);
  expect_decode_error(decode_scalar<String>(&field, 1));
  field = integer(nullptr, 1);
  expect_decode_error(Row::copy(&field, 1));
  expect_decode_error(decode_row<SqlNote>(&field, 1));
  field            = integer("note", 1);
  field.value.type = -1;
  expect_decode_error(Row::copy(&field, 1));
}

template <class T> void expect_invalid_argument(const Result<T> &result) {
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), ErrorKind::InvalidArgument);
}

TEST(SqlRow, EmptyAndInvalidFieldArraysAreDistinct) {
  auto empty = Row::copy(nullptr, 0);
  ASSERT_TRUE(empty.is_ok());
  expect_decode_error(empty->get<int>(0));
  expect_decode_error(decode_scalar<Option<int>>(nullptr, 0));
  expect_decode_error(decode_row<SqlNote>(nullptr, 0));
  expect_invalid_argument(Row::copy(nullptr, 1));
  expect_invalid_argument(decode_row<SqlNote>(nullptr, 1));
  expect_invalid_argument(decode_scalar<int>(nullptr, 1));
  auto field = integer("id", 1);
  expect_invalid_argument(Row::copy(&field, SIZE_MAX));
  expect_invalid_argument(decode_row<SqlNote>(&field, SIZE_MAX));
  expect_invalid_argument(decode_scalar<int>(&field, SIZE_MAX));
  expect_invalid_argument(empty->get<int>(nullptr));
  expect_invalid_argument(empty->get<int>("\xff"));
}

} // namespace
