/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_EVENT_H
#define XPP_TRACING_EVENT_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/compiler.h>
#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/span.h>
#include <xpp/tracing/field.h>
#include <xpp/tracing/trace_context.h>
#include <xpp/vec.h>

namespace xpp {
namespace tracing {

using SpanId  = uint64_t;
using TraceId = uint64_t;

/// The numeric values are also stored in Flight Recorder span.begin events.
enum class SpanRole : uint8_t {
  Internal,
  HttpClient,
  HttpServer,
  GrpcClient,
  GrpcServer,
  SqlClient
};

struct Metadata {
  Metadata(Level level_, Text target_ = Text(), const char *file_ = nullptr,
           uint32_t line_ = 0) noexcept
      : level(level_), target(target_), file(file_), line(line_) {}

  Level       level;
  Text        target;
  const char *file;
  uint32_t    line;
};

struct Context {
  Context(TraceId trace_id_ = 0, SpanId span_id_ = 0, SpanId parent_id_ = 0) noexcept
      : trace_id(trace_id_), span_id(span_id_), parent_id(parent_id_) {}

  TraceId trace_id;
  SpanId  span_id;
  SpanId  parent_id;

  /// Native records use trace_id as a process-local key. Only this full
  /// identifier and the current span ID cross a service boundary.
  TraceContext trace_context() const noexcept {
#if X_TRACING
    if (distributed()) return TraceContext(m_high, m_low, span_id, m_flags);
#endif
    return {};
  }

  bool distributed() const noexcept {
#if X_TRACING
    return (m_high | m_low) != 0;
#else
    return false;
#endif
  }

  bool sampled() const noexcept {
#if X_TRACING
    return distributed() && (m_flags & 1);
#else
    return false;
#endif
  }

  SpanRole role() const noexcept {
#if X_TRACING
    return m_role;
#else
    return SpanRole::Internal;
#endif
  }
  bool remote_parent() const noexcept {
#if X_TRACING
    return m_remote_parent;
#else
    return false;
#endif
  }

#if X_TRACING
  Context(TraceId local, TraceContext wire, SpanId parent, bool remote, SpanRole kind) noexcept
      : trace_id(local), span_id(wire.span_id), parent_id(parent), m_high(wire.trace_id_high),
        m_low(wire.trace_id_low), m_flags(wire.flags), m_role(kind), m_remote_parent(remote) {}

private:
  uint64_t m_high          = 0;
  uint64_t m_low           = 0;
  uint8_t  m_flags         = 0;
  SpanRole m_role          = SpanRole::Internal;
  bool     m_remote_parent = false;
#endif
};

class Event {
public:
  Event(Metadata metadata, Text message, Fields fields, uint64_t timestamp_ns) noexcept
      : m_metadata(metadata), m_message(message), m_fields(fields), m_timestamp_ns(timestamp_ns) {}

  Level level() const noexcept {
    return m_metadata.level;
  }
  const Metadata &metadata() const noexcept {
    return m_metadata;
  }
  Text message() const noexcept {
    return m_message;
  }
  Fields fields() const noexcept {
    return m_fields;
  }
  uint64_t timestamp_ns() const noexcept {
    return m_timestamp_ns;
  }

  const Value *find(Text key) const noexcept {
    for (size_t i = m_fields.size(); i != 0; --i) {
      if (m_fields[i - 1].key == key) return &m_fields[i - 1].value;
    }
    return nullptr;
  }

private:
  Metadata m_metadata;
  Text     m_message;
  Fields   m_fields;
  uint64_t m_timestamp_ns;
};

struct SpanData {
  SpanData(Context context_, Text name_, Fields fields_, uint64_t started_ns_, Text service_ = {},
           Text tracestate_ = {}) noexcept
      : context(context_), name(name_), fields(fields_), started_ns(started_ns_), service(service_),
        tracestate(tracestate_) {}

  Context  context;
  Text     name;
  Fields   fields;
  uint64_t started_ns;
  Text     service;
  Text     tracestate;
};

namespace _ {

// Preserve bad_alloc for throwing callers. Without exceptions the caller
// can skip the affected trace without publishing a partial snapshot.
inline bool check_allocation(bool success) {
#if XPP_HAS_EXCEPTIONS
  if (!success) XPP_THROW(std::bad_alloc(), "xpp out of memory");
#endif
  return success;
}

inline bool try_copy_text(Vec<uint8_t> &stored, Text text) {
  stored.clear();
  const xpp::Span<const uint8_t> bytes(reinterpret_cast<const uint8_t *>(text.data()), text.size());
  return stored.try_extend_from_slice(bytes).is_ok();
}

inline void validate(Fields fields) {
  XPP_ASSERT(fields.data() || fields.empty(), "tracing fields: null data with nonzero length");
}

inline size_t text_size(Text text) {
  XPP_ASSERT(text.data() || text.empty(), "tracing text: null data with nonzero length");
  return text.size();
}

inline size_t value_size(Value value) {
  if (value.kind() == Kind::String) return text_size(value.as_string());
  if (value.kind() == Kind::Bytes) {
    const xpp::Span<const uint8_t> bytes = value.as_bytes();
    XPP_ASSERT(bytes.data() || bytes.empty(), "tracing bytes: null data with nonzero length");
    return bytes.size();
  }
  return 0;
}

inline size_t add_size(size_t left, size_t right) {
  XPP_ASSERT(left <= SIZE_MAX - right, "tracing snapshot: length overflow");
  return left + right;
}

inline Text copy_text(unsigned char *buffer, size_t &offset, Text text) noexcept {
  if (text.empty()) return Text();
  std::memcpy(buffer + offset, text.data(), text.size());
  const Text result(reinterpret_cast<const char *>(buffer + offset), text.size());
  offset += text.size();
  return result;
}

inline const char *copy_file(unsigned char *buffer, size_t &offset, const char *file) noexcept {
  if (!file) return nullptr;
  const size_t size = std::strlen(file);
  std::memcpy(buffer + offset, file, size + 1);
  const char *result = reinterpret_cast<const char *>(buffer + offset);
  offset += size + 1;
  return result;
}

inline Value copy_value(unsigned char *buffer, size_t &offset, Value value) noexcept {
  if (value.kind() == Kind::String) return Value(copy_text(buffer, offset, value.as_string()));
  if (value.kind() == Kind::Bytes) {
    const xpp::Span<const uint8_t> bytes = value.as_bytes();
    if (bytes.empty()) return Value(xpp::Span<const uint8_t>());
    std::memcpy(buffer + offset, bytes.data(), bytes.size());
    const Value result(xpp::Span<const uint8_t>(buffer + offset, bytes.size()));
    offset += bytes.size();
    return result;
  }
  return value;
}

/// All snapshot data is trivially destructible and contiguous with Field.
/// Moves preserve the original allocation and cached size without rebinding.
class Store {
public:
  explicit Store(Fields fields) : Store(empty_event(), fields, false) {}

  Store(const Event &event) : Store(event, event.fields(), true) {}

  Store(Store &&other) noexcept
      : m_data(std::move(other.m_data)), m_event(other.m_event), m_count(other.m_count),
        m_bytes(other.m_bytes) {
    other.reset_moved_from();
  }

  Store &operator=(Store &&other) noexcept {
    m_data  = std::move(other.m_data);
    m_event = other.m_event;
    m_count = other.m_count;
    m_bytes = other.m_bytes;
    other.reset_moved_from();
    return *this;
  }

  Store(const Store &)            = delete;
  Store &operator=(const Store &) = delete;

  Fields fields() const noexcept {
    return Fields(reinterpret_cast<const Field *>(m_data.get()), m_count);
  }
  const Event &event() const noexcept {
    return m_event;
  }
  bool valid() const noexcept {
    return m_bytes == 0 || m_data;
  }
  size_t size_bytes() const noexcept {
    return m_data ? m_bytes : 0;
  }

private:
  Store(const Event &event, Fields input, bool owns_event) : m_event(event), m_count(input.size()) {
    validate(input);
    const Text original_file(event.metadata().file);
    m_bytes = payload_size(input);
    if (owns_event) {
      m_bytes = add_size(m_bytes, text_size(event.message()));
      m_bytes = add_size(m_bytes, text_size(event.metadata().target));
      if (event.metadata().file) m_bytes = add_size(m_bytes, original_file.size() + 1);
    }
    if (!allocate()) {
      // Keep the requested size to distinguish failure from an empty snapshot.
      m_event = empty_event();
      m_count = 0;
      return;
    }
    size_t offset = m_count * sizeof(Field);
    Field *array  = fields_mut();
    for (size_t i = 0; i < m_count; ++i)
      new (array + i) Field();
    copy_fields(array, offset, input);
    if (owns_event) {
      const Text  message = copy_text(m_data.get(), offset, event.message());
      const Text  target  = copy_text(m_data.get(), offset, event.metadata().target);
      const char *file    = copy_file(m_data.get(), offset, event.metadata().file);
      m_event = Event(Metadata(event.level(), target, file, event.metadata().line), message,
                      m_count ? Fields(array, m_count) : Fields(), event.timestamp_ns());
    }
    XPP_ASSERT(offset == m_bytes, "tracing snapshot: unexpected size");
  }

  static Event empty_event() noexcept {
    return Event(Metadata(Level::Trace), Text(), Fields(), 0);
  }

  static size_t payload_size(Fields fields) {
    XPP_ASSERT(fields.size() <= SIZE_MAX / sizeof(Field), "tracing snapshot: length overflow");
    return add_size(fields.size() * sizeof(Field), referenced_size(fields));
  }

  static size_t referenced_size(Fields fields) {
    size_t result = 0;
    for (size_t i = 0; i < fields.size(); ++i) {
      result = add_size(result, text_size(fields[i].key));
      result = add_size(result, value_size(fields[i].value));
    }
    return result;
  }

  bool allocate() {
    if (!m_bytes) return true;
    const GlobalAllocator allocator;
    auto                  allocation = allocator.allocate(Layout::array(m_bytes, alignof(Field)));
    if (!check_allocation(allocation.is_ok())) return false;
    m_data =
      Own<unsigned char>(static_cast<unsigned char *>(allocation.unwrap().data()), allocator);
    return true;
  }

  Field *fields_mut() {
    return reinterpret_cast<Field *>(m_data.get());
  }

  void copy_fields(Field *destination, size_t &offset, Fields input) {
    for (size_t i = 0; i < m_count; ++i) {
      destination[i].key   = copy_text(m_data.get(), offset, input[i].key);
      destination[i].value = copy_value(m_data.get(), offset, input[i].value);
    }
  }

  void reset_moved_from() noexcept {
    m_event = empty_event();
    m_count = 0;
    m_bytes = 0;
  }

  Own<unsigned char> m_data;
  Event              m_event;
  size_t             m_count = 0;
  size_t             m_bytes = 0;
};

} // namespace _

class OwnedFields {
public:
  explicit OwnedFields(Fields fields) : m_store(fields) {}

  OwnedFields(OwnedFields &&) noexcept            = default;
  OwnedFields &operator=(OwnedFields &&) noexcept = default;
  OwnedFields(const OwnedFields &)                = delete;
  OwnedFields &operator=(const OwnedFields &)     = delete;

  /// A failed allocation without exceptions leaves an empty view.
  bool valid() const noexcept {
    return m_store.valid();
  }
  Fields view() const noexcept {
    return m_store.fields();
  }
  size_t size_bytes() const noexcept {
    // Dynamic retained bytes only; excludes OwnedEvent, Event, and Context.
    return m_store.size_bytes();
  }

private:
  _::Store m_store;
};

/// Deep-copies metadata, fields, and all borrowed data.
class OwnedEvent {
public:
  OwnedEvent(const Event &event, const Context &context) : m_store(event), m_context(context) {}

  OwnedEvent(OwnedEvent &&) noexcept            = default;
  OwnedEvent &operator=(OwnedEvent &&) noexcept = default;
  OwnedEvent(const OwnedEvent &)                = delete;
  OwnedEvent &operator=(const OwnedEvent &)     = delete;

  /// A failed allocation without exceptions leaves an empty event.
  bool valid() const noexcept {
    return m_store.valid();
  }
  const Event &event() const noexcept {
    return m_store.event();
  }
  const Context &context() const noexcept {
    return m_context;
  }
  size_t size_bytes() const noexcept {
    return m_store.size_bytes();
  }

private:
  _::Store m_store;
  Context  m_context;
};

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_EVENT_H
