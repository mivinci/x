/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_GRPC_METADATA_H
#define XPP_GRPC_METADATA_H

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/grpc/status.h>
#include <xpp/http/header.h>
#include <xpp/http/request.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/result.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/vec.h>

#include <x/base/base64.h>
#include <x/http/field.h>

namespace xpp {
namespace grpc {
namespace _ {

enum class MetadataKey {
  Reserved,
  Invalid,
  Ascii,
  Binary
};

// HeaderMap has already lowercased incoming field names. The HTTP client also
// adds accept and content-length, even to a call with no user metadata.
inline MetadataKey metadata_key(const String &key) {
  if (key.starts_with(":") || key.starts_with("grpc-") || key == "content-type" || key == "te" ||
      key == "user-agent" || key == "host" || key == "accept" || key == "content-length" ||
      key == "content-encoding" || key == "accept-encoding" || key == "transfer-encoding" ||
      key == "trailer" || key == "connection" || key == "keep-alive" || key == "upgrade" ||
      key == "http2-settings" || key == "proxy-connection" || key == "proxy-authorization" ||
      key == "proxy-authenticate" || key == "alt-svc" || key == "expect")
    return MetadataKey::Reserved;
  if (key.empty() || key == "-bin") return MetadataKey::Invalid;
  for (uint8_t c : key.as_bytes()) {
    if ((c < 'a' || c > 'z') && (c < '0' || c > '9') && c != '-' && c != '_' && c != '.')
      return MetadataKey::Invalid;
  }
  return key.ends_with("-bin") ? MetadataKey::Binary : MetadataKey::Ascii;
}

inline bool valid_metadata_text(const String &text) {
  const auto bytes = text.as_bytes();
  if (bytes.empty() || bytes.front() == ' ' || bytes.back() == ' ') return false;
  for (uint8_t c : bytes) {
    if (c < ' ' || c > '~') return false;
  }
  return true;
}

inline String encode_metadata(const Bytes &data) {
  if (data.empty()) return {};
  size_t       len = XBASE64_ENCODE_MAXLEN(data.size());
  Vec<uint8_t> encoded;
  encoded.resize(len, 0);
  int rc = xBase64Encode(data.data(), data.size(), reinterpret_cast<char *>(encoded.data()), &len);
  XPP_ASSERT(rc == 0, "base64 output buffer is sized for the entire value");
  // The encoder produces only ASCII. gRPC prefers unpadded output.
  while (len && encoded[len - 1] == '=')
    --len;
  encoded.truncate(len);
  return String::from_utf8_unchecked(std::move(encoded));
}

inline Option<Bytes> decode_metadata(Span<const uint8_t> value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
    value = value.subspan(1);
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
    value = value.first(value.size() - 1);
  if (value.empty()) return Bytes();

  // The C decoder also accepts URL-safe symbols and partial padding.
  if (value.size() > SIZE_MAX / 3 || (value.back() == '=' && value.size() % 4)) return none;
  for (uint8_t c : value) {
    if (c == '-' || c == '_') return none;
  }
  size_t       len = XBASE64_DECODE_MAXLEN(value.size());
  Vec<uint8_t> decoded;
  decoded.resize(len, 0);
  if (xBase64Decode(reinterpret_cast<const char *>(value.data()), value.size(), decoded.data(),
                    &len))
    return none;
  decoded.truncate(len);
  return Bytes::from(std::move(decoded));
}

} // namespace _

/// Owned gRPC user fields in insertion order. Case-insensitive get and get_bin
/// return the first match. get_all and get_all_bin include every duplicate.
/// Text references and views borrow this object until the next mutation.
class Metadata {
public:
  /// Append printable ASCII under a lowercase name. Edge spaces cannot round-trip in trailers.
  Result<void> insert(const char *key, const char *text) {
    if (!key || !text) return err(Status(Code::InvalidArgument, "null metadata key or value"));
    auto name  = String::from_utf8(key);
    auto value = String::from_utf8(text);
    if (!name || !value) return err(Status(Code::InvalidArgument, "invalid metadata UTF-8"));
    return insert(std::move(*name), std::move(*value));
  }

  Result<void> insert(String key, String text) {
    if (_::metadata_key(key) != _::MetadataKey::Ascii)
      return err(Status(Code::InvalidArgument, "invalid ASCII metadata key"));
    if (!_::valid_metadata_text(text))
      return err(Status(Code::InvalidArgument, "invalid ASCII metadata value"));
    m_text.insert(std::move(key), std::move(text));
    return ok;
  }

  /// Append raw bytes under a lowercase name ending in -bin.
  Result<void> insert_bin(const char *key, Bytes data) {
    if (!key) return err(Status(Code::InvalidArgument, "null binary metadata key"));
    auto name = String::from_utf8(key);
    if (!name || _::metadata_key(*name) != _::MetadataKey::Binary)
      return err(Status(Code::InvalidArgument, "invalid binary metadata key"));
    if (data.size() > SIZE_MAX / 4 * 3)
      return err(Status(Code::ResourceExhausted, "binary metadata too large to encode"));
    m_binary.push({m_text.size(), std::move(*name), std::move(data)});
    return ok;
  }

  Option<const String &> get(const char *key) const {
    return m_text.get(key ? key : "");
  }

  http::HeaderMap::Values get_all(const char *key) const {
    return m_text.get_all(key ? key : "");
  }

  Option<Bytes> get_bin(const char *key) const {
    for (const auto &field : m_binary) {
      if (field.matches(key)) return field.data;
    }
    return none;
  }

  Vec<Bytes> get_all_bin(const char *key) const {
    Vec<Bytes> values;
    for (const auto &field : m_binary) {
      if (field.matches(key)) values.push(field.data);
    }
    return values;
  }

  bool empty() const noexcept {
    return m_text.empty() && m_binary.empty();
  }

  /// Extract user fields from initial headers or trailers, splitting only binary lists.
  static Result<Metadata> from_headers(const http::HeaderMap &fields) {
    Metadata out;
    for (auto field : fields) {
      const String &key   = field.first;
      const String &value = field.second;
      const auto    kind  = _::metadata_key(key);
      if (kind == _::MetadataKey::Reserved) continue;
      if (kind == _::MetadataKey::Invalid)
        return err(Status(Code::InvalidArgument, "invalid metadata key"));
      if (kind == _::MetadataKey::Ascii) {
        // gRPC permits dropping HTTP values outside the printable ASCII subset.
        if (_::valid_metadata_text(value)) {
          out.m_text.insert(key, value);
        } else if (!xHttpValidFieldValue(reinterpret_cast<const char *>(value.as_bytes().data()),
                                         value.len())) {
          return err(Status(Code::InvalidArgument, "invalid metadata value"));
        }
        continue;
      }
      const auto bytes = value.as_bytes();
      size_t     start = 0;
      for (size_t i = 0; i <= bytes.size(); ++i) {
        if (i != bytes.size() && bytes[i] != ',') continue;
        auto decoded = _::decode_metadata(bytes.subspan(start, i - start));
        XPP_IF_SOME(data, decoded) {
          out.m_binary.push({out.m_text.size(), key, std::move(*data)});
        }
        else {
          return err(Status(Code::InvalidArgument, "invalid binary metadata value"));
        }
        start = i + 1;
      }
    }
    return ok(std::move(out));
  }

  /// Append in original order, emitting one unpadded field per binary value.
  void append_to(http::HeaderMap &target) const {
    append([&](const String &key, String value) { target.insert(key, std::move(value)); });
  }

  void append_to(http::RequestBuilder &target) const {
    append([&](const String &key, String value) { target.header(key, std::move(value)); });
  }

private:
  template <class Add> void append(Add add) const {
    size_t next              = 0;
    auto   append_text_until = [&](size_t end) {
      for (; next < end; ++next)
        add(m_text.keys()[next], m_text.values()[next]);
    };
    for (const auto &field : m_binary) {
      append_text_until(field.text_before);
      add(field.key, _::encode_metadata(field.data));
    }
    append_text_until(m_text.size());
  }

  // Record the insertion point only for binary fields. ASCII-only calls use
  // HeaderMap directly and repeated binary reads share the decoded storage.
  struct Binary {
    size_t text_before;
    String key;
    Bytes  data;

    bool matches(const char *name) const {
      if (!name) return false;
      for (uint8_t c : key.as_bytes()) {
        char ch = *name++;
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        if (ch != c) return false;
      }
      return *name == '\0';
    }
  };

  http::HeaderMap m_text;
  Vec<Binary>     m_binary;
};

} // namespace grpc
} // namespace xpp

#endif // XPP_GRPC_METADATA_H
