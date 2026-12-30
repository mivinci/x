/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_ENCODE_H
#define XPP_SQL_ENCODE_H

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
#include <xpp/span.h>
#include <xpp/sql/error.h>
#include <xpp/string.h>
#include <xpp/vec.h>

#include <x/sql/driver.h>

namespace xpp {
namespace sql {
namespace _ {

enum class Dialect {
  Postgres,
  Sqlite,
  MySql
};

/// Owns a driver's SQL and arguments. Finish a query once before handing out
/// views. Moving the statement transfers the buffers backing those views.
class Statement {
public:
  Statement() = default;
  explicit Statement(const char *sql) {
    push(sql);
  }
  explicit Statement(Str sql) {
    push(sql);
  }
  explicit Statement(const String &sql) : Statement(sql.as_str()) {}

  Statement(const Statement &)            = delete;
  Statement &operator=(const Statement &) = delete;
  Statement(Statement &&)                 = default;
  Statement &operator=(Statement &&)      = default;

  void push(const char *sql) {
    if (m_error) return;
    if (!sql) return fail(ErrorKind::InvalidArgument, "null SQL text");
    append_sql(c_bytes(sql));
  }

  void push(Str sql) {
    if (m_error || sql.empty()) return;
    if (std::memchr(sql.as_bytes().data(), 0, sql.len()))
      return fail(ErrorKind::InvalidArgument, "NUL in SQL text");
    append_sql(sql.as_bytes());
  }

  void push(const String &sql) {
    push(sql.as_str());
  }

  /// Append the next native slot in driver order, regardless of its position in SQL.
  template <typename T> void bind(const T &value) {
    add(value, false);
  }

  /// Insert a dialect-specific placeholder here and append its argument.
  template <typename T> void push_bind(const T &value) {
    add(value, true);
  }

  Result<void> finish(Dialect dialect) {
    if (m_finished) return err(Error(ErrorKind::InvalidArgument, "SQL statement already rendered"));
    m_finished = true;
    if (!m_error && m_sql.empty()) fail(ErrorKind::InvalidArgument, "empty SQL text");
    if (!m_error && m_generated) render(dialect);
    if (m_error) {
      String message;
      auto   text = Str::from_utf8(m_error);
      if (text && message.try_push_str(*text).is_err()) m_error_kind = ErrorKind::OutOfMemory;
      return err(Error(m_error_kind, std::move(message)));
    }

    // Only nonempty text and blobs have a size. Resolve their pointers once,
    // after the last possible reallocation of the packed argument bytes.
    if (!m_bytes.empty()) {
      const uint8_t *next = m_bytes.data();
      for (auto &param : m_params) {
        if (!param.size) continue;
        param.as.data = next;
        next += param.size;
      }
    }
    return ok;
  }

  const char *text() const {
    return reinterpret_cast<const char *>(m_sql.data());
  }
  const xSqlValue *params() const {
    return m_params.data();
  }
  size_t count() const {
    return m_params.len();
  }

private:
  void fail(ErrorKind kind, const char *message = "") {
    m_error_kind = kind;
    m_error      = message;
  }

  static Span<const uint8_t> c_bytes(const char *text) {
    return {reinterpret_cast<const uint8_t *>(text), std::strlen(text)};
  }

  void append_sql(Span<const uint8_t> text) {
    if (text.empty()) return;
    if (Str::from_utf8(text).is_err())
      return fail(ErrorKind::InvalidArgument, "invalid UTF-8 in SQL text");
    // Reserve the terminator with large fragments to avoid growing twice.
    // Smaller appends use Vec's geometric growth.
    if (text.size() >= m_sql.capacity() && m_sql.try_reserve(text.size() + 1).is_err())
      return fail(ErrorKind::OutOfMemory);
    if (!m_sql.empty()) m_sql.pop();
    if (m_sql.try_extend_from_slice(text).is_err() || m_sql.try_push(0).is_err())
      fail(ErrorKind::OutOfMemory);
  }

  template <class T> void add(const T &value, bool generated) {
    if (m_error) return;
    if (count() && generated != m_generated)
      return fail(ErrorKind::InvalidArgument, "cannot mix bind and push_bind");
    xSqlValue param{};
    encode(param, value);
    if (m_error) return;
    m_generated = generated;
    if (generated) {
      // The old terminator becomes a marker. A leading slot needs both bytes.
      auto marker = m_sql.empty() ? m_sql.try_resize(2, 0) : m_sql.try_push(0);
      if (marker.is_err()) return fail(ErrorKind::OutOfMemory);
    }
    if (m_params.try_push(param).is_err()) fail(ErrorKind::OutOfMemory);
  }

  void render(Dialect dialect) {
    size_t read   = m_sql.len() - 1;
    size_t slot   = count();
    size_t digits = 0;
    if (dialect != Dialect::MySql) {
      // Every slot from 1, 10, 100, ... onward needs one more digit.
      for (size_t first = 1; first <= slot; first *= 10)
        digits += slot - first + 1;
    }
    if (digits > SIZE_MAX - m_sql.len() || m_sql.try_resize(m_sql.len() + digits, 0).is_err())
      return fail(ErrorKind::OutOfMemory);

    // Only generated slots contain NUL. Expand backwards so unread SQL stays
    // intact and the prefix never moves.
    size_t write = m_sql.len() - 1;
    while (slot) {
      uint8_t ch = m_sql[--read];
      if (ch == 0) {
        if (dialect != Dialect::MySql) {
          for (size_t n = slot; n; n /= 10)
            m_sql[--write] = static_cast<uint8_t>('0' + n % 10);
        }
        ch = dialect == Dialect::Postgres ? '$' : '?';
        --slot;
      }
      m_sql[--write] = ch;
    }
  }

  template <class T>
  typename std::enable_if<std::is_integral<T>::value>::type encode(xSqlValue &param, T value) {
    if (std::is_same<T, bool>::value) {
      param.type       = xSqlType_Bool;
      param.as.boolean = value;
    } else if (std::is_signed<T>::value) {
      param.type       = xSqlType_Int;
      param.as.integer = static_cast<int64_t>(value);
      if (static_cast<T>(param.as.integer) != value)
        fail(ErrorKind::Encode, "signed SQL integer out of range");
    } else {
      param.type        = xSqlType_UInt;
      param.as.uinteger = static_cast<uint64_t>(value);
      if (static_cast<T>(param.as.uinteger) != value)
        fail(ErrorKind::Encode, "unsigned SQL integer out of range");
    }
  }

  template <class T>
  typename std::enable_if<std::is_floating_point<T>::value>::type encode(xSqlValue &param,
                                                                         T          value) {
    const auto magnitude = std::fabs(value);
    if (!std::isfinite(value) || magnitude > (std::numeric_limits<double>::max)() ||
        (magnitude != 0 && magnitude < std::numeric_limits<double>::denorm_min()))
      return fail(ErrorKind::Encode, "SQL real out of range");
    param.type    = xSqlType_Real;
    param.as.real = static_cast<double>(value);
  }

  void buffer(xSqlValue &param, xSqlType type, Span<const uint8_t> bytes) {
    if ((!bytes.data() && !bytes.empty()) || bytes.size() > PTRDIFF_MAX)
      return fail(ErrorKind::Encode, "invalid SQL parameter buffer");
    if (type == xSqlType_Text && Str::from_utf8(bytes).is_err())
      return fail(ErrorKind::Encode, "invalid UTF-8 in SQL parameter");
    if (m_bytes.try_extend_from_slice(bytes).is_err()) return fail(ErrorKind::OutOfMemory);
    param.type    = type;
    param.size    = bytes.size();
    param.as.data = ""; // Drivers must distinguish empty text and blobs from NULL.
  }

  void encode(xSqlValue &param, const char *value) {
    if (!value) return encode(param, nullptr);
    buffer(param, xSqlType_Text, c_bytes(value));
  }
  void encode(xSqlValue &param, Str value) {
    buffer(param, xSqlType_Text, value.as_bytes());
  }
  void encode(xSqlValue &param, const String &value) {
    encode(param, value.as_str());
  }
  void encode(xSqlValue &param, Span<const uint8_t> value) {
    buffer(param, xSqlType_Blob, value);
  }
  void encode(xSqlValue &param, const Bytes &value) {
    encode(param, value.as_span());
  }
  void encode(xSqlValue &param, std::nullptr_t) {
    param.type = xSqlType_Null;
  }
  void encode(xSqlValue &param, None) {
    encode(param, nullptr);
  }
  template <class T> void encode(xSqlValue &param, const Option<T> &value) {
    if (!value) return encode(param, nullptr);
    encode(param, value.unwrap());
  }

  Vec<uint8_t>   m_sql;
  Vec<xSqlValue> m_params;
  Vec<uint8_t>   m_bytes;
  const char    *m_error      = nullptr;
  ErrorKind      m_error_kind = ErrorKind::InvalidArgument;
  bool           m_generated  = false;
  bool           m_finished   = false;
};

} // namespace _
} // namespace sql
} // namespace xpp

#endif // XPP_SQL_ENCODE_H
