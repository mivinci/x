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

#include <xpp/panic.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace xpp {
namespace _ {

// Own a NUL-terminated copy across calls into libx. Paths and other C input
// may contain arbitrary bytes, so this conversion imposes no UTF-8 policy.
inline Vec<char> copy_c_string(const char *data, size_t len) {
  XPP_ASSERT(len < SIZE_MAX && (data || !len), "invalid C string length");
  Vec<char> bytes(len + 1);
  bytes.resize(len + 1, '\0');
  if (len) std::memcpy(bytes.data(), data, len);
  return bytes;
}

inline Vec<char> copy_c_string(const char *text) {
  return text ? copy_c_string(text, std::strlen(text)) : Vec<char>();
}

inline Vec<char> copy_c_string(const String &text) {
  return copy_c_string(reinterpret_cast<const char *>(text.as_bytes().data()), text.len());
}

} // namespace _
} // namespace xpp

#endif // XPP_C_STRING_H
