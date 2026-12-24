/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_CLI_VALUE_H
#define XPP_CLI_VALUE_H

#include <cstddef>
#include <limits>
#include <type_traits>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace xpp {
namespace cli {

/** An owned, NUL-terminated argv value, including non-UTF-8 path bytes. */
class OsString {
public:
  OsString() = default;
  explicit OsString(const char *text) : m_bytes(xpp::_::copy_c_string(text)) {}

  const char *c_str() const noexcept {
    return m_bytes.empty() ? "" : m_bytes.data();
  }

  size_t len() const noexcept {
    return m_bytes.empty() ? 0 : m_bytes.len() - 1;
  }

private:
  Vec<char> m_bytes;
};

/**
 * Specialize Value<T> to parse a single word. The input is borrowed for
 * the duration of read(). Store an owned value in out and return true on
 * success, or return false to report an invalid argument.
 */
template <class T, class Enable = void> struct Value {
  static_assert(sizeof(T) == 0, "provide xpp::cli::Value<T>::read for this argument type");
};

namespace _ {

template <class T>
struct IsNumber
    : std::integral_constant<bool, std::is_unsigned<T>::value && !std::is_same<T, bool>::value> {};

} // namespace _

template <class T> struct Value<T, typename std::enable_if<_::IsNumber<T>::value>::type> {
  static bool read(const char *text, T &out) {
    if (!*text) return false;
    T value = 0;
    for (; *text; ++text) {
      if (*text < '0' || *text > '9') return false;
      const unsigned digit = *text - '0';
      if (value > ((std::numeric_limits<T>::max)() - digit) / 10) return false;
      value = static_cast<T>(value * 10 + digit);
    }
    out = value;
    return true;
  }
};

template <> struct Value<String> {
  static bool read(const char *text, String &out) {
    auto value = String::from_utf8(text);
    if (!value) return false;
    out = std::move(*value);
    return true;
  }
};

template <> struct Value<OsString> {
  static bool read(const char *text, OsString &out) {
    out = OsString(text);
    return true;
  }
};

} // namespace cli
} // namespace xpp

#endif // XPP_CLI_VALUE_H
