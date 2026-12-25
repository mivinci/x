/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_C_STRING_H
#define XPP_C_STRING_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/result.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace xpp {

/// Byte offset of an unexpected NUL, or the end of an unterminated buffer.
struct NulError {
  enum class Kind {
    InteriorNul,
    MissingTerminator
  };
  Kind   kind;
  size_t position;
};

class CString;

/// Borrow an immutable C string. The terminator is excluded from len().
class CStr {
public:
  CStr() = default;

  /// The caller supplies a valid NUL-terminated string.
  explicit CStr(const char *text) : m_data(text) {
    XPP_ASSERT(text, "CStr requires a non-null pointer");
    m_len = std::strlen(text);
  }

  /// Validate the entire buffer, including the required final NUL.
  static Result<CStr, NulError> from_bytes_with_nul(const char *data, size_t size) {
    XPP_ASSERT(data || !size, "invalid C string buffer");
    const auto *nul = size ? static_cast<const char *>(std::memchr(data, 0, size)) : nullptr;
    if (!nul) return err(NulError{NulError::Kind::MissingTerminator, size});
    const size_t len = static_cast<size_t>(nul - data);
    if (len != size - 1) return err(NulError{NulError::Kind::InteriorNul, len});
    return ok(CStr(data, len));
  }

  static Result<CStr, NulError> from_bytes_with_nul(Span<const uint8_t> bytes) {
    return from_bytes_with_nul(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  }

  const char *c_str() const noexcept {
    return m_data;
  }
  size_t len() const noexcept {
    return m_len;
  }
  bool empty() const noexcept {
    return !m_len;
  }
  Span<const uint8_t> as_bytes() const noexcept {
    return {reinterpret_cast<const uint8_t *>(m_data), m_len};
  }
  Span<const uint8_t> as_bytes_with_nul() const noexcept {
    return {reinterpret_cast<const uint8_t *>(m_data), m_len + 1};
  }
  Option<Str> to_str() const {
    return Str::from_utf8(as_bytes()).ok();
  }
  CString to_owned() const;

  bool operator==(CStr other) const noexcept {
    return m_len == other.m_len && std::memcmp(m_data, other.m_data, m_len) == 0;
  }
  bool operator!=(CStr other) const noexcept {
    return !(*this == other);
  }

private:
  friend class CString;
  CStr(const char *data, size_t len) : m_data(data), m_len(len) {}
  const char *m_data = "";
  size_t      m_len  = 0;
};

/// Own a C string with exactly one trailing NUL. The bytes may be non-UTF-8.
class CString {
public:
  CString() = default;
  /// A null pointer initializes an empty owner.
  explicit CString(const char *text) : CString(CStr(text ? text : "")) {}
  explicit CString(CStr text) : CString(text.c_str(), text.len()) {}

  /// Copy a payload of known length, rejecting NUL anywhere in the payload.
  static Result<CString, NulError> from_bytes(const char *data, size_t len) {
    XPP_ASSERT(len < SIZE_MAX && (data || !len), "invalid C string length");
    if (len) {
      const auto *nul = static_cast<const char *>(std::memchr(data, 0, len));
      if (nul) return err(NulError{NulError::Kind::InteriorNul, static_cast<size_t>(nul - data)});
    }
    return ok(CString(data, len));
  }

  static Result<CString, NulError> from_bytes(Span<const uint8_t> bytes) {
    return from_bytes(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  }

  static Result<CString, NulError> from_str(Str text) {
    return from_bytes(text.as_bytes());
  }

  static Result<CString, NulError> from_string(const String &text) {
    return from_bytes(text.as_bytes());
  }

  const char *c_str() const noexcept {
    return m_bytes.empty() ? "" : m_bytes.data();
  }
  size_t len() const noexcept {
    return m_bytes.empty() ? 0 : m_bytes.len() - 1;
  }
  bool empty() const noexcept {
    return len() == 0;
  }
  CStr as_c_str() const & noexcept {
    return CStr(c_str(), len());
  }
  CStr as_c_str() const && = delete;

  Span<const uint8_t> as_bytes() const & noexcept {
    return as_c_str().as_bytes();
  }
  Span<const uint8_t> as_bytes() const && = delete;
  Span<const uint8_t> as_bytes_with_nul() const & noexcept {
    return as_c_str().as_bytes_with_nul();
  }
  Span<const uint8_t> as_bytes_with_nul() const && = delete;

  Option<Str> to_str() const & {
    return as_c_str().to_str();
  }
  Option<Str> to_str() const && = delete;

  bool operator==(const CString &other) const noexcept {
    return as_c_str() == other.as_c_str();
  }
  bool operator!=(const CString &other) const noexcept {
    return !(*this == other);
  }

private:
  CString(const char *data, size_t len) {
    if (len) {
      m_bytes.reserve(len + 1);
      m_bytes.extend_from_slice(Span<const char>(data, len));
      m_bytes.push('\0');
    }
  }

  Vec<char> m_bytes;
};

inline CString CStr::to_owned() const {
  return CString(*this);
}

namespace _ {

// Several libx options distinguish an absent pointer from an empty string.
inline Option<CString> optional_c_string(const char *text) {
  if (!text) return none;
  return some(CString(text));
}

inline const char *c_str(const Option<CString> &text) noexcept {
  return text ? text.unwrap().c_str() : nullptr;
}

} // namespace _
} // namespace xpp

#endif // XPP_C_STRING_H
