/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_DECODE_H
#define XPP_SQL_DECODE_H

#include <cstddef>
#include <cstring>
#include <utility>

#include <xpp/option.h>
#include <xpp/result.h>
#include <xpp/serde/serde.h>
#include <xpp/sql/error.h>
#include <xpp/sql/row.h>
#include <xpp/string.h>
#include <xpp/void.h>

#include <x/sql/driver.h>

namespace xpp {
namespace sql {
namespace _ {

// Borrow the driver's fields only for the synchronous visit. XPP_SERDE handles
// renames, defaults and missing keys. A present NULL still visits next_value.
class RowDeserializer {
public:
  class MapAccess {
  public:
    MapAccess(const xSqlField *fields, size_t count) : m_fields(fields), m_count(count) {}

    ColumnResult<Option<String>> next_key() {
      if (m_index == m_count) return ok(Option<String>(none));
      auto key = column_name(m_fields[m_index].name);
      if (!key) return err(std::move(key).unwrap_err());
      m_pending = true;
      return ok(Option<String>(std::move(*key)));
    }

    template <class T> ColumnResult<T> next_value() {
      if (!m_pending) return err(invalid_column("SQL value requested without a column name"));
      const auto &field = m_fields[m_index];
      // A second matching key would silently overwrite the first assignment.
      for (size_t i = 0; i < m_index; ++i) {
        if (std::strcmp(m_fields[i].name, field.name) == 0)
          return err(invalid_column("ambiguous SQL column"));
      }
      m_pending = false;
      ++m_index;
      return decode_column<T>(field.value);
    }

    ColumnResult<Void> next_value_ignored() {
      if (!m_pending) return err(invalid_column("SQL value skipped without a column name"));
      m_pending = false;
      ++m_index;
      return ok(Void{});
    }

  private:
    const xSqlField *m_fields;
    size_t           m_count;
    size_t           m_index   = 0;
    bool             m_pending = false;
  };

  RowDeserializer(const xSqlField *fields, size_t count) : m_map(fields, count) {}

  template <class Visitor>
  auto deserialize_struct(const char *, const char *const *, size_t, Visitor &&visitor)
    -> decltype(visitor.visit_map(std::declval<MapAccess &>())) {
    return visitor.visit_map(m_map);
  }

private:
  MapAccess m_map;
};

template <class T> Result<T> decode_row(const xSqlField *fields, size_t count) {
  if (!valid_fields(fields, count))
    return err(Error(ErrorKind::InvalidArgument, "invalid SQL field array"));
  RowDeserializer deserializer(fields, count);
  return serde::deserialize<T>(deserializer).map_err(decode_error);
}

template <> inline Result<Row> decode_row<Row>(const xSqlField *fields, size_t count) {
  return Row::copy(fields, count);
}

template <class T> Result<T> decode_scalar(const xSqlField *fields, size_t count) {
  if (!count) return err(Error(ErrorKind::Decode, "missing SQL scalar column"));
  if (!valid_fields(fields, count))
    return err(Error(ErrorKind::InvalidArgument, "invalid SQL field array"));
  return decode_column<T>(fields[0].value).map_err(decode_error);
}

} // namespace _
} // namespace sql
} // namespace xpp

#endif // XPP_SQL_DECODE_H
