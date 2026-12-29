/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_FORMAT_H
#define XPP_TRACING_FORMAT_H

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/trace_context.h>
#include <xpp/vec.h>

namespace xpp {
namespace tracing {

namespace _ {

constexpr char kHexDigits[] = "0123456789abcdef";

enum class EscapeStyle : uint8_t {
  Json,
  TextQuoted,
  TextKey
};

struct FormatBuffer {
  explicit FormatBuffer(size_t capacity) : m_failed(m_data.try_reserve(capacity).is_err()) {}

  void append(char value) {
    if (!m_failed) m_failed = m_data.try_push(static_cast<uint8_t>(value)).is_err();
  }

  void append(const char *value, size_t size) {
    if (!size || m_failed) return;
    const xpp::Span<const uint8_t> bytes(reinterpret_cast<const uint8_t *>(value), size);
    m_failed = m_data.try_extend_from_slice(bytes).is_err();
  }

  void append_literal(const char *value) {
    append(value, std::strlen(value));
  }

  void append_uint(uint64_t value) {
    char   digits[20];
    size_t count = 0;
    do {
      digits[count++] = static_cast<char>('0' + value % 10);
      value /= 10;
    } while (value != 0);
    while (count != 0)
      append(digits[--count]);
  }

  void append_int(int64_t value) {
    if (value < 0) {
      append('-');
      append_uint(static_cast<uint64_t>(0) - static_cast<uint64_t>(value));
    } else {
      append_uint(static_cast<uint64_t>(value));
    }
  }

  void append_hex_uint(uint64_t value) {
    bool started = false;
    for (int shift = 60; shift >= 0; shift -= 4) {
      const uint8_t digit = static_cast<uint8_t>((value >> shift) & 0x0f);
      if (digit != 0 || started || shift == 0) {
        append(kHexDigits[digit]);
        started = true;
      }
    }
  }

  void append_hex_id(uint64_t value) {
    append_literal("0x");
    append_hex_uint(value);
  }

  void append_trace_id(const Context &context) {
    const auto wire = context.trace_context();
    if (!wire.valid()) return append_hex_id(context.trace_id);
    char text[32];
    write_trace_hex(text, wire.trace_id_high);
    write_trace_hex(text + 16, wire.trace_id_low);
    append(text, sizeof(text));
  }

  void append_span_id(uint64_t value, const Context &context) {
    if (!context.distributed()) return append_hex_id(value);
    char text[16];
    write_trace_hex(text, value);
    append(text, sizeof(text));
  }

  void append_hex_bytes(xpp::Span<const uint8_t> bytes) {
    static constexpr char prefix[] = "0x";
    append(prefix, sizeof(prefix) - 1);
    for (size_t i = 0; i < bytes.size(); ++i) {
      const uint8_t byte = bytes[i];
      append(kHexDigits[(byte >> 4) & 0x0f]);
      append(kHexDigits[byte & 0x0f]);
    }
  }

  String finish() {
    // Complete records are nonempty. Never hand a truncated record to the writer.
    if (m_failed) return String();
    return String::from_utf8_unchecked(std::move(m_data));
  }

  Vec<uint8_t> m_data;
  bool         m_failed;
};

inline bool is_continuation(uint8_t byte) noexcept {
  return (byte & 0xc0) == 0x80;
}

inline bool is_ascii(Text text) noexcept {
  for (size_t i = 0; i < text.size(); ++i) {
    if (static_cast<uint8_t>(text.data()[i]) >= 0x80) return false;
  }
  return true;
}

inline size_t decode_utf8(const uint8_t *data, size_t size, uint32_t &code_point) noexcept {
  if (size == 0) return 0;
  const uint8_t lead = data[0];
  if (lead < 0x80) {
    code_point = lead;
    return 1;
  }
  size_t   length  = 0;
  uint32_t minimum = 0;
  if ((lead & 0xe0) == 0xc0) {
    length     = 2;
    minimum    = 0x80;
    code_point = lead & 0x1f;
  } else if ((lead & 0xf0) == 0xe0) {
    length     = 3;
    minimum    = 0x800;
    code_point = lead & 0x0f;
  } else if ((lead & 0xf8) == 0xf0) {
    length     = 4;
    minimum    = 0x10000;
    code_point = lead & 0x07;
  } else {
    return 0;
  }
  if (size < length) return 0;
  for (size_t i = 1; i < length; ++i) {
    if (!is_continuation(data[i])) return 0;
    code_point = (code_point << 6) | (data[i] & 0x3f);
  }
  if (code_point < minimum || code_point > 0x10ffff ||
      (code_point >= 0xd800 && code_point <= 0xdfff)) {
    return 0;
  }
  return length;
}

inline bool is_safe_text_key_byte(uint8_t byte) noexcept {
  return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
         (byte >= '0' && byte <= '9') || byte == '_' || byte == '.' || byte == '-' || byte == ':' ||
         byte == '/';
}

inline void append_replacement(FormatBuffer &out) {
  static constexpr char replacement[] = "\xef\xbf\xbd";
  out.append(replacement, sizeof(replacement) - 1);
}

inline void append_unicode_escape(FormatBuffer &out, uint32_t code_point) {
  static constexpr char hex[]    = "0123456789abcdef";
  static constexpr char prefix[] = "\\u";
  out.append(prefix, sizeof(prefix) - 1);
  out.append(hex[(code_point >> 12) & 0x0f]);
  out.append(hex[(code_point >> 8) & 0x0f]);
  out.append(hex[(code_point >> 4) & 0x0f]);
  out.append(hex[code_point & 0x0f]);
}

inline void append_apostrophe_hex_escape(FormatBuffer &out, uint8_t byte) {
  static constexpr char prefix[] = "\\x";
  static constexpr char hex[]    = "0123456789abcdef";
  out.append(prefix, sizeof(prefix) - 1);
  out.append(hex[(byte >> 4) & 0x0f]);
  out.append(hex[byte & 0x0f]);
}

inline void append_escaped_text(FormatBuffer &out, Text text, EscapeStyle style) {
  static constexpr char hex[] = "0123456789abcdef";
  const uint8_t        *data  = reinterpret_cast<const uint8_t *>(text.data());
  size_t                pos   = 0;
  while (pos < text.size()) {
    const uint8_t byte = data[pos];
    if (byte < 0x80) {
      if (style == EscapeStyle::TextKey) {
        if (is_safe_text_key_byte(byte)) {
          out.append(static_cast<char>(byte));
        } else {
          append_apostrophe_hex_escape(out, byte);
        }
        ++pos;
        continue;
      }
      switch (byte) {
      case '"':
        out.append_literal("\\\"");
        break;
      case '\\':
        out.append_literal("\\\\");
        break;
      case '\b':
        out.append_literal("\\b");
        break;
      case '\f':
        out.append_literal("\\f");
        break;
      case '\n':
        out.append_literal("\\n");
        break;
      case '\r':
        out.append_literal("\\r");
        break;
      case '\t':
        out.append_literal("\\t");
        break;
      default:
        if (byte < 0x20) {
          if (style == EscapeStyle::Json) {
            static constexpr char prefix[] = "\\u00";
            out.append(prefix, sizeof(prefix) - 1);
            out.append(hex[(byte >> 4) & 0x0f]);
            out.append(hex[byte & 0x0f]);
          } else {
            append_apostrophe_hex_escape(out, byte);
          }
        } else if (byte == 0x7f && style != EscapeStyle::Json) {
          append_apostrophe_hex_escape(out, byte);
        } else {
          out.append(static_cast<char>(byte));
        }
        break;
      }
      ++pos;
      continue;
    }
    uint32_t     code_point = 0;
    const size_t length     = decode_utf8(data + pos, text.size() - pos, code_point);
    if (length == 0) {
      append_replacement(out);
      ++pos;
    } else if (code_point == 0x85 || code_point == 0x2028 || code_point == 0x2029) {
      append_unicode_escape(out, code_point);
      pos += length;
    } else {
      out.append(text.data() + pos, length);
      pos += length;
    }
  }
}

inline void append_json_text(FormatBuffer &out, Text text) {
  out.append('"');
  append_escaped_text(out, text, EscapeStyle::Json);
  out.append('"');
}

inline void append_json_key(FormatBuffer &out, const char *key) {
  out.append('"');
  out.append_literal(key);
  out.append_literal("\":");
}

inline void append_text_quoted(FormatBuffer &out, Text text) {
  out.append('"');
  append_escaped_text(out, text, EscapeStyle::TextQuoted);
  out.append('"');
}

inline void append_text_key(FormatBuffer &out, Text key) {
  append_escaped_text(out, key, EscapeStyle::TextKey);
}

inline void normalize_snprintf_float(char *buffer, size_t &count) noexcept {
  size_t start = 0;
  while (start < count && buffer[start] >= '0' && buffer[start] <= '9')
    ++start;
  if (start == count || buffer[start] == '.' || buffer[start] == 'e' || buffer[start] == 'E')
    return;

  const size_t separator_start = start;
  while (start < count && !(buffer[start] >= '0' && buffer[start] <= '9') && buffer[start] != 'e' &&
         buffer[start] != 'E') {
    ++start;
  }
  if (start == count || start == separator_start) return;
  buffer[separator_start] = '.';
  if (start != separator_start + 1) {
    std::memmove(buffer + separator_start + 1, buffer + start, count - start);
    count -= start - separator_start - 1;
  }
}

inline void append_float(FormatBuffer &out, double value, bool json) {
  if (std::isnan(value)) {
    out.append_literal(json ? "null" : "nan");
    return;
  }
  if (std::isinf(value)) {
    out.append_literal(json ? "null" : (value < 0 ? "-inf" : "+inf"));
    return;
  }
  const bool   negative  = std::signbit(value);
  const double magnitude = std::fabs(value);
  char         buffer[64];
  const int    written = std::snprintf(buffer, sizeof(buffer), "%.17g", magnitude);
  XPP_ASSERT(written > 0 && static_cast<size_t>(written) < sizeof(buffer),
             "tracing format: float conversion failed");
  size_t count = static_cast<size_t>(written);
  normalize_snprintf_float(buffer, count);
  bool has_fraction_or_exponent = false;
  for (size_t i = 0; i < count; ++i) {
    if (buffer[i] == '.' || buffer[i] == 'e' || buffer[i] == 'E') {
      has_fraction_or_exponent = true;
      break;
    }
  }
  if (negative) out.append('-');
  out.append(buffer, count);
  if (!has_fraction_or_exponent) out.append_literal(".0");
}

inline void append_value_json(FormatBuffer &out, Value value) {
  switch (value.kind()) {
  case Kind::Null:
    out.append_literal("null");
    break;
  case Kind::Bool:
    out.append_literal(value.as_bool() ? "true" : "false");
    break;
  case Kind::I64:
    out.append_int(value.as_i64());
    break;
  case Kind::U64:
    out.append_uint(value.as_u64());
    break;
  case Kind::F64:
    append_float(out, value.as_f64(), true);
    break;
  case Kind::String:
    append_json_text(out, value.as_string());
    break;
  case Kind::Bytes:
    out.append('"');
    out.append_hex_bytes(value.as_bytes());
    out.append('"');
    break;
  }
}

inline void append_value_text(FormatBuffer &out, Value value) {
  switch (value.kind()) {
  case Kind::Null:
    out.append_literal("null");
    break;
  case Kind::Bool:
    out.append_literal(value.as_bool() ? "true" : "false");
    break;
  case Kind::I64:
    out.append_int(value.as_i64());
    break;
  case Kind::U64:
    out.append_uint(value.as_u64());
    break;
  case Kind::F64:
    append_float(out, value.as_f64(), false);
    break;
  case Kind::String:
    append_text_quoted(out, value.as_string());
    break;
  case Kind::Bytes:
    out.append_hex_bytes(value.as_bytes());
    break;
  }
}

inline bool canonical_keys_equal(Text left, Text right) noexcept {
  const uint8_t *left_data  = reinterpret_cast<const uint8_t *>(left.data());
  const uint8_t *right_data = reinterpret_cast<const uint8_t *>(right.data());
  size_t         left_pos   = 0;
  size_t         right_pos  = 0;
  while (left_pos < left.size() && right_pos < right.size()) {
    uint32_t left_code_point  = 0;
    uint32_t right_code_point = 0;
    size_t   left_length      = 1;
    size_t   right_length     = 1;
    if (left_data[left_pos] >= 0x80) {
      left_length = decode_utf8(left_data + left_pos, left.size() - left_pos, left_code_point);
      if (left_length == 0) {
        left_code_point = 0xfffd;
        left_length     = 1;
      }
    } else {
      left_code_point = left_data[left_pos];
    }
    if (right_data[right_pos] >= 0x80) {
      right_length =
        decode_utf8(right_data + right_pos, right.size() - right_pos, right_code_point);
      if (right_length == 0) {
        right_code_point = 0xfffd;
        right_length     = 1;
      }
    } else {
      right_code_point = right_data[right_pos];
    }
    if (left_code_point != right_code_point) return false;
    left_pos += left_length;
    right_pos += right_length;
  }
  return left_pos == left.size() && right_pos == right.size();
}

inline bool is_superseded_field(Fields fields, size_t index) {
  const Text key = fields[index].key;
  for (size_t i = index + 1; i < fields.size(); ++i) {
    const Text candidate = fields[i].key;
    if (candidate == key) return true;
    if (is_ascii(candidate) && is_ascii(key)) continue;
    if (canonical_keys_equal(key, candidate)) return true;
  }
  return false;
}

inline size_t initial_capacity(const Event &event) {
  size_t capacity = 192;
  capacity += event.message().size();
  capacity += event.metadata().target.size();
  if (event.metadata().file) capacity += std::strlen(event.metadata().file);
  for (size_t i = 0; i < event.fields().size(); ++i) {
    capacity += event.fields()[i].key.size() + 16;
    const Value &value = event.fields()[i].value;
    if (value.kind() == Kind::String) {
      capacity += value.as_string().size();
    } else if (value.kind() == Kind::Bytes) {
      capacity += value.as_bytes().size() * 2;
    }
  }
  return capacity;
}

} // namespace _

/**
 * @brief Format an event as one compact, single-line JSON object.
 *
 * Text is emitted as valid UTF-8. Malformed input bytes become U+FFFD and
 * embedded NUL bytes are escaped as \\u0000. Byte fields use lower-case hex.
 * Non-finite floating-point values use JSON null.
 */
inline String format_json(const Event &event, const Context &context) {
  const Metadata &metadata   = event.metadata();
  const Text      file       = Text(metadata.file);
  const bool      has_file   = metadata.file != nullptr;
  const bool      has_line   = metadata.line != 0;
  const bool      has_target = !metadata.target.empty();
  const bool      has_trace  = context.trace_id != 0;
  const bool      has_span   = context.span_id != 0;
  const bool      has_parent = context.parent_id != 0;

  _::FormatBuffer out(_::initial_capacity(event));

  out.append('{');
  _::append_json_key(out, "timestamp_ns");
  out.append_uint(event.timestamp_ns());
  out.append(',');
  _::append_json_key(out, "level");
  _::append_json_text(out, Text(level_name(event.level())));
  out.append(',');
  _::append_json_key(out, "message");
  _::append_json_text(out, event.message());
  if (has_target) {
    out.append(',');
    _::append_json_key(out, "target");
    _::append_json_text(out, metadata.target);
  }
  if (has_file) {
    out.append(',');
    _::append_json_key(out, "file");
    _::append_json_text(out, file);
    if (has_line) {
      out.append(',');
      _::append_json_key(out, "line");
      out.append_uint(metadata.line);
    }
  }
  if (has_trace) {
    out.append(',');
    _::append_json_key(out, "trace_id");
    out.append('"');
    out.append_trace_id(context);
    out.append('"');
  }
  if (has_span) {
    out.append(',');
    _::append_json_key(out, "span_id");
    out.append('"');
    out.append_span_id(context.span_id, context);
    out.append('"');
  }
  if (has_parent) {
    out.append(',');
    _::append_json_key(out, "parent_id");
    out.append('"');
    out.append_span_id(context.parent_id, context);
    out.append('"');
  }
  out.append(',');
  _::append_json_key(out, "fields");
  out.append('{');
  bool first = true;
  for (size_t i = 0; i < event.fields().size(); ++i) {
    if (_::is_superseded_field(event.fields(), i)) continue;
    if (!first) out.append(',');
    first = false;
    _::append_json_text(out, event.fields()[i].key);
    out.append(':');
    _::append_value_json(out, event.fields()[i].value);
  }
  out.append('}');
  out.append('}');
  return out.finish();
}

/**
 * @brief Format an event as one line of escaped key/value text.
 *
 * Line breaks and control bytes are escaped, byte fields use lower-case hex,
 * and non-finite floating-point values are emitted as nan/+inf/-inf.
 */
inline String format_text(const Event &event, const Context &context) {
  const Metadata &metadata   = event.metadata();
  const Text      file       = Text(metadata.file);
  const bool      has_file   = metadata.file != nullptr;
  const bool      has_line   = metadata.line != 0;
  const bool      has_target = !metadata.target.empty();
  const bool      has_trace  = context.trace_id != 0;
  const bool      has_span   = context.span_id != 0;
  const bool      has_parent = context.parent_id != 0;

  _::FormatBuffer out(_::initial_capacity(event));

  out.append_literal("timestamp_ns=");
  out.append_uint(event.timestamp_ns());
  out.append_literal(" level=");
  out.append_literal(level_name(event.level()));
  out.append_literal(" message=");
  _::append_text_quoted(out, event.message());
  if (has_target) {
    out.append_literal(" target=");
    _::append_text_quoted(out, metadata.target);
  }
  if (has_file) {
    out.append_literal(" file=");
    _::append_text_quoted(out, file);
    if (has_line) {
      out.append_literal(" line=");
      out.append_uint(metadata.line);
    }
  }
  if (has_trace) {
    out.append_literal(" trace_id=");
    out.append_trace_id(context);
  }
  if (has_span) {
    out.append_literal(" span_id=");
    out.append_span_id(context.span_id, context);
  }
  if (has_parent) {
    out.append_literal(" parent_id=");
    out.append_span_id(context.parent_id, context);
  }
  for (size_t i = 0; i < event.fields().size(); ++i) {
    if (_::is_superseded_field(event.fields(), i)) continue;
    out.append(' ');
    _::append_text_key(out, event.fields()[i].key);
    out.append('=');
    _::append_value_text(out, event.fields()[i].value);
  }
  return out.finish();
}

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_FORMAT_H
