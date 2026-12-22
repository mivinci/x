/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_HTTP_VERSION_H
#define XPP_HTTP_VERSION_H

#include <x/http/client.h>

namespace xpp {
namespace http {

namespace Version {

enum class Value : unsigned char {
  Unknown,
  H1,
  H2,
  H3,
};

constexpr Value Unknown = Value::Unknown;
constexpr Value H1      = Value::H1;
constexpr Value H2      = Value::H2;
constexpr Value H3      = Value::H3;

} // namespace Version

namespace _ {

/// Convert the C layer's negotiated protocol to the public C++ value.
inline Version::Value negotiated_version(xHttpVersion version) noexcept {
  switch (version) {
  case xHttpVersion_H1:
    return Version::H1;
  case xHttpVersion_H2:
    return Version::H2;
  case xHttpVersion_H3:
    return Version::H3;
  default:
    return Version::Unknown;
  }
}

} // namespace _

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_VERSION_H
