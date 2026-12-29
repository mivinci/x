/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_GRPC_PROTOCOL_H
#define XPP_GRPC_PROTOCOL_H

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/compiler.h>
#include <xpp/grpc/status.h>
#include <xpp/http/header.h>
#include <xpp/http/method.h>
#include <xpp/option.h>
#include <xpp/result.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/vec.h>

#include <x/base/hex.h>
#include <x/http/field.h>

namespace xpp {
namespace grpc {
namespace _ {

/// Match the media type, including a nonempty +codec suffix and optional parameters.
inline bool is_grpc_content_type(const String &value, bool protobuf_only = false) {
  static const char kType[] = "application/grpc";
  auto              bytes   = value.as_bytes();
  while (!bytes.empty() && (bytes.front() == ' ' || bytes.front() == '\t'))
    bytes = bytes.subspan(1);
  const size_t len  = sizeof(kType) - 1;
  const char  *type = reinterpret_cast<const char *>(bytes.data());
  if (bytes.size() < len || !http::_::eq_ci_ascii(type, len, kType)) return false;

  size_t end = len;
  while (end < bytes.size() && type[end] != ';')
    ++end;
  while (end > len && (type[end - 1] == ' ' || type[end - 1] == '\t'))
    --end;
  if (end == len) return true;
  if (type[len] != '+') return false;
  auto   suffix = type + len + 1;
  size_t size   = end - len - 1;
  // A codec suffix and an HTTP field name have the same token grammar.
  return protobuf_only ? http::_::eq_ci_ascii(suffix, size, "proto")
                       : xHttpValidFieldName(suffix, size);
}

// Use the client-side HTTP mapping when there is no single usable grpc-status.
inline Code http_fallback(unsigned http_status) {
  switch (http_status) {
  case 400:
    return Code::Internal;
  case 401:
    return Code::Unauthenticated;
  case 403:
    return Code::PermissionDenied;
  case 404:
    return Code::Unimplemented;
  case 429:
  case 502:
  case 503:
  case 504:
    return Code::Unavailable;
  default:
    return Code::Unknown;
  }
}

inline String encode_status_message(const String &message) {
  static const char kHex[] = "0123456789ABCDEF";
  const auto        bytes  = message.as_bytes();
  // Encode spaces too, since the HTTP/2 trailer writer rejects them at either edge.
  const auto escape  = [](uint8_t c) { return c <= ' ' || c > '~' || c == '%'; };
  size_t     escapes = 0;
  for (uint8_t c : bytes) {
    if (escape(c)) ++escapes;
  }
  if (escapes == 0) return message;
  String encoded(bytes.size() + 2 * escapes);
  for (uint8_t c : bytes) {
    if (escape(c)) {
      encoded.push('%');
      encoded.push(kHex[c >> 4]);
      encoded.push(kHex[c & 15]);
    } else {
      encoded.push(c);
    }
  }
  return encoded;
}

inline String decode_status_message(const String &message) {
  if (!message.contains("%")) return message;
  const auto   bytes = message.as_bytes();
  Vec<uint8_t> decoded(bytes.size());
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (bytes[i] == '%' && bytes.size() - i >= 3) {
      uint8_t byte;
      size_t  len = 1;
      if (xHexDecode(reinterpret_cast<const char *>(bytes.data() + i + 1), 2, &byte, &len) == 0) {
        decoded.push(byte);
        i += 2;
        continue;
      }
    }
    // Keep a malformed escape verbatim and continue decoding the rest.
    decoded.push(bytes[i]);
  }
  auto text = String::from_utf8(std::move(decoded));
  XPP_IF_OK(valid, text) {
    return std::move(*valid);
  }
  auto invalid = std::move(text).unwrap_err().into_bytes();
  return String::from_utf8_lossy(invalid.as_span());
}

/// Replace the status fields while preserving the order of other repeated fields.
inline void write_status(http::HeaderMap &out, const Status &status) {
  out.retain([](const String &key, const String &) {
    return key != "grpc-status" && key != "grpc-message";
  });
  if (status.is_ok()) {
    out.insert("grpc-status", "0");
  } else {
    char code[12];
    std::snprintf(code, sizeof(code), "%d", static_cast<int>(status.code()));
    out.insert("grpc-status", code);
  }
  if (!status.message().empty())
    out.insert(String::from_utf8("grpc-message").unwrap(), encode_status_message(status.message()));
}

// Both grpc-timeout and the defined status codes fit in eight decimal digits.
inline Option<unsigned> parse_decimal(Span<const uint8_t> digits) {
  if (digits.empty() || digits.size() > 8) return none;
  unsigned n = 0;
  for (uint8_t c : digits) {
    if (c < '0' || c > '9') return none;
    n = n * 10 + (c - '0');
  }
  return n;
}

/// Read the final field block. Initial headers can carry status only in a
/// trailers-only response, with neither DATA nor a separate trailer block.
inline Status read_status(unsigned http_status, const http::HeaderMap &headers,
                          const http::HeaderMap &trailers, bool had_body) {
  const bool trailers_only = !had_body && trailers.empty();
  if (!trailers_only && headers.contains("grpc-status"))
    return Status(http_fallback(http_status), "unexpected grpc-status in response headers");

  const auto &fields = trailers_only ? headers : trailers;
  const auto  codes  = fields.get_all("grpc-status");
  if (codes.empty()) {
    char message[48];
    std::snprintf(message, sizeof(message), "HTTP %u without grpc-status", http_status);
    return Status(http_fallback(http_status), message);
  }
  if (codes.size() != 1) return Status(http_fallback(http_status), "duplicate grpc-status");

  const auto digits = codes.begin()->as_bytes();
  const auto code   = parse_decimal(digits).unwrap_or(UINT_MAX);
  if (code > static_cast<unsigned>(Code::Unauthenticated) ||
      (digits.size() > 1 && digits.front() == '0'))
    return Status(http_fallback(http_status), "invalid grpc-status");

  const Code result = static_cast<Code>(code);
  XPP_IF_SOME(message, fields.get("grpc-message")) {
    return Status(result, decode_status_message(*message));
  }
  return Status(result);
}

struct TimeoutUnit {
  char     suffix;
  uint64_t ns;
};

inline Span<const TimeoutUnit> timeout_units() {
  static const TimeoutUnit units[] = {{'n', 1},          {'u', 1000},        {'m', 1000000},
                                      {'S', 1000000000}, {'M', 60000000000}, {'H', 3600000000000}};
  return units;
}

/// Use the finest unit that fits in eight digits. Round up to avoid shortening a deadline.
inline String format_timeout(uint64_t ns) {
  if (ns == 0) ns = 1;
  for (const auto &unit : timeout_units()) {
    const uint64_t value = 1 + (ns - 1) / unit.ns;
    if (value > 99999999) continue;
    char text[10];
    std::snprintf(text, sizeof(text), "%u%c", static_cast<unsigned>(value), unit.suffix);
    return String::from_utf8(text).unwrap();
  }
  XPP_UNREACHABLE(); // Even UINT64_MAX nanoseconds fits in 5,124,096 hours.
}

/// Require a positive value and saturate valid durations beyond the nanosecond range.
inline Option<uint64_t> parse_timeout(const String &value) {
  const auto bytes = value.as_bytes();
  if (bytes.empty()) return none;
  const auto count = parse_decimal(bytes.first(bytes.size() - 1)).unwrap_or(0);
  if (count == 0) return none;
  for (const auto &unit : timeout_units()) {
    if (unit.suffix != bytes.back()) continue;
    if (count > UINT64_MAX / unit.ns) return UINT64_MAX;
    return count * unit.ns;
  }
  return none;
}

} // namespace _
} // namespace grpc
} // namespace xpp

#endif // XPP_GRPC_PROTOCOL_H
