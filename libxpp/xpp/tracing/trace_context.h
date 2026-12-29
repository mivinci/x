/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_TRACE_CONTEXT_H
#define XPP_TRACING_TRACE_CONTEXT_H

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <xpp/option.h>
#include <xpp/tracing/field.h>

namespace xpp {
namespace tracing {

/// The numeric fields of a W3C traceparent. The first 16 trace-id digits form the high half.
struct TraceContext {
  constexpr TraceContext(uint64_t trace_id_high_ = 0, uint64_t trace_id_low_ = 0,
                         uint64_t span_id_ = 0, uint8_t flags_ = 0) noexcept
      : trace_id_high(trace_id_high_), trace_id_low(trace_id_low_), span_id(span_id_),
        flags(flags_) {}

  constexpr bool valid() const noexcept {
    return (trace_id_high != 0 || trace_id_low != 0) && span_id != 0;
  }

  constexpr bool sampled() const noexcept {
    return (flags & 1) != 0;
  }

  uint64_t trace_id_high;
  uint64_t trace_id_low;
  uint64_t span_id;
  uint8_t  flags;
};

namespace _ {

template <class UInt> inline bool read_trace_hex(const char *data, UInt &out) noexcept {
  uint64_t value = 0;
  for (size_t i = 0; i < 2 * sizeof(UInt); ++i) {
    const char c = data[i];
    value <<= 4;
    if (c >= '0' && c <= '9')
      value |= static_cast<uint64_t>(c - '0');
    else if (c >= 'a' && c <= 'f')
      value |= static_cast<uint64_t>(c - 'a' + 10);
    else
      return false;
  }
  out = static_cast<UInt>(value);
  return true;
}

inline void write_trace_hex(char *out, uint64_t value) noexcept {
  static constexpr char digits[] = "0123456789abcdef";
  for (size_t i = 16; i != 0; --i) {
    out[i - 1] = digits[value & 0xf];
    value >>= 4;
  }
}

inline bool valid_tracestate_key_part(const char *begin, const char *end,
                                      bool tenant = false) noexcept {
  if (begin == end) return false;
  for (const char *p = begin; p != end; ++p) {
    const char c = *p;
    if (c >= 'a' && c <= 'z') continue;
    if ((p != begin || tenant) && c >= '0' && c <= '9') continue;
    if (p == begin || (c != '_' && c != '-' && c != '*' && c != '/')) return false;
  }
  return true;
}

inline bool valid_tracestate_key(Text key) noexcept {
  if (key.empty() || key.size() > 256) return false;
  const char *begin = key.data();
  const char *end   = begin + key.size();
  const char *at    = static_cast<const char *>(std::memchr(begin, '@', key.size()));
  if (!at) return valid_tracestate_key_part(begin, end);
  return at - begin <= 241 && end - (at + 1) <= 14 && valid_tracestate_key_part(begin, at, true) &&
         valid_tracestate_key_part(at + 1, end);
}

inline bool tracestate_space(char c) noexcept {
  return c == ' ' || c == '\t';
}

inline bool valid_tracestate_member(const char *begin, const char *end, Text &key) noexcept {
  while (begin != end && tracestate_space(*begin))
    ++begin;
  while (begin != end && tracestate_space(end[-1]))
    --end;
  // W3C Trace Context §3.3.1.1 allows empty members when combining header fields.
  if (begin == end) return true;

  const size_t size  = static_cast<size_t>(end - begin);
  const char  *equal = static_cast<const char *>(std::memchr(begin, '=', size));
  if (!equal) return false;
  key = Text(begin, static_cast<size_t>(equal - begin));
  if (!valid_tracestate_key(key)) return false;

  const char *value = equal + 1;
  if (value == end || end - value > 256) return false;
  for (const char *p = value; p != end; ++p) {
    if (*p < ' ' || *p > '~' || *p == '=') return false;
  }
  return true;
}

} // namespace _

/// Parse one length-delimited traceparent. The result owns its IDs and the received flag byte.
inline Option<TraceContext> parse_traceparent(Text header) noexcept {
  if (header.size() < 55) return none;
  const char *data = header.data();
  if (data[2] != '-' || data[35] != '-' || data[52] != '-') return none;

  uint8_t version;
  if (!_::read_trace_hex(data, version) || version == 0xff) return none;
  if (header.size() > 55 && (version == 0 || data[55] != '-')) return none;

  TraceContext context;
  if (!_::read_trace_hex(data + 3, context.trace_id_high) ||
      !_::read_trace_hex(data + 19, context.trace_id_low) ||
      !_::read_trace_hex(data + 36, context.span_id) ||
      !_::read_trace_hex(data + 53, context.flags) || !context.valid())
    return none;

  // Future fields are opaque (§3.2.4). Still reject combined values and control bytes.
  for (size_t i = 56; i < header.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(data[i]);
    if (c == ',' || c < 0x20 || c == 0x7f) return none;
  }
  return context;
}

/// Write 55 lowercase v00 characters and a terminating NUL. Only the sampled bit is defined
/// for output in v00 (§3.2.2.5.2). Invalid IDs cause failure before any bytes are written.
inline bool format_traceparent(const TraceContext &context, char (&out)[56]) noexcept {
  if (!context.valid()) return false;
  std::memcpy(out, "00-", 3);
  _::write_trace_hex(out + 3, context.trace_id_high);
  _::write_trace_hex(out + 19, context.trace_id_low);
  out[35] = '-';
  _::write_trace_hex(out + 36, context.span_id);
  std::memcpy(out + 52, context.sampled() ? "-01" : "-00", 4);
  return true;
}

/// Validate a combined tracestate of up to 512 bytes, including commas and whitespace.
/// An empty field is valid. A null view denotes a missing field.
inline bool valid_tracestate(Text value) noexcept {
  if (!value.data() || value.size() > 512) return false;
  constexpr size_t kMaxMembers = 32;
  Text             keys[kMaxMembers];
  const char      *begin = value.data();
  const char      *end   = begin + value.size();
  for (size_t i = 0; i < kMaxMembers; ++i) {
    const char *next = begin;
    while (next != end && *next != ',')
      ++next;
    if (!_::valid_tracestate_member(begin, next, keys[i])) return false;
    if (!keys[i].empty()) {
      for (size_t j = 0; j < i; ++j) {
        if (keys[i] == keys[j]) return false;
      }
    }
    if (next == end) return true;
    begin = next + 1;
  }
  return false;
}

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_TRACE_CONTEXT_H
