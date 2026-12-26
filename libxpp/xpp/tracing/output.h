/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * output.h - Built-in console and file output Layers.
 */

#ifndef XPP_TRACING_OUTPUT_H
#define XPP_TRACING_OUTPUT_H

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/format.h>
#include <xpp/tracing/layer.h>
#include <xpp/tracing/span.h>
#include <xpp/tracing/subscriber.h>
#include <xpp/tracing/writer.h>

#include <x/log/writer.h>

namespace xpp {
namespace tracing {

namespace _ {

constexpr size_t kOutputDefaultRecords = 4096;
constexpr size_t kOutputDefaultBytes   = 4 * 1024 * 1024;

template <typename T, typename = typename std::enable_if<std::is_unsigned<T>::value>::type>
inline T output_saturating_add(T left, T right) noexcept {
  const T maximum = (std::numeric_limits<T>::max)();
  return left > maximum - right ? maximum : left + right;
}

/// Retained by the asynchronous writer; encoding and formatting happen on its
/// consumer thread before the payload is dropped.
struct OutputEventPayload {
  OutputEventPayload(const Arc<OwnedEvent> &event_, bool json_) : event(event_), json(json_) {}

  Arc<OwnedEvent> event;
  bool            json;
  String          formatted;
};

inline int encode_output_event(void *raw, const char **bytes, size_t *length) noexcept {
  OutputEventPayload *payload = static_cast<OutputEventPayload *>(raw);
  if (!payload || !bytes || !length) return EINVAL;
  *bytes  = nullptr;
  *length = 0;
  try {
    const OwnedEvent &owned = *payload->event;
    payload->formatted      = payload->json ? format_json(owned.event(), owned.context())
                                            : format_text(owned.event(), owned.context());
    const xpp::Span<const uint8_t> view = payload->formatted.as_bytes();
    *bytes                              = reinterpret_cast<const char *>(view.data());
    *length                             = view.size();
    return 0;
  } catch (...) {
    return ENOMEM;
  }
}

inline void drop_output_event(void *raw) noexcept {
  delete static_cast<OutputEventPayload *>(raw);
}

} // namespace _

/// Move-only built-in asynchronous output Layer. Console output writes text
/// or JSON lines to stderr; file output owns a copy of its path, opens its
/// writer once, and appends to existing logs unless rotation is configured.
class Output {
public:
  Output() noexcept
      : m_console(true), m_level(Level::Info), m_json(false), m_path_invalid(false),
        m_capacity_records(_::kOutputDefaultRecords), m_capacity_bytes(_::kOutputDefaultBytes),
        m_reserve_set(false), m_reserve_records(0), m_reserve_bytes(0), m_rotate_bytes(0),
        m_rotate_files(0), m_dropped(0) {}

  Output(const Output &)            = delete;
  Output &operator=(const Output &) = delete;

  Output(Output &&other) noexcept
      : m_writer(std::move(other.m_writer)), m_console(other.m_console), m_level(other.m_level),
        m_json(other.m_json), m_path(std::move(other.m_path)), m_path_invalid(other.m_path_invalid),
        m_capacity_records(other.m_capacity_records), m_capacity_bytes(other.m_capacity_bytes),
        m_reserve_set(other.m_reserve_set), m_reserve_records(other.m_reserve_records),
        m_reserve_bytes(other.m_reserve_bytes), m_rotate_bytes(other.m_rotate_bytes),
        m_rotate_files(other.m_rotate_files),
        m_dropped(other.m_dropped.load(std::memory_order_relaxed)) {
    other.m_console      = false;
    other.m_path_invalid = true;
    other.m_path         = none;
    other.m_dropped.store(0, std::memory_order_relaxed);
  }

  Output &operator=(Output &&other) noexcept {
    if (this != &other) {
      m_writer           = std::move(other.m_writer);
      m_console          = other.m_console;
      m_level            = other.m_level;
      m_json             = other.m_json;
      m_path             = std::move(other.m_path);
      m_path_invalid     = other.m_path_invalid;
      m_capacity_records = other.m_capacity_records;
      m_capacity_bytes   = other.m_capacity_bytes;
      m_reserve_set      = other.m_reserve_set;
      m_reserve_records  = other.m_reserve_records;
      m_reserve_bytes    = other.m_reserve_bytes;
      m_rotate_bytes     = other.m_rotate_bytes;
      m_rotate_files     = other.m_rotate_files;
      m_dropped.store(other.m_dropped.load(std::memory_order_relaxed), std::memory_order_relaxed);
      other.m_console      = false;
      other.m_path_invalid = true;
      other.m_path         = none;
      other.m_dropped.store(0, std::memory_order_relaxed);
    }
    return *this;
  }

  Output &level(Level value) & noexcept {
    m_level = value;
    return *this;
  }
  Output &&level(Level value) && noexcept {
    m_level = value;
    return std::move(*this);
  }

  Output &json() & noexcept {
    m_json = true;
    return *this;
  }
  Output &&json() && noexcept {
    m_json = true;
    return std::move(*this);
  }

  Output &rotate(size_t bytes, unsigned files) & noexcept {
    m_rotate_bytes = bytes;
    m_rotate_files = files;
    return *this;
  }
  Output &&rotate(size_t bytes, unsigned files) && noexcept {
    m_rotate_bytes = bytes;
    m_rotate_files = files;
    return std::move(*this);
  }

  Output &capacity(size_t records, size_t bytes) & noexcept {
    m_capacity_records = records;
    m_capacity_bytes   = bytes;
    return *this;
  }
  Output &&capacity(size_t records, size_t bytes) && noexcept {
    m_capacity_records = records;
    m_capacity_bytes   = bytes;
    return std::move(*this);
  }

  Output &reserve(size_t records, size_t bytes) & noexcept {
    m_reserve_set     = true;
    m_reserve_records = records;
    m_reserve_bytes   = bytes;
    return *this;
  }
  Output &&reserve(size_t records, size_t bytes) && noexcept {
    m_reserve_set     = true;
    m_reserve_records = records;
    m_reserve_bytes   = bytes;
    return std::move(*this);
  }

  bool enabled(const Metadata &metadata) const noexcept {
    return metadata.level >= m_level;
  }

  void on_owned_event(const Arc<OwnedEvent> &event) noexcept {
    if (!event) return;
    if (!m_writer) {
      drop_local();
      return;
    }

    const OwnedEvent &owned    = *event;
    const size_t      retained = _::output_saturating_add(
      _::output_saturating_add(
        _::output_saturating_add(sizeof(_::OutputEventPayload), sizeof(OwnedEvent)),
        2 * sizeof(size_t)),
      owned.size_bytes());

    _::OutputEventPayload *payload = new (std::nothrow) _::OutputEventPayload(event, m_json);
    if (!payload) {
      drop_local();
      return;
    }

    const Level level    = owned.event().level();
    const bool  priority = level == Level::Warn || level == Level::Error;
    m_writer->push(priority, retained, payload, &_::encode_output_event, &_::drop_output_event);
  }

  io::Result<void> open() {
    if (m_writer) {
      return io::Result<void>(xpp::err, io::Error(io::ErrorKind::AlreadyExists));
    }
    if (!_::valid_level(m_level)) {
      return io::Result<void>(xpp::err, io::Error(io::ErrorKind::InvalidInput));
    }
    if (!m_console && (m_path_invalid || !m_path || m_path.unwrap().empty())) {
      return io::Result<void>(xpp::err, io::Error(io::ErrorKind::InvalidInput));
    }
    if (m_capacity_records == 0 || m_capacity_bytes == 0) {
      return io::Result<void>(xpp::err, io::Error(io::ErrorKind::InvalidInput));
    }
    const size_t reserve_records = m_reserve_set ? m_reserve_records : m_capacity_records / 8;
    const size_t reserve_bytes   = m_reserve_set ? m_reserve_bytes : m_capacity_bytes / 8;
    if (reserve_records > m_capacity_records || reserve_bytes > m_capacity_bytes) {
      return io::Result<void>(xpp::err, io::Error(io::ErrorKind::InvalidInput));
    }
    if ((m_rotate_bytes == 0) != (m_rotate_files == 0)) {
      return io::Result<void>(xpp::err, io::Error(io::ErrorKind::InvalidInput));
    }
    if (m_console && m_rotate_bytes != 0) {
      return io::Result<void>(xpp::err, io::Error(io::ErrorKind::InvalidInput));
    }
    xLogWriterOptions options = {};
    options.path              = m_console ? nullptr : m_path.unwrap().c_str();
    options.max_records       = m_capacity_records;
    options.max_bytes         = m_capacity_bytes;
    options.reserve_records   = reserve_records;
    options.reserve_bytes     = reserve_bytes;
    options.rotate_bytes      = m_rotate_bytes;
    options.rotate_files      = m_rotate_files;
    options.json_array        = false;

    Own<_::Writer> fresh(new (std::nothrow) _::Writer());
    if (!fresh) return io::Result<void>(xpp::err, io::Error(io::ErrorKind::OutOfMemory));
    io::Result<void> result = fresh->open(options);
    if (result.is_err()) return result;
    m_writer = std::move(fresh);
    return io::Result<void>(xpp::ok);
  }

  Stats stats() const {
    Stats result;
    if (m_writer) {
      const Stats writer_stats = m_writer->stats();
      result.accepted          = writer_stats.accepted;
      result.dropped           = writer_stats.dropped;
      result.errors            = writer_stats.errors;
      result.pending_records   = writer_stats.pending_records;
      result.pending_bytes     = writer_stats.pending_bytes;
    }
    result.dropped =
      _::output_saturating_add(result.dropped, m_dropped.load(std::memory_order_relaxed));
    return result;
  }

  Promise<io::Result<void>> flush() {
    if (!m_writer) return _::ready_ok();
    return m_writer->flush();
  }

  Promise<io::Result<void>> close() {
    if (!m_writer) return _::ready_ok();
    return m_writer->close();
  }

private:
  friend Output console();
  friend Output file(const char *path);

  explicit Output(bool console_) noexcept
      : m_console(console_), m_level(console_ ? Level::Info : Level::Trace), m_json(false),
        m_path_invalid(false), m_capacity_records(_::kOutputDefaultRecords),
        m_capacity_bytes(_::kOutputDefaultBytes), m_reserve_set(false), m_reserve_records(0),
        m_reserve_bytes(0), m_rotate_bytes(0), m_rotate_files(0), m_dropped(0) {}

  void drop_local() noexcept {
    uint64_t current = m_dropped.load(std::memory_order_relaxed);
    while (current != UINT64_MAX &&
           !m_dropped.compare_exchange_weak(current, current + 1, std::memory_order_relaxed,
                                            std::memory_order_relaxed)) {}
  }

  Own<_::Writer>        m_writer;
  bool                  m_console;
  Level                 m_level;
  bool                  m_json;
  Option<CString>       m_path;
  bool                  m_path_invalid;
  size_t                m_capacity_records;
  size_t                m_capacity_bytes;
  bool                  m_reserve_set;
  size_t                m_reserve_records;
  size_t                m_reserve_bytes;
  size_t                m_rotate_bytes;
  unsigned              m_rotate_files;
  std::atomic<uint64_t> m_dropped;
};

/// Console output Layer; defaults to Level::Info and writes to stderr.
inline Output console() {
  return Output(true);
}

/// File output Layer; copies path, defaults to Level::Trace, and appends to an
/// existing log. A missing or empty path fails open() with InvalidInput.
inline Output file(const char *path) {
  Output result(false);
  if (!path || path[0] == '\0') {
    result.m_path_invalid = true;
    return result;
  }
  result.m_path = Option<CString>(CString(path));
  return result;
}

/// Build the default console Subscriber and install it as the process default
/// exactly once. A second call returns AlreadyExists.
inline io::Result<void> init() {
  if (global_default()) {
    return io::Result<void>(xpp::err, io::Error(io::ErrorKind::AlreadyExists));
  }
  io::Result<Subscriber> built = registry().with(console()).build();
  if (built.is_err()) {
    return io::Result<void>(xpp::err, std::move(built).unwrap_err());
  }
  Subscriber subscriber = std::move(built).unwrap();
  if (!set_global_default(subscriber)) {
    return io::Result<void>(xpp::err, io::Error(io::ErrorKind::AlreadyExists));
  }
  return io::Result<void>(xpp::ok);
}

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_OUTPUT_H
