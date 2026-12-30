/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_ROW_H
#define XPP_SQL_ROW_H

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/option.h>
#include <xpp/result.h>
#include <xpp/serde/error.h>
#include <xpp/span.h>
#include <xpp/sql/error.h>
#include <xpp/string.h>
#include <xpp/vec.h>

#include <x/sql/driver.h>

namespace xpp {
namespace sql {
namespace _ {

inline bool valid_fields(const xSqlField *fields, size_t count) {
  return (!count || fields) && count <= PTRDIFF_MAX / sizeof(xSqlField);
}

// The serde map visitor and the two scalar entry points share the same conversions.
template <class T> using ColumnResult = xpp::Result<T, serde::Error>;

inline Error decode_error(serde::Error error) {
  const auto kind =
    error.kind == serde::ErrorKind::ResourceExhausted ? ErrorKind::OutOfMemory : ErrorKind::Decode;
  return Error(kind, std::move(error.message));
}

inline serde::Error invalid_column(const char *message) {
  return serde::error(serde::ErrorKind::InvalidValue, message);
}

inline ColumnResult<Vec<uint8_t>> copy_buffer(const void *data, size_t size, xSqlType type) {
  if ((!data && size) || size > PTRDIFF_MAX)
    return err(invalid_column("invalid SQL column buffer"));
  Span<const uint8_t> input(static_cast<const uint8_t *>(data), size);
  if (type == xSqlType_Text && Str::from_utf8(input).is_err())
    return err(invalid_column("invalid UTF-8 in SQL text"));
  Vec<uint8_t> bytes;
  if (bytes.try_extend_from_slice(input).is_err())
    return err(serde::error(serde::ErrorKind::ResourceExhausted, String()));
  return ok(std::move(bytes));
}

inline ColumnResult<String> copy_text(const void *data, size_t size) {
  auto bytes = copy_buffer(data, size, xSqlType_Text);
  if (!bytes) return err(std::move(bytes).unwrap_err());
  // copy_buffer validated the exact bytes before copying them.
  return ok(String::from_utf8_unchecked(std::move(*bytes)));
}

inline ColumnResult<String> column_name(const char *name) {
  if (!name) return err(invalid_column("missing SQL column name"));
  return copy_text(name, std::strlen(name));
}

template <class T, class Enable = void> struct ColumnDecoder;

template <class T>
struct ColumnDecoder<T, typename std::enable_if<std::is_integral<T>::value>::type> {
  static ColumnResult<T> read(const xSqlValue &value) {
    if (value.type != xSqlType_Int && value.type != xSqlType_UInt)
      return err(invalid_column("expected SQL integer"));

    // Compare negatives before converting the nonnegative range to uint64_t.
    if (value.type == xSqlType_Int && value.as.integer < 0) {
      if (value.as.integer < static_cast<int64_t>((std::numeric_limits<T>::min)()))
        return err(invalid_column("SQL integer out of range"));
      return ok(static_cast<T>(value.as.integer));
    }
    const uint64_t n =
      value.type == xSqlType_UInt ? value.as.uinteger : static_cast<uint64_t>(value.as.integer);
    if (n > static_cast<uint64_t>((std::numeric_limits<T>::max)()))
      return err(invalid_column("SQL integer out of range"));
    return ok(static_cast<T>(n));
  }
};

template <> struct ColumnDecoder<bool> {
  static ColumnResult<bool> read(const xSqlValue &value) {
    if (value.type == xSqlType_Bool) return ok(value.as.boolean);
    // SQLite represents booleans as integers.
    if (value.type == xSqlType_Int && (value.as.integer == 0 || value.as.integer == 1))
      return ok(value.as.integer == 1);
    if (value.type == xSqlType_UInt && value.as.uinteger <= 1) return ok(value.as.uinteger == 1);
    return err(invalid_column("expected SQL boolean or integer 0 or 1"));
  }
};

template <class T>
struct ColumnDecoder<T, typename std::enable_if<std::is_floating_point<T>::value>::type> {
  static ColumnResult<T> read(const xSqlValue &value) {
    if (value.type != xSqlType_Real) return err(invalid_column("expected SQL real"));
    const double magnitude = std::fabs(value.as.real);
    if (!std::isfinite(magnitude) || magnitude > (std::numeric_limits<T>::max)() ||
        (magnitude != 0 && magnitude < std::numeric_limits<T>::denorm_min()))
      return err(invalid_column("SQL real out of range"));
    return ok(static_cast<T>(value.as.real));
  }
};

template <> struct ColumnDecoder<String> {
  static ColumnResult<String> read(const xSqlValue &value) {
    if (value.type != xSqlType_Text) return err(invalid_column("expected SQL text"));
    return copy_text(value.as.data, value.size);
  }
};

template <> struct ColumnDecoder<Bytes> {
  static ColumnResult<Bytes> read(const xSqlValue &value) {
    if (value.type != xSqlType_Blob) return err(invalid_column("expected SQL blob"));
    auto bytes = copy_buffer(value.as.data, value.size, value.type);
    if (!bytes) return err(std::move(bytes).unwrap_err());
    return ok(Bytes::from(std::move(*bytes)));
  }
};

template <class T> struct ColumnDecoder<Option<T>> {
  static ColumnResult<Option<T>> read(const xSqlValue &value) {
    if (value.type == xSqlType_Null) return ok(Option<T>(none));
    auto decoded = ColumnDecoder<T>::read(value);
    if (!decoded) return err(std::move(decoded).unwrap_err());
    return ok(Option<T>(std::move(*decoded)));
  }
};

template <class T> ColumnResult<T> decode_column(const xSqlValue &value) {
  if (value.type == xSqlType_Null && !xpp::_::is_option<T>::value)
    return err(invalid_column("unexpected SQL NULL"));
  return ColumnDecoder<T>::read(value);
}

} // namespace _

/// An owned snapshot. Names, text and blobs survive the driver's next step.
class Row {
public:
  /// Copy a borrowed driver row before stepping or destroying its session.
  static Result<Row> copy(const xSqlField *fields, size_t count) {
    if (!_::valid_fields(fields, count))
      return err(Error(ErrorKind::InvalidArgument, "invalid SQL field array"));
    Row row;
    if (row.m_columns.try_reserve(count).is_err())
      return err(Error(ErrorKind::OutOfMemory, String()));
    for (size_t i = 0; i < count; ++i) {
      auto name = _::column_name(fields[i].name);
      if (!name) return err(_::decode_error(std::move(name).unwrap_err()));
      Column column{std::move(*name), fields[i].value, {}};
      auto  &value = column.value;
      if (value.type == xSqlType_Text || value.type == xSqlType_Blob) {
        auto bytes = _::copy_buffer(value.as.data, value.size, value.type);
        if (!bytes) return err(_::decode_error(std::move(bytes).unwrap_err()));
        column.buffer = std::move(*bytes);
        // Rebuild the view only while reading so row copies never alias another row.
        value.as.data = nullptr;
      } else if (value.type < xSqlType_Null || value.type > xSqlType_Real) {
        return err(Error(ErrorKind::Decode, "unknown SQL column type"));
      }
      row.m_columns.push_unchecked(std::move(column));
    }
    return ok(std::move(row));
  }

  /// Decode a zero-based column into an owned number, bool, String or Bytes.
  /// Only Option<T> accepts NULL. Integers 0 and 1 can also be read as bool.
  template <class T> Result<T> get(size_t index) const {
    if (index >= m_columns.len()) return err(Error(ErrorKind::Decode, "SQL column out of bounds"));
    const auto &column = m_columns[index];
    auto        value  = column.value;
    if (value.type == xSqlType_Text || value.type == xSqlType_Blob)
      value.as.data = column.buffer.data();
    return _::decode_column<T>(value).map_err(_::decode_error);
  }

  /// Match exactly one column by its case-sensitive UTF-8 name.
  template <class T> Result<T> get(Str name) const {
    size_t index = m_columns.len();
    for (size_t i = 0; i < m_columns.len(); ++i) {
      if (m_columns[i].name.as_str() != name) continue;
      if (index != m_columns.len()) return err(Error(ErrorKind::Decode, "ambiguous SQL column"));
      index = i;
    }
    if (index == m_columns.len()) return err(Error(ErrorKind::Decode, "missing SQL column"));
    return get<T>(index);
  }

  // Deduce the pointer type so the integer literal 0 selects the index overload.
  template <class T, class Name>
  typename std::enable_if<std::is_convertible<Name, const char *>::value, Result<T>>::type
  get(Name name) const {
    const char *key = name;
    if (!key) return err(Error(ErrorKind::InvalidArgument, "null SQL column name"));
    auto text = Str::from_utf8(key);
    if (!text) return err(Error(ErrorKind::InvalidArgument, "invalid UTF-8 in SQL column name"));
    return get<T>(*text);
  }

private:
  struct Column {
    String       name;
    xSqlValue    value;
    Vec<uint8_t> buffer;
  };

  Vec<Column> m_columns;
};

} // namespace sql
} // namespace xpp

#endif // XPP_SQL_ROW_H
