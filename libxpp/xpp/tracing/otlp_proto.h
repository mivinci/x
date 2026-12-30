/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * otlp_proto.h - OTLP trace service messages for the xpp protobuf codec.
 */

#ifndef XPP_TRACING_OTLP_PROTO_H
#define XPP_TRACING_OTLP_PROTO_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/serde/protobuf.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/field.h>
#include <xpp/vec.h>

namespace xpp {
namespace tracing {
namespace _ {

// The batch owns all borrowed text and bytes through both passes of protobuf::encode.
inline xpp::Span<const uint8_t> otlp_bytes(Text text) noexcept {
  return {reinterpret_cast<const uint8_t *>(text.data()), text.size()};
}

// OTLP IDs are byte strings in network order. Protobuf fixed64 uses the opposite order.
inline void otlp_write_id(uint8_t *bytes, uint64_t id) noexcept {
  for (size_t i = 0; i < 8; ++i)
    bytes[7 - i] = static_cast<uint8_t>(id >> (8 * i));
}

struct OtlpValue {
  explicit OtlpValue(Value input) : raw(input) {
    if (input.kind() == Kind::String) {
      const auto bytes = otlp_bytes(input.as_string());
      if (!Str::from_utf8(bytes)) raw = Value(bytes);
    }
  }

  bool encodes_integer() const noexcept {
    return raw.kind() == Kind::I64 || (raw.kind() == Kind::U64 && raw.as_u64() <= INT64_MAX);
  }

  Value raw;
};

struct OtlpKey {
  Text text;

  bool operator==(const OtlpKey &other) const noexcept {
    return text == other.text;
  }
  bool operator<(const OtlpKey &other) const noexcept {
    const auto a = otlp_bytes(text);
    const auto b = otlp_bytes(other.text);
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
  }
};

struct OtlpAttribute {
  explicit OtlpAttribute(const Field &field) : key{field.key}, value(field.value) {}
  OtlpKey   key;
  OtlpValue value;
};

struct OtlpStatus {};

inline uint32_t otlp_kind(SpanRole role) {
  switch (role) {
  case SpanRole::HttpServer:
  case SpanRole::GrpcServer:
    return 2;
  case SpanRole::HttpClient:
  case SpanRole::GrpcClient:
  case SpanRole::SqlClient:
    return 3;
  case SpanRole::Internal:
    return 1;
  }
  return 1;
}

inline bool otlp_error(SpanRole role, const OtlpAttribute &attr) {
  const auto &value = attr.value.raw;
  if (attr.key.text == "error.type")
    return value.kind() != Kind::Null &&
           (value.kind() != Kind::String || !value.as_string().empty());
  if (!attr.value.encodes_integer()) return false;
  const uint64_t code =
    value.kind() == Kind::U64 ? value.as_u64() : static_cast<uint64_t>(value.as_i64());
  if (attr.key.text == "http.response.status_code") {
    if (role == SpanRole::HttpServer) return code >= 500;
    if (role == SpanRole::HttpClient) return code >= 400;
  }
  if (attr.key.text == "rpc.grpc.status_code") {
    if (role == SpanRole::GrpcClient) return code != 0;
    // Server errors: UNKNOWN, DEADLINE_EXCEEDED, UNIMPLEMENTED, INTERNAL, UNAVAILABLE, DATA_LOSS.
    if (role == SpanRole::GrpcServer) return code == 2 || code == 4 || (code >= 12 && code <= 15);
  }
  return false;
}

struct OtlpSpan {
  OtlpSpan(const Context &context, Text name_, Text tracestate, uint64_t start, uint64_t end)
      : has_parent(context.parent_id != 0), trace_state(tracestate),
        name(name_.empty() ? Text("unknown") : name_), kind(otlp_kind(context.role())),
        start_ns(start), end_ns(end) {
    const auto trace = context.trace_context();
    otlp_write_id(trace_id, trace.trace_id_high);
    otlp_write_id(trace_id + 8, trace.trace_id_low);
    otlp_write_id(span_id, context.span_id);
    flags = trace.flags;
    if (has_parent) {
      otlp_write_id(parent_id, context.parent_id);
      // OTLP SpanFlags: parent remoteness known (bit 8), remote (bit 9).
      flags |= context.remote_parent() ? 0x300u : 0x100u;
    }
  }

  OtlpSpan(OtlpSpan &&) noexcept            = default;
  OtlpSpan &operator=(OtlpSpan &&) noexcept = default;

  bool append(Fields fields) {
    for (const Field &field : fields) {
      if (field.key.empty()) continue;
      if (attributes.empty() && attributes.try_reserve(fields.size()).is_err()) return false;
      OtlpAttribute attr(field);
      if (!normalize(attr.key.text) || attributes.try_push(std::move(attr)).is_err()) return false;
    }
    return true;
  }

  bool finish(SpanRole role) {
    if (!normalize(name) || !normalize(trace_state)) return false;
    // Like protobuf maps, attributes have unique keys and the last update wins.
    if (!serde::protobuf::_::finish_map(attributes)) return false;
    for (const auto &attr : attributes) {
      if (otlp_error(role, attr)) failed = true;
    }
    return true;
  }

  uint8_t            trace_id[16];
  uint8_t            span_id[8];
  uint8_t            parent_id[8] = {};
  bool               has_parent;
  Text               trace_state;
  Text               name;
  uint32_t           kind;
  uint64_t           start_ns;
  uint64_t           end_ns;
  Vec<OtlpAttribute> attributes;
  bool               failed = false;
  uint32_t           flags;

private:
  // String-only fields replace each invalid byte with U+FFFD, as in String::from_utf8_lossy.
  // Repair keys before deduplication so they compare exactly as they appear on the wire.
  bool normalize(Text &text) {
    auto bytes  = otlp_bytes(text);
    auto parsed = Str::from_utf8(bytes);
    if (parsed) return true;

    static constexpr uint8_t replacement[] = {0xef, 0xbf, 0xbd};
    Vec<uint8_t>             repaired;
    // Reserve for the first replacement. Further invalid bytes use Vec's geometric growth.
    if (repaired.try_reserve(bytes.size() + sizeof(replacement) - 1).is_err()) return false;
    do {
      const size_t offset = parsed.unwrap_err();
      if (repaired.try_extend_from_slice(bytes.first(offset)).is_err() ||
          repaired.try_extend_from_slice(replacement).is_err())
        return false;
      bytes  = bytes.subspan(offset + 1);
      parsed = Str::from_utf8(bytes);
    } while (!parsed);
    if (repaired.try_extend_from_slice(bytes).is_err() ||
        m_repaired.try_push(std::move(repaired)).is_err())
      return false;
    const auto &stored = m_repaired.last().unwrap();
    text               = Text(reinterpret_cast<const char *>(stored.data()), stored.len());
    return true;
  }

  // The inner buffers stay at stable addresses when either vector or the span moves.
  Vec<Vec<uint8_t>> m_repaired;
};

struct OtlpScope {};

struct OtlpScopeSpans {
  OtlpScope     scope;
  Vec<OtlpSpan> spans;
};

struct OtlpResource {
  explicit OtlpResource(Text service) : name(Field("service.name", service)) {}
  OtlpAttribute name;
};

struct OtlpResourceSpans {
  explicit OtlpResourceSpans(Text service) : resource(service) {}
  OtlpResource   resource;
  OtlpScopeSpans scope;
};

struct OtlpRequest {
  Vec<OtlpResourceSpans> resources;
};

struct OtlpPartialSuccess {
  int64_t rejected_spans = 0;
};

struct OtlpResponse {
  OtlpPartialSuccess partial;
};

} // namespace _
} // namespace tracing

namespace serde {
namespace protobuf {

// Keys include the protobuf wire type. Writer emits backwards, so write fields in reverse
// order. Use present() for selected oneof members, even for false, zero and empty bytes.
template <> struct Codec<tracing::_::OtlpValue> {
  static bool write(_::Writer &out, const tracing::_::OtlpValue &input) {
    const auto &value = input.raw;
    switch (value.kind()) {
    case tracing::Kind::Null:
      return true;
    case tracing::Kind::Bool:
      return out.present(16, value.as_bool(), _::Varint{});
    case tracing::Kind::I64:
      return out.present(24, value.as_i64(), _::Varint{});
    case tracing::Kind::U64: {
      uint64_t number = value.as_u64();
      if (input.encodes_integer()) return out.present(24, number, _::Varint{});
      // AnyValue only has a signed integer arm. Preserve all digits as text.
      uint8_t digits[20];
      size_t  start = sizeof(digits);
      while (number) {
        digits[--start] = static_cast<uint8_t>('0' + number % 10);
        number /= 10;
      }
      return out.present(10, Span<const uint8_t>(digits + start, sizeof(digits) - start),
                         _::Delimited{});
    }
    case tracing::Kind::F64:
      return out.present(33, value.as_f64(), _::Fixed{});
    case tracing::Kind::String:
      return out.present(10, tracing::_::otlp_bytes(value.as_string()), _::Delimited{});
    case tracing::Kind::Bytes:
      return out.present(58, value.as_bytes(), _::Delimited{});
    }
    return false;
  }
};

template <> struct Codec<tracing::_::OtlpAttribute> {
  static bool write(_::Writer &out, const tracing::_::OtlpAttribute &attr) {
    return out.present(18, attr.value, _::Delimited{}) &&
           out.field(10, tracing::_::otlp_bytes(attr.key.text), _::Delimited{});
  }
};

template <> struct Codec<tracing::_::OtlpStatus> {
  static bool write(_::Writer &out, const tracing::_::OtlpStatus &) {
    return out.present(24, 2, _::Varint{}); // STATUS_CODE_ERROR
  }
};

template <> struct Codec<tracing::_::OtlpSpan> {
  static bool write(_::Writer &out, const tracing::_::OtlpSpan &span) {
    return out.field(133, span.flags, _::Fixed{}) &&
           (!span.failed || out.present(122, tracing::_::OtlpStatus{}, _::Delimited{})) &&
           out.field(74, span.attributes, _::Delimited{}) &&
           out.field(65, span.end_ns, _::Fixed{}) && out.field(57, span.start_ns, _::Fixed{}) &&
           out.field(48, span.kind, _::Varint{}) &&
           out.field(42, tracing::_::otlp_bytes(span.name), _::Delimited{}) &&
           (!span.has_parent ||
            out.present(34, Span<const uint8_t>(span.parent_id), _::Delimited{})) &&
           out.field(26, tracing::_::otlp_bytes(span.trace_state), _::Delimited{}) &&
           out.present(18, Span<const uint8_t>(span.span_id), _::Delimited{}) &&
           out.present(10, Span<const uint8_t>(span.trace_id), _::Delimited{});
  }
};

template <> struct Codec<tracing::_::OtlpScope> {
  static bool write(_::Writer &out, const tracing::_::OtlpScope &) {
    return out.present(10, tracing::_::otlp_bytes("xpp"), _::Delimited{});
  }
};

template <> struct Codec<tracing::_::OtlpScopeSpans> {
  static bool write(_::Writer &out, const tracing::_::OtlpScopeSpans &group) {
    return out.field(18, group.spans, _::Delimited{}) &&
           out.present(10, group.scope, _::Delimited{});
  }
};

template <> struct Codec<tracing::_::OtlpResource> {
  static bool write(_::Writer &out, const tracing::_::OtlpResource &resource) {
    return out.present(10, resource.name, _::Delimited{});
  }
};

template <> struct Codec<tracing::_::OtlpResourceSpans> {
  static bool write(_::Writer &out, const tracing::_::OtlpResourceSpans &group) {
    return out.present(18, group.scope, _::Delimited{}) &&
           out.present(10, group.resource, _::Delimited{});
  }
};

template <> struct Codec<tracing::_::OtlpRequest> {
  static bool write(_::Writer &out, const tracing::_::OtlpRequest &request) {
    return out.field(10, request.resources, _::Delimited{});
  }
};

template <> struct Codec<tracing::_::OtlpPartialSuccess> {
  static bool read(_::Reader &in, uint32_t key, tracing::_::OtlpPartialSuccess &partial) {
    return key == 8 ? in.field(partial.rejected_spans, _::Varint{}) : in.skip(key);
  }
};

template <> struct Codec<tracing::_::OtlpResponse> {
  static bool read(_::Reader &in, uint32_t key, tracing::_::OtlpResponse &response) {
    return key == 10 ? in.field(response.partial, _::Delimited{}) : in.skip(key);
  }
};

} // namespace protobuf
} // namespace serde
} // namespace xpp

#endif // XPP_TRACING_OTLP_PROTO_H
