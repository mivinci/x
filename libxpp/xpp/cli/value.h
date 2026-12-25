/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_CLI_VALUE_H
#define XPP_CLI_VALUE_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/os_string.h>
#include <xpp/path.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace xpp {
namespace cli {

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

template <> struct Value<CString> {
  static bool read(const char *text, CString &out) {
    out = CString(text);
    return true;
  }
};

template <> struct Value<xpp::OsString> {
  static bool read(const char *text, xpp::OsString &out) {
#ifdef _WIN32
    // The byte cursor uses WTF-8 so that even isolated surrogates from wmain
    // round-trip. Value<String> continues to require strict UTF-8.
    const auto  *bytes = reinterpret_cast<const uint8_t *>(text);
    const size_t len   = std::strlen(text);
    if (xpp::_::validate_utf8(bytes, len, true) != SIZE_MAX) return false;
    Vec<OsChar> units(len);
    for (size_t pos = 0; pos < len;) {
      size_t consumed;
      xpp::_::push_wide(units, xpp::_::decode_one(bytes + pos, &consumed));
      pos += consumed;
    }
    out = xpp::OsString(std::move(units));
#else
    out = xpp::OsString(text);
#endif
    return true;
  }
};

template <> struct Value<xpp::PathBuf> {
  static bool read(const char *text, xpp::PathBuf &out) {
    xpp::OsString native;
    if (!Value<xpp::OsString>::read(text, native)) return false;
    out = xpp::PathBuf(std::move(native));
    return true;
  }
};

} // namespace cli
} // namespace xpp

#endif // XPP_CLI_VALUE_H
