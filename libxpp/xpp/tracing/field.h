/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_FIELD_H
#define XPP_TRACING_FIELD_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <type_traits>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/panic.h>
#include <xpp/span.h>
#include <xpp/string.h>

namespace xpp {
namespace tracing {

enum class Level : uint8_t {
  Trace,
  Debug,
  Info,
  Warn,
  Error
};

inline const char *level_name(Level level) noexcept {
  switch (level) {
  case Level::Trace:
    return "TRACE";
  case Level::Debug:
    return "DEBUG";
  case Level::Info:
    return "INFO";
  case Level::Warn:
    return "WARN";
  case Level::Error:
    return "ERROR";
  }
  return "UNKNOWN";
}

/// A borrowed byte-length-delimited view. No allocation, UTF-8 validation,
/// or trailing NUL is required. Its storage is scoped to the tracing call.
class Text {
public:
  Text() noexcept : m_data(nullptr), m_size(0) {}
  Text(const char *data) noexcept : m_data(data), m_size(data ? std::strlen(data) : 0) {}
  Text(const char *data, size_t size) noexcept : m_data(data), m_size(size) {
    XPP_ASSERT(data || size == 0, "Text: null data with nonzero length");
  }
  Text(Str text) noexcept
      : m_data(reinterpret_cast<const char *>(text.as_bytes().data())), m_size(text.len()) {}
  Text(const String &text) noexcept : Text(text.as_str()) {}

  const char *data() const noexcept {
    return m_data;
  }
  size_t size() const noexcept {
    return m_size;
  }
  bool empty() const noexcept {
    return m_size == 0;
  }

  friend bool operator==(Text left, Text right) noexcept {
    if (left.m_size != right.m_size) return false;
    if (left.m_size == 0 || left.m_data == right.m_data) return true;
    return std::memcmp(left.m_data, right.m_data, left.m_size) == 0;
  }
  friend bool operator!=(Text left, Text right) noexcept {
    return !(left == right);
  }

private:
  const char *m_data;
  size_t      m_size;
};

enum class Kind : uint8_t {
  Null,
  Bool,
  I64,
  U64,
  F64,
  String,
  Bytes
};

class Value {
public:
  Value() noexcept : m_kind(Kind::Null) {}
  Value(std::nullptr_t) noexcept : m_kind(Kind::Null) {}
  Value(bool value) noexcept : m_kind(Kind::Bool) {
    m_storage.boolean = value;
  }

  template <class Integer, typename std::enable_if<
                             std::is_integral<Integer>::value && std::is_signed<Integer>::value &&
                               !std::is_same<typename std::remove_cv<Integer>::type, bool>::value,
                             int>::type = 0>
  Value(Integer value) noexcept : m_kind(Kind::I64) {
    static_assert(sizeof(Integer) <= sizeof(int64_t), "signed integer wider than i64");
    m_storage.i64 = static_cast<int64_t>(value);
  }

  template <class Integer, typename std::enable_if<
                             std::is_integral<Integer>::value && std::is_unsigned<Integer>::value &&
                               !std::is_same<typename std::remove_cv<Integer>::type, bool>::value,
                             int>::type = 0>
  Value(Integer value) noexcept : m_kind(Kind::U64) {
    static_assert(sizeof(Integer) <= sizeof(uint64_t), "unsigned integer wider than u64");
    m_storage.u64 = static_cast<uint64_t>(value);
  }

  template <class Floating,
            typename std::enable_if<std::is_floating_point<Floating>::value, int>::type = 0>
  Value(Floating value) noexcept : m_kind(Kind::F64) {
    m_storage.f64 = static_cast<double>(value);
  }

  Value(Text text) noexcept : m_kind(Kind::String), m_storage(text) {}
  Value(const char *text) noexcept : Value(Text(text)) {}
  Value(char *text) noexcept : Value(Text(text)) {}
  Value(Str text) noexcept : Value(Text(text)) {}
  Value(const String &text) noexcept : Value(Text(text)) {}
  Value(const xpp::Bytes &bytes) noexcept : Value(bytes.as_span()) {}
  Value(xpp::Span<const uint8_t> bytes) noexcept : m_kind(Kind::Bytes), m_storage(bytes) {}
  Value(xpp::Span<uint8_t> bytes) noexcept : Value(xpp::Span<const uint8_t>(bytes)) {}
  template <class Pointer, typename std::enable_if<std::is_pointer<Pointer>::value, int>::type = 0>
  Value(Pointer) = delete;

  Kind kind() const noexcept {
    return m_kind;
  }
  bool as_bool() const noexcept {
    XPP_ASSERT(m_kind == Kind::Bool, "Value::as_bool on non-bool value");
    return m_storage.boolean;
  }
  int64_t as_i64() const noexcept {
    XPP_ASSERT(m_kind == Kind::I64, "Value::as_i64 on non-i64 value");
    return m_storage.i64;
  }
  uint64_t as_u64() const noexcept {
    XPP_ASSERT(m_kind == Kind::U64, "Value::as_u64 on non-u64 value");
    return m_storage.u64;
  }
  double as_f64() const noexcept {
    XPP_ASSERT(m_kind == Kind::F64, "Value::as_f64 on non-f64 value");
    return m_storage.f64;
  }
  Text as_string() const noexcept {
    XPP_ASSERT(m_kind == Kind::String, "Value::as_string on non-string value");
    return m_storage.text;
  }
  xpp::Span<const uint8_t> as_bytes() const noexcept {
    XPP_ASSERT(m_kind == Kind::Bytes, "Value::as_bytes on non-bytes value");
    return m_storage.bytes;
  }

private:
  Kind m_kind;
  union Storage {
    bool                     boolean;
    int64_t                  i64;
    uint64_t                 u64;
    double                   f64;
    Text                     text;
    xpp::Span<const uint8_t> bytes;
    Storage() : u64(0) {}
    explicit Storage(Text value) : text(value) {}
    explicit Storage(xpp::Span<const uint8_t> value) : bytes(value) {}
  } m_storage;
};

struct Field {
  Text  key;
  Value value;

  Field() noexcept : key(), value() {}

  template <class T> Field(Text key_, T &&value_) : key(key_), value(std::forward<T>(value_)) {}
};

using Fields = xpp::Span<const Field>;

/// The initializer list is borrowed; do not retain beyond its full expression.
inline Fields fields(std::initializer_list<Field> list) noexcept {
  return Fields(list.begin(), list.size());
}

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_FIELD_H
