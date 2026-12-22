/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SSE_EVENT_H
#define XPP_SSE_EVENT_H

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/http/error.h>
#include <xpp/option.h>
#include <xpp/span.h>
#include <xpp/string.h>

namespace xpp {
namespace sse {

/// A decoded event carries the effective type, last committed ID and retry
/// setting. When encoding, None omits a field and Some("") clears the ID.
struct Event {
  String           data;
  String           event;
  Option<String>   id;
  Option<uint64_t> retry_ms;
};

namespace _ {

inline http::Error protocol_error(const char *message) {
  return http::Error(http::Error::Kind::Protocol, String::from_utf8(message).unwrap());
}

inline http::Error body_error(const char *message) {
  return http::Error(http::Error::Kind::Body, String::from_utf8(message).unwrap());
}

inline bool valid_field(const String &text, bool id) {
  for (auto c : text.as_bytes()) {
    if (c == '\r' || c == '\n' || (id && !c)) return false;
  }
  return true;
}

} // namespace _

/// Encode a complete event, including the terminating blank line. Count
/// the exact wire size before allocating, even for many empty data lines.
inline http::Result<Bytes> encode(const Event &event, size_t max_bytes = SIZE_MAX) {
  if (!_::valid_field(event.event, false) || (event.id && !_::valid_field(event.id.unwrap(), true)))
    return err(_::protocol_error("invalid SSE event type or ID"));

  char retry[32] = {};
  if (event.retry_ms)
    std::snprintf(retry, sizeof(retry), "retry: %llu\n",
                  static_cast<unsigned long long>(event.retry_ms.unwrap()));

  size_t size  = 0;
  auto   count = [&](size_t n) {
    if (n > max_bytes - size) return false;
    size += n;
    return true;
  };
  if (!count(sizeof("data: \n\n") - 1) || !count(event.data.len()) || !count(std::strlen(retry)) ||
      (event.id && (!count(sizeof("id: \n") - 1) || !count(event.id.unwrap().len()))) ||
      (!event.event.empty() && (!count(sizeof("event: \n") - 1) || !count(event.event.len()))))
    return err(_::body_error("SSE event too large"));

  auto bytes = event.data.as_bytes();
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (bytes[i] != '\r' && bytes[i] != '\n') continue;
    // Replace each line break with "\ndata: ".
    bool crlf = bytes[i] == '\r' && i + 1 < bytes.size() && bytes[i + 1] == '\n';
    if (!count(sizeof("\ndata: ") - 1 - (crlf ? 2 : 1)))
      return err(_::body_error("SSE event too large"));
    if (crlf) ++i;
  }

  String out;
  if (!out.try_reserve(size)) return err(_::body_error("SSE allocation failed"));
  if (event.id) {
    out.push_str("id: ");
    out.push_str(event.id.unwrap());
    out.push('\n');
  }
  if (!event.event.empty()) {
    out.push_str("event: ");
    out.push_str(event.event);
    out.push('\n');
  }
  out.push_str(retry);
  out.push_str("data: ");
  bool cr = false;
  for (char32_t c : event.data.chars()) {
    if (c == '\r' || c == '\n') {
      if (!cr || c != '\n') out.push_str("\ndata: ");
    } else {
      out.push(c);
    }
    cr = c == '\r';
  }
  out.push_str("\n\n");
  return ok(Bytes::from(std::move(out)));
}

/// Incremental SSE decoder. The byte limit covers data (including joining
/// LFs), event type and pending ID bytes. Comments, unknown fields and
/// decimal retry values are processed in constant space.
class Decoder {
public:
  explicit Decoder(size_t max_event_bytes = 1024 * 1024) : m_limit(max_event_bytes) {}

  /// Consume through the first complete event or the end of this input.
  /// Keep the decoder between chunks. At EOF any partial block is discarded.
  http::Result<Option<Event>> push(Span<const uint8_t> input, size_t &consumed) {
    consumed = 0;
    while (consumed < input.size() && m_status == Status::Reading)
      decode(input[consumed++]);
    if (m_status == Status::Limit) return err(_::protocol_error("SSE event too large"));
    if (m_status == Status::Allocation) return err(_::body_error("SSE allocation failed"));
    if (m_status != Status::EventReady) return ok(Option<Event>(none));

    m_status     = Status::Reading;
    Event result = std::move(m_event);
    m_event      = Event{};
    if (result.event.empty()) result.event = String::from_utf8("message").unwrap();
    if (m_has_id) result.id = m_last_id;
    result.retry_ms = m_retry;
    return ok(Option<Event>(std::move(result)));
  }

  http::Result<Option<Event>> push(uint8_t byte) {
    size_t consumed;
    return push(Span<const uint8_t>(&byte, 1), consumed);
  }

  bool has_last_event_id() const noexcept {
    return m_has_id;
  }
  const String &last_event_id() const noexcept {
    return m_last_id;
  }
  Option<uint64_t> retry_ms() const noexcept {
    return m_retry;
  }

private:
  enum class Field {
    Name,
    Data,
    Type,
    Id,
    Retry,
    Ignore
  };
  enum class Status {
    Reading,
    EventReady,
    Limit,
    Allocation
  };

  // Keep a partial scalar across chunks. An invalid continuation replaces
  // the maximal valid prefix once, then starts a new sequence at this byte.
  void decode(uint8_t byte) {
    if (m_remaining) {
      bool valid = byte >= m_low && byte <= m_high;
      m_low      = 0x80;
      m_high     = 0xbf;
      if (valid) {
        m_scalar = (m_scalar << 6) | (byte & 0x3f);
        if (!--m_remaining) consume(m_scalar);
        return;
      }
      m_remaining = 0;
      consume(0xfffd);
      if (m_status != Status::Reading) return;
    }

    if (byte < 0x80) {
      consume(byte);
    } else if (byte < 0xc2 || byte > 0xf4) {
      consume(0xfffd);
    } else if (byte < 0xe0) {
      m_remaining = 1;
      m_scalar    = byte & 0x1f;
    } else if (byte < 0xf0) {
      m_remaining = 2;
      m_scalar    = byte & 0x0f;
      if (byte == 0xe0) m_low = 0xa0;
      if (byte == 0xed) m_high = 0x9f;
    } else {
      m_remaining = 3;
      m_scalar    = byte & 0x07;
      if (byte == 0xf0) m_low = 0x90;
      if (byte == 0xf4) m_high = 0x8f;
    }
  }

  void append(String &dest, char32_t c) {
    size_t width = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    if (width > m_limit - m_used) {
      m_status = Status::Limit;
      return;
    }
    // String::try_reserve grows to the exact size. Grow geometrically
    // here so single-byte input does not repeatedly copy the whole event.
    if (dest.capacity() - dest.len() < width) {
      size_t extra = dest.len() > width ? dest.len() : width;
      if (extra > m_limit - dest.len()) extra = m_limit - dest.len();
      if (!dest.try_reserve(extra)) {
        m_status = Status::Allocation;
        return;
      }
    }
    dest.push(c);
    m_used += width;
  }

  void start_value() {
    m_name[m_name_len] = '\0';
    m_skip_space       = true;
    if (std::strcmp(m_name, "data") == 0) {
      m_field = Field::Data;
      if (m_has_data) append(m_event.data, '\n');
      m_has_data = true;
    } else if (std::strcmp(m_name, "event") == 0) {
      m_field = Field::Type;
      m_used -= m_event.event.len();
      m_event.event.clear();
    } else if (std::strcmp(m_name, "id") == 0) {
      m_field = Field::Id;
    } else if (std::strcmp(m_name, "retry") == 0) {
      m_field  = Field::Retry;
      m_number = none;
    } else {
      m_field = Field::Ignore;
    }
  }

  void end_line() {
    if (m_field == Field::Name && !m_name_len) {
      // ID-only blocks advance the cursor too. An unterminated block
      // must never change the next request's Last-Event-ID.
      if (m_event.id) {
        m_last_id = m_event.id.take().unwrap();
        m_has_id  = true;
      }
      if (m_has_data)
        m_status = Status::EventReady;
      else
        m_event.event.clear();
      m_has_data = false;
      m_used     = 0;
      return;
    }
    if (m_field == Field::Name) start_value(); // A field without ':' has an empty value.
    if (m_field == Field::Id) {
      if (m_event.id) m_used -= m_event.id.unwrap().len();
      m_event.id = std::move(m_id);
    }
    if (m_field == Field::Retry && m_number) m_retry = m_number;
    m_field      = Field::Name;
    m_name_len   = 0;
    m_skip_space = false;
  }

  void consume(char32_t c) {
    if (m_first) {
      m_first = false;
      if (c == 0xfeff) return;
    }
    if (m_skip_lf) {
      m_skip_lf = false;
      if (c == '\n') return;
    }
    if (c == '\n' || c == '\r') {
      m_skip_lf = c == '\r';
      end_line();
      return;
    }
    if (m_skip_space) {
      m_skip_space = false;
      if (c == ' ') return;
    }
    switch (m_field) {
    case Field::Name:
      if (c == ':')
        start_value();
      else if (!c || c > 0x7f || m_name_len == sizeof(m_name) - 1)
        m_field = Field::Ignore;
      else
        m_name[m_name_len++] = static_cast<char>(c);
      break;
    case Field::Data:
      append(m_event.data, c);
      break;
    case Field::Type:
      append(m_event.event, c);
      break;
    case Field::Id:
      if (c) {
        append(m_id, c);
      } else {
        m_used -= m_id.len();
        m_id.clear();
        m_field = Field::Ignore;
      }
      break;
    case Field::Retry: {
      uint64_t value = m_number ? m_number.unwrap() : 0;
      if (c < '0' || c > '9' || value > (UINT64_MAX - (c - '0')) / 10)
        m_field = Field::Ignore;
      else
        m_number = value * 10 + (c - '0');
      break;
    }
    case Field::Ignore:
      break;
    }
  }

  size_t           m_limit;
  size_t           m_used   = 0;
  Status           m_status = Status::Reading;
  Event            m_event;
  String           m_last_id;
  String           m_id;
  Option<uint64_t> m_retry;
  Option<uint64_t> m_number;
  bool             m_has_id   = false;
  bool             m_has_data = false;

  Field  m_field      = Field::Name;
  char   m_name[6]    = {};
  size_t m_name_len   = 0;
  bool   m_first      = true;
  bool   m_skip_lf    = false;
  bool   m_skip_space = false;

  char32_t m_scalar    = 0;
  uint8_t  m_remaining = 0;
  uint8_t  m_low       = 0x80;
  uint8_t  m_high      = 0xbf;
};

} // namespace sse
} // namespace xpp

#endif // XPP_SSE_EVENT_H
