/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_OS_STRING_H
#define XPP_OS_STRING_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <utility>

#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace xpp {

#ifdef _WIN32
using OsChar = wchar_t;
static_assert(sizeof(OsChar) == 2, "Windows paths use 16-bit code units");

namespace _ {

// Keep isolated surrogates distinguishable until the caller chooses how to handle them.
inline char32_t next_wide(Span<const OsChar> units, size_t &index) {
  char32_t cp = units[index++];
  if (cp >= 0xd800 && cp <= 0xdbff && index < units.size() && units[index] >= 0xdc00 &&
      units[index] <= 0xdfff)
    cp = 0x10000 + ((cp - 0xd800) << 10) + (units[index++] - 0xdc00);
  return cp;
}

inline void push_wide(Vec<OsChar> &units, char32_t cp) {
  if (cp > 0xffff) {
    cp -= 0x10000;
    units.push(static_cast<OsChar>(0xd800 + (cp >> 10)));
    cp = 0xdc00 + (cp & 0x3ff);
  }
  units.push(static_cast<OsChar>(cp));
}

} // namespace _
#else
using OsChar = char;
#endif

class OsString;

/// A borrowed sequence of native units. Interior NULs and non-Unicode input
/// survive copying and slicing. The view does not require a trailing NUL.
class OsStr {
public:
  OsStr() = default;
  explicit OsStr(Span<const OsChar> units) : m_units(units) {
    XPP_ASSERT(units.data() || units.empty(), "invalid native string buffer");
  }
  OsStr(const OsChar *data, size_t len) : OsStr(Span<const OsChar>(data, len)) {}
  explicit OsStr(const OsChar *text) {
    XPP_ASSERT(text, "OsStr requires a non-null pointer");
#ifdef _WIN32
    m_units = {text, std::wcslen(text)};
#else
    m_units = {text, std::strlen(text)};
#endif
  }

  Span<const OsChar> as_native() const noexcept {
    return m_units;
  }
  size_t len() const noexcept {
    return m_units.size();
  }
  bool empty() const noexcept {
    return m_units.empty();
  }
  bool contains_nul() const noexcept {
#ifdef _WIN32
    return !empty() && std::wmemchr(m_units.data(), 0, len());
#else
    return !empty() && std::memchr(m_units.data(), 0, len());
#endif
  }

  OsString to_owned() const;

  /// Strict conversion fails for non-UTF-8 bytes or an unpaired surrogate.
  Option<String> to_string() const {
#ifdef _WIN32
    return decode(false);
#else
    auto text = Str::from_utf8(m_units.data(), len());
    if (!text) return none;
    return some(text->to_string());
#endif
  }

  /// For display only. Replacement characters cannot round-trip a path.
  String to_string_lossy() const {
#ifdef _WIN32
    return decode(true).unwrap();
#else
    return String::from_utf8_lossy(m_units.data(), len());
#endif
  }

  bool operator==(OsStr other) const noexcept {
    return m_units == other.m_units;
  }
  bool operator!=(OsStr other) const noexcept {
    return !(*this == other);
  }

private:
#ifdef _WIN32
  Option<String> decode(bool lossy) const {
    String out(len());
    for (size_t i = 0; i < len();) {
      char32_t cp = _::next_wide(m_units, i);
      if (cp >= 0xd800 && cp <= 0xdfff) {
        if (!lossy) return none;
        cp = U'\uFFFD';
      }
      out.push(cp);
    }
    return some(std::move(out));
  }
#endif

  Span<const OsChar> m_units;
};

/// Owned native text. len() counts bytes on Unix and UTF-16 units on Windows.
class OsString {
public:
  OsString() = default;
  explicit OsString(Vec<OsChar> units) : m_units(std::move(units)) {}
  explicit OsString(OsStr text) {
    push(text);
  }
  explicit OsString(const OsChar *text) : OsString(OsStr(text)) {}
  OsString(const OsChar *data, size_t len) : OsString(OsStr(data, len)) {}

  static OsString from_str(Str text) {
#ifdef _WIN32
    Vec<OsChar> units(text.len());
    for (char32_t cp : text.chars())
      _::push_wide(units, cp);
    return OsString(std::move(units));
#else
    return OsString(reinterpret_cast<const char *>(text.as_bytes().data()), text.len());
#endif
  }

  static OsString from_string(const String &text) {
    return from_str(text.as_str());
  }

  size_t len() const noexcept {
    return m_units.len();
  }
  bool empty() const noexcept {
    return m_units.empty();
  }
  OsStr as_os_str() const & noexcept {
    return OsStr(m_units.data(), len());
  }
  OsStr as_os_str() const && = delete;

  Span<const OsChar> as_native() const & noexcept {
    return as_os_str().as_native();
  }
  Span<const OsChar> as_native() const && = delete;

  Vec<OsChar> into_native() && noexcept {
    return std::move(m_units);
  }
  Option<String> to_string() const {
    return as_os_str().to_string();
  }
  String to_string_lossy() const {
    return as_os_str().to_string_lossy();
  }
  void push(OsStr text) {
    m_units.extend_from_slice(text.as_native());
  }

  bool operator==(const OsString &other) const noexcept {
    return as_os_str() == other.as_os_str();
  }
  bool operator!=(const OsString &other) const noexcept {
    return !(*this == other);
  }

private:
  Vec<OsChar> m_units;
};

inline OsString OsStr::to_owned() const {
  return OsString(*this);
}

} // namespace xpp

#endif // XPP_OS_STRING_H
