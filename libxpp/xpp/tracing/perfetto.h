/*
 * perfetto.h - Asynchronous Chrome Trace Event JSON output.
 */

#ifndef XPP_TRACING_PERFETTO_H
#define XPP_TRACING_PERFETTO_H

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/format.h>
#include <xpp/tracing/layer.h>
#include <xpp/tracing/writer.h>
#include <xpp/vec.h>

#include <x/base/time.h>
#include <x/base/trace.h>
#include <x/log/writer.h>

namespace xpp {
namespace tracing {
namespace _ {

constexpr size_t kPerfettoDefaultRecords = 8192;
constexpr size_t kPerfettoDefaultBytes   = 8 * 1024 * 1024;

inline size_t perfetto_saturating_add(size_t left, size_t right) noexcept {
  return left > SIZE_MAX - right ? SIZE_MAX : left + right;
}

inline size_t perfetto_saturating_mul(size_t left, size_t right) noexcept {
  return right != 0 && left > SIZE_MAX / right ? SIZE_MAX : left * right;
}

inline uint64_t perfetto_counter_add(uint64_t left, uint64_t right) noexcept {
  return left > UINT64_MAX - right ? UINT64_MAX : left + right;
}

inline void perfetto_atomic_increment(std::atomic<uint64_t> &counter) noexcept {
  uint64_t current = counter.load(std::memory_order_relaxed);
  while (current != UINT64_MAX &&
         !counter.compare_exchange_weak(current, current + 1, std::memory_order_relaxed,
                                        std::memory_order_relaxed)) {}
}

inline uint64_t perfetto_thread_id() noexcept {
#if X_TRACING
  return xTraceThreadId();
#else
  static std::atomic<uint64_t>       next{0};
  static thread_local const uint64_t id = next.fetch_add(1, std::memory_order_relaxed) + 1;
  return id;
#endif
}

inline uint64_t perfetto_process_id() noexcept {
#if defined(_WIN32)
  static const uint64_t id = static_cast<uint64_t>(::_getpid());
#else
  static const uint64_t id = static_cast<uint64_t>(::getpid());
#endif
  return id;
}

/// Matches native sampling without introducing a tracing dependency in OFF
/// builds. Only unassociated ordinary events use this local sequence.
inline bool perfetto_local_sample(uint64_t id, double rate) noexcept {
  if (!(rate > 0.0)) return false;
  if (rate >= 1.0) return true;
  uint64_t hash     = id + UINT64_C(0x9e3779b97f4a7c15);
  hash              = (hash ^ (hash >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  hash              = (hash ^ (hash >> 27)) * UINT64_C(0x94d049bb133111eb);
  hash              = hash ^ (hash >> 31);
  const double unit = static_cast<double>(hash >> 11) * (1.0 / 9007199254740992.0);
  return unit < rate;
}

inline void perfetto_append_id(FormatBuffer &out, uint64_t id) {
  out.append('"');
  out.append_hex_id(id);
  out.append('"');
}

inline void perfetto_append_named_id(FormatBuffer &out, const char *name, uint64_t id,
                                     bool &first) {
  if (!first) out.append(',');
  first = false;
  append_json_text(out, Text(name));
  out.append(':');
  perfetto_append_id(out, id);
}

inline void perfetto_append_fields(FormatBuffer &out, Fields fields) {
  out.append_literal("\"fields\":{");
  bool first = true;
  for (size_t i = 0; i < fields.size(); ++i) {
    if (is_superseded_field(fields, i)) continue;
    if (!first) out.append(',');
    first = false;
    append_json_text(out, fields[i].key);
    out.append(':');
    append_value_json(out, fields[i].value);
  }
  out.append('}');
}

#if X_TRACING

struct PerfettoEnter {
  uint64_t flow_id    = 0;
  uint64_t started_ns = 0;
  uint64_t thread_id  = 0;
};

/// Borrowed span names and field data are copied for deferred encoding.
struct PerfettoSpan {
  PerfettoSpan(const SpanData &data, uint64_t creator_thread)
      : fields(data.fields), context(data.context), started_ns(data.started_ns),
        creator_thread(creator_thread) {
    for (size_t i = 0; i < data.name.size(); ++i)
      name.push(static_cast<uint8_t>(data.name.data()[i]));
  }

  Text name_text() const noexcept {
    return Text(reinterpret_cast<const char *>(name.data()), name.size());
  }

  xpp::Vec<uint8_t>       name;
  OwnedFields             fields;
  Context                 context;
  uint64_t                started_ns;
  uint64_t                creator_thread;
  xpp::Vec<PerfettoEnter> entries;
};

#endif

class PerfettoState {
public:
  bool sample_event(const Context &context) noexcept {
    if (m_rate <= 0.0) return false;
    if (m_rate >= 1.0) return true;
    uint64_t id = context.trace_id;
    if (id == 0) id = m_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    return perfetto_local_sample(id, m_rate);
  }

#if X_TRACING
  bool sample_span(TraceId trace_id) const noexcept {
    return trace_id == 0 || perfetto_local_sample(trace_id, m_rate);
  }
#endif

  std::atomic<uint64_t> m_event_sequence{0};
  std::atomic<uint64_t> m_dropped{0};
  double                m_rate = 1.0;

#if X_TRACING
  std::mutex                                    m_mutex;
  std::unordered_map<SpanId, Arc<PerfettoSpan>> m_spans;
  uint64_t                                      m_next_flow = 0;

  uint64_t next_flow() noexcept {
    ++m_next_flow;
    if (m_next_flow == 0) ++m_next_flow;
    return m_next_flow;
  }
#endif
};

enum class PerfettoPayloadKind : uint8_t {
  Event,
  SpanBegin,
  SpanRecord,
  Enter,
  Exit,
  Close
};

struct PerfettoPayload {
  PerfettoPayload(const Arc<OwnedEvent> &event_, uint64_t timestamp_ns_, uint64_t thread_id_)
      : kind(PerfettoPayloadKind::Event), event(event_), timestamp_ns(timestamp_ns_),
        thread_id(thread_id_) {}

#if X_TRACING
  PerfettoPayload(PerfettoPayloadKind kind_, const PerfettoSpan *span_, uint64_t timestamp_ns_,
                  uint64_t thread_id_)
      : kind(kind_), span(span_), timestamp_ns(timestamp_ns_), thread_id(thread_id_), entry(),
        pending() {}

  PerfettoPayload(PerfettoPayloadKind kind_, const PerfettoSpan *span_, const PerfettoEnter &entry_,
                  uint64_t timestamp_ns_, uint64_t thread_id_)
      : kind(kind_), span(span_), timestamp_ns(timestamp_ns_), thread_id(thread_id_), entry(entry_),
        pending() {}

  PerfettoPayload(const PerfettoSpan *span_, xpp::Vec<PerfettoEnter> &&pending,
                  uint64_t timestamp_ns_, uint64_t thread_id_)
      : kind(PerfettoPayloadKind::Close), span(span_), timestamp_ns(timestamp_ns_),
        thread_id(thread_id_), entry(), pending(std::move(pending)) {}
#endif

  PerfettoPayloadKind     kind;
  Option<Arc<OwnedEvent>> event;
#if X_TRACING
  const PerfettoSpan       *span;
  Option<Arc<PerfettoSpan>> span_owner;
  Option<Arc<OwnedFields>>  record_fields;
#endif
  uint64_t timestamp_ns;
  uint64_t thread_id;
#if X_TRACING
  PerfettoEnter           entry;
  xpp::Vec<PerfettoEnter> pending;
#endif
  String formatted;
};

inline void perfetto_append_prefix(FormatBuffer &out, Text name, const char *category,
                                   const char *phase, uint64_t timestamp_ns, uint64_t thread_id) {
  out.append_literal("{\"name\":");
  append_json_text(out, name);
  out.append_literal(",\"cat\":");
  append_json_text(out, Text(category));
  out.append_literal(",\"ph\":");
  append_json_text(out, Text(phase));
  out.append_literal(",\"ts\":");
  out.append_uint(timestamp_ns / 1000);
  out.append_literal(",\"pid\":");
  out.append_uint(perfetto_process_id());
  out.append_literal(",\"tid\":");
  out.append_uint(thread_id);
}

inline void encode_perfetto_event(PerfettoPayload &payload, FormatBuffer &out) {
  const OwnedEvent &owned   = *payload.event.as_deref();
  Context           context = owned.context();
#if !X_TRACING
  context = Context();
#endif
  const Event &event = owned.event();

  perfetto_append_prefix(out, event.message(), "xpp.event", "i", payload.timestamp_ns,
                         payload.thread_id);
  out.append_literal(",\"s\":\"t\",\"args\":");
  const String                   structured = format_json(event, context);
  const xpp::Span<const uint8_t> bytes      = structured.as_bytes();
  out.append(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  out.append('}');
}

#if X_TRACING

inline void perfetto_append_span_args(FormatBuffer &out, const PerfettoSpan &span,
                                      Fields additional, bool include_span_fields) {
  bool first = true;
  out.append_literal(",\"args\":{");
  perfetto_append_named_id(out, "trace_id", span.context.trace_id, first);
  perfetto_append_named_id(out, "span_id", span.context.span_id, first);
  perfetto_append_named_id(out, "parent_id", span.context.parent_id, first);
  if (include_span_fields) {
    if (!first) out.append(',');
    perfetto_append_fields(out, span.fields.view());
    first = false;
  }
  if (!additional.empty()) {
    if (!first) out.append(',');
    perfetto_append_fields(out, additional);
  }
  out.append('}');
}

inline void perfetto_append_async(FormatBuffer &out, const PerfettoSpan &span, const char *category,
                                  const char *phase, uint64_t id, uint64_t timestamp_ns,
                                  uint64_t thread_id, bool include_span_fields) {
  perfetto_append_prefix(out, span.name_text(), category, phase, timestamp_ns, thread_id);
  out.append_literal(",\"id\":");
  perfetto_append_id(out, id);
  perfetto_append_span_args(out, span, Fields(), include_span_fields);
  out.append('}');
}

inline void perfetto_append_exit(FormatBuffer &out, const PerfettoSpan &span,
                                 const PerfettoEnter &entry, uint64_t timestamp_ns,
                                 uint64_t thread_id) {
  perfetto_append_async(out, span, "xpp.span.enter", "e", entry.flow_id, timestamp_ns, thread_id,
                        false);
}

inline int encode_perfetto_span(PerfettoPayload &payload, FormatBuffer &out) {
  const PerfettoSpan &span = *payload.span;

  switch (payload.kind) {
  case PerfettoPayloadKind::SpanBegin:
    perfetto_append_async(out, span, "xpp.span", "b", span.context.span_id, span.started_ns,
                          span.creator_thread, true);
    break;
  case PerfettoPayloadKind::Enter:
    perfetto_append_async(out, span, "xpp.span.enter", "b", payload.entry.flow_id,
                          payload.entry.started_ns, payload.entry.thread_id, false);
    break;
  case PerfettoPayloadKind::Exit:
    perfetto_append_exit(out, span, payload.entry, payload.timestamp_ns, payload.thread_id);
    break;
  case PerfettoPayloadKind::SpanRecord: {
    perfetto_append_prefix(out, span.name_text(), "xpp.span.record", "i", payload.timestamp_ns,
                           payload.thread_id);
    out.append_literal(",\"s\":\"t\"");
    perfetto_append_span_args(out, span, payload.record_fields.as_deref()->view(), false);
    out.append('}');
    break;
  }
  case PerfettoPayloadKind::Close:
    perfetto_append_async(out, span, "xpp.span", "e", span.context.span_id, payload.timestamp_ns,
                          payload.thread_id, false);
    break;
  case PerfettoPayloadKind::Event:
    return EINVAL;
  }
  return 0;
}

inline void perfetto_append_runtime_args(FormatBuffer &out, const xTraceRecord &record) {
  out.append_literal(",\"args\":{\"kind\":");
  append_json_text(out, Text(xTraceKindName(record.kind)));
  out.append_literal(",\"timestamp_ns\":");
  out.append_uint(record.timestamp_ns);
  out.append_literal(",\"thread_id\":");
  perfetto_append_id(out, record.thread_id);
  bool first = false;
  perfetto_append_named_id(out, "trace_id", record.trace_id, first);
  perfetto_append_named_id(out, "span_id", record.span_id, first);
  perfetto_append_named_id(out, "task_id", record.task_id, first);
  perfetto_append_named_id(out, "subject", record.subject, first);
  out.append_literal(",\"value\":");
  out.append_uint(record.value);
  out.append('}');
}

inline void perfetto_append_runtime(FormatBuffer &out, const xTraceRecord &record) {
  const char *kind = xTraceKindName(record.kind);
  perfetto_append_prefix(out, Text(kind), "xpp.runtime", "i", record.timestamp_ns,
                         record.thread_id);
  out.append_literal(",\"s\":\"t\"");
  perfetto_append_runtime_args(out, record);
  out.append('}');
}

#endif

inline int encode_perfetto_payload(void *raw, const char **bytes, size_t *length) noexcept {
  PerfettoPayload *payload = static_cast<PerfettoPayload *>(raw);
  if (!payload || !bytes || !length) return EINVAL;
  *bytes  = nullptr;
  *length = 0;
  try {
    FormatBuffer out(512);
#if X_TRACING
    if (payload->kind == PerfettoPayloadKind::Event) {
      if (!payload->event) return EINVAL;
      encode_perfetto_event(*payload, out);
    } else {
      if (!payload->span) return EINVAL;
      const PerfettoSpan &span = *payload->span;
      for (size_t i = 0; i < payload->pending.len(); ++i) {
        perfetto_append_exit(out, span, payload->pending[i], payload->timestamp_ns,
                             payload->thread_id);
        out.append(',');
      }
      const int error = encode_perfetto_span(*payload, out);
      if (error != 0) return error;
    }
#else
    if (payload->kind != PerfettoPayloadKind::Event || !payload->event) return EINVAL;
    encode_perfetto_event(*payload, out);
#endif
    payload->formatted                  = out.finish();
    const xpp::Span<const uint8_t> view = payload->formatted.as_bytes();
    *bytes                              = reinterpret_cast<const char *>(view.data());
    *length                             = view.size();
    return 0;
  } catch (...) {
    return ENOMEM;
  }
}

#if X_TRACING

struct PerfettoRuntimePayload {
  explicit PerfettoRuntimePayload(const xTraceRecord &record) : record(record) {}

  xTraceRecord record;
  String       formatted;
};

inline int encode_perfetto_runtime(void *raw, const char **bytes, size_t *length) noexcept {
  PerfettoRuntimePayload *payload = static_cast<PerfettoRuntimePayload *>(raw);
  if (!payload || !bytes || !length) return EINVAL;
  *bytes  = nullptr;
  *length = 0;
  try {
    FormatBuffer out(384);
    perfetto_append_runtime(out, payload->record);
    payload->formatted                  = out.finish();
    const xpp::Span<const uint8_t> view = payload->formatted.as_bytes();
    *bytes                              = reinterpret_cast<const char *>(view.data());
    *length                             = view.size();
    return 0;
  } catch (...) {
    return ENOMEM;
  }
}

inline void drop_perfetto_runtime(void *raw) noexcept {
  delete static_cast<PerfettoRuntimePayload *>(raw);
}

#endif

inline void drop_perfetto_payload(void *raw) noexcept {
  delete static_cast<PerfettoPayload *>(raw);
}

} // namespace _

namespace _ {
struct PerfettoPayloadOwner {
  explicit PerfettoPayloadOwner(PerfettoPayload *payload) noexcept : payload(payload) {}
  ~PerfettoPayloadOwner() {
    delete payload;
  }
  void release() noexcept {
    payload = nullptr;
  }
  PerfettoPayload *operator->() const noexcept {
    return payload;
  }
  PerfettoPayload *payload;
};

#if X_TRACING
struct PerfettoRuntimePayloadOwner {
  explicit PerfettoRuntimePayloadOwner(PerfettoRuntimePayload *payload) noexcept
      : payload(payload) {}
  ~PerfettoRuntimePayloadOwner() {
    delete payload;
  }
  void release() noexcept {
    payload = nullptr;
  }
  PerfettoRuntimePayload *payload;
};
#endif
} // namespace _

/// Move-only Perfetto Layer. Immutable producer data is captured on tracing
/// threads; _::Writer performs all JSON encoding and file I/O asynchronously.
class Perfetto {
public:
  Perfetto(const Perfetto &)            = delete;
  Perfetto &operator=(const Perfetto &) = delete;

  Perfetto(Perfetto &&other) noexcept
      : m_writer(std::move(other.m_writer)), m_path(std::move(other.m_path)),
        m_path_invalid(other.m_path_invalid), m_sample(other.m_sample),
        m_capacity_records(other.m_capacity_records), m_capacity_bytes(other.m_capacity_bytes),
        m_state(std::move(other.m_state)) {
    other.m_path         = none;
    other.m_path_invalid = true;
  }

  Perfetto &operator=(Perfetto &&other) noexcept {
    if (this == &other) return *this;
    Perfetto old;
    old.swap(*this);
    swap(other);
    other.m_path         = none;
    other.m_path_invalid = true;
    return *this;
  }

  ~Perfetto() = default;

  void swap(Perfetto &other) noexcept {
    std::swap(m_writer, other.m_writer);
    std::swap(m_path, other.m_path);
    std::swap(m_path_invalid, other.m_path_invalid);
    std::swap(m_sample, other.m_sample);
    std::swap(m_capacity_records, other.m_capacity_records);
    std::swap(m_capacity_bytes, other.m_capacity_bytes);
    std::swap(m_state, other.m_state);
  }

  Perfetto &sample(double rate) & noexcept {
    m_sample = rate;
    return *this;
  }
  Perfetto &&sample(double rate) && noexcept {
    m_sample = rate;
    return std::move(*this);
  }

  Perfetto &capacity(size_t records, size_t bytes) & noexcept {
    m_capacity_records = records;
    m_capacity_bytes   = bytes;
    return *this;
  }
  Perfetto &&capacity(size_t records, size_t bytes) && noexcept {
    m_capacity_records = records;
    m_capacity_bytes   = bytes;
    return std::move(*this);
  }

  double sample_rate() const noexcept {
    return m_sample;
  }

  void on_owned_event(const Arc<OwnedEvent> &event) noexcept {
    const uint64_t    timestamp_ns = xMonoNs();
    const uint64_t    thread_id    = _::perfetto_thread_id();
    _::PerfettoState *state        = ensure_state();
    if (!event || !state || !state->sample_event(event->context())) return;

    _::PerfettoPayload *payload =
      new (std::nothrow) _::PerfettoPayload(event, timestamp_ns, thread_id);
    if (!payload) {
      drop_local();
      return;
    }
    _::PerfettoPayloadOwner payload_owner(payload);
    size_t                  retained = sizeof(_::PerfettoPayload);
    retained                         = _::perfetto_saturating_add(retained, sizeof(OwnedEvent));
    retained                         = _::perfetto_saturating_add(retained, event->size_bytes());
    retained                         = _::perfetto_saturating_add(retained, 2 * sizeof(size_t));
    submit(payload_owner, retained);
  }

#if X_TRACING
  void on_new_span(const SpanData &span) noexcept {
    const uint64_t    thread_id = _::perfetto_thread_id();
    _::PerfettoState *state     = ensure_state();
    if (!state || !state->sample_span(span.context.trace_id)) return;
    try {
      Arc<_::PerfettoSpan> owned   = Arc<_::PerfettoSpan>::make(span, thread_id);
      _::PerfettoPayload  *payload = new (std::nothrow) _::PerfettoPayload(
        _::PerfettoPayloadKind::SpanBegin, owned.get(), span.started_ns, thread_id);
      if (!payload) {
        drop_local();
        return;
      }
      _::PerfettoPayloadOwner payload_owner(payload);
      payload->span_owner = owned;
      {
        std::lock_guard<std::mutex> lock(state->m_mutex);
        if (!state->m_spans.emplace(span.context.span_id, owned).second) {
          drop_local();
          return;
        }
      }
      size_t retained = sizeof(_::PerfettoPayload);
      retained        = _::perfetto_saturating_add(retained, sizeof(_::PerfettoSpan));
      retained        = _::perfetto_saturating_add(retained, owned->name.size());
      retained        = _::perfetto_saturating_add(retained, owned->fields.size_bytes());
      submit(payload_owner, retained);
    } catch (...) {
      drop_local();
    }
  }

  void on_record(SpanId id, Fields fields) noexcept {
    const uint64_t timestamp_ns = xMonoNs();
    const uint64_t thread_id    = _::perfetto_thread_id();
    if (!current_state() || m_sample <= 0.0) return;
    try {
      Option<Arc<_::PerfettoSpan>> span_slot;
      {
        std::lock_guard<std::mutex> lock(current_state()->m_mutex);
        auto                        found = current_state()->m_spans.find(id);
        if (found == current_state()->m_spans.end()) return;
        span_slot = found->second;
      }
      const _::PerfettoSpan *span    = span_slot.as_deref();
      Arc<OwnedFields>       owned   = Arc<OwnedFields>::make(fields);
      _::PerfettoPayload    *payload = new (std::nothrow)
        _::PerfettoPayload(_::PerfettoPayloadKind::SpanRecord, span, timestamp_ns, thread_id);
      if (!payload) {
        drop_local();
        return;
      }
      _::PerfettoPayloadOwner payload_owner(payload);
      payload->span_owner    = std::move(span_slot);
      payload->record_fields = owned;
      size_t retained        = sizeof(_::PerfettoPayload);
      retained               = _::perfetto_saturating_add(retained, sizeof(OwnedFields));
      retained               = _::perfetto_saturating_add(retained, owned->size_bytes());
      submit(payload_owner, retained);
    } catch (...) {
      drop_local();
    }
  }

  void on_enter(SpanId id) noexcept {
    const uint64_t    timestamp_ns = xMonoNs();
    const uint64_t    thread_id    = _::perfetto_thread_id();
    _::PerfettoState *state        = current_state();
    if (!state || m_sample <= 0.0) return;
    try {
      Option<Arc<_::PerfettoSpan>> span_slot;
      {
        std::lock_guard<std::mutex> lock(state->m_mutex);
        auto                        found = state->m_spans.find(id);
        if (found == state->m_spans.end()) return;
        span_slot = found->second;
        if (!span_slot) return;
      }
      _::PerfettoEnter entry;
      entry.started_ns            = timestamp_ns;
      entry.thread_id             = thread_id;
      const _::PerfettoSpan *span = span_slot.as_deref();
      {
        std::lock_guard<std::mutex> lock(state->m_mutex);
        auto                        found = state->m_spans.find(id);
        if (found == state->m_spans.end()) return;
        entry.flow_id = state->next_flow();
        found->second->entries.push(entry);
      }
      _::PerfettoPayload *payload = new (std::nothrow)
        _::PerfettoPayload(_::PerfettoPayloadKind::Enter, span, entry, timestamp_ns, thread_id);
      if (!payload) {
        std::lock_guard<std::mutex> lock(state->m_mutex);
        auto                        found = state->m_spans.find(id);
        if (found != state->m_spans.end()) remove_entry(*found->second, entry.flow_id);
        drop_local();
        return;
      }
      _::PerfettoPayloadOwner payload_owner(payload);
      payload->span_owner = std::move(span_slot);
      submit(payload_owner, sizeof(_::PerfettoPayload));
    } catch (...) {
      drop_local();
    }
  }

  void on_exit(SpanId id) noexcept {
    const uint64_t    timestamp_ns = xMonoNs();
    const uint64_t    thread_id    = _::perfetto_thread_id();
    _::PerfettoState *state        = current_state();
    if (!state || m_sample <= 0.0) return;
    _::PerfettoEnter             entry;
    Option<Arc<_::PerfettoSpan>> span_slot;
    {
      std::lock_guard<std::mutex> lock(state->m_mutex);
      auto                        found = state->m_spans.find(id);
      if (found == state->m_spans.end()) return;
      const size_t index = find_entry(*found->second, thread_id);
      if (index == SIZE_MAX) return;
      entry = found->second->entries[index];
      (void)found->second->entries.swap_remove(index);
      span_slot = found->second;
      if (!span_slot) return;
    }
    const _::PerfettoSpan *span    = span_slot.as_deref();
    _::PerfettoPayload    *payload = new (std::nothrow)
      _::PerfettoPayload(_::PerfettoPayloadKind::Exit, span, entry, timestamp_ns, thread_id);
    if (!payload) {
      drop_local();
      return;
    }
    _::PerfettoPayloadOwner payload_owner(payload);
    payload->span_owner = std::move(span_slot);
    submit(payload_owner, sizeof(_::PerfettoPayload));
  }

  void on_close(SpanId id) noexcept {
    const uint64_t    timestamp_ns = xMonoNs();
    const uint64_t    thread_id    = _::perfetto_thread_id();
    _::PerfettoState *state        = current_state();
    if (!state || m_sample <= 0.0) return;
    try {
      Option<Arc<_::PerfettoSpan>> span_slot;
      xpp::Vec<_::PerfettoEnter>   pending;
      size_t                       pending_capacity = 0;
      {
        std::lock_guard<std::mutex> lock(state->m_mutex);
        auto                        found = state->m_spans.find(id);
        if (found == state->m_spans.end()) return;
        span_slot = found->second;
        if (!span_slot) return;
        pending          = std::move(found->second->entries);
        pending_capacity = pending.capacity();
        state->m_spans.erase(found);
      }
      const _::PerfettoSpan *span = span_slot.as_deref();
      _::PerfettoPayload    *payload =
        new (std::nothrow) _::PerfettoPayload(span, std::move(pending), timestamp_ns, thread_id);
      if (!payload) {
        drop_local();
        return;
      }
      _::PerfettoPayloadOwner payload_owner(payload);
      payload->span_owner = std::move(span_slot);
      size_t retained     = sizeof(_::PerfettoPayload);
      retained            = _::perfetto_saturating_add(
        retained, _::perfetto_saturating_mul(pending_capacity, sizeof(_::PerfettoEnter)));
      submit(payload_owner, retained);
    } catch (...) {
      drop_local();
    }
  }

  void on_runtime(const xTraceRecord &record) noexcept {
    if (!current_state() || m_sample <= 0.0) return;
    uint64_t sample_id = record.trace_id;
    if (sample_id == 0) sample_id = record.task_id;
    if (sample_id == 0) sample_id = record.subject;
    if (sample_id != 0 && !_::perfetto_local_sample(sample_id, m_sample)) return;
    if (sample_id == 0 && !_::perfetto_local_sample(1, m_sample)) return;

    if (!m_writer) return;
    _::PerfettoRuntimePayload *payload = new (std::nothrow) _::PerfettoRuntimePayload(record);
    if (!payload) {
      drop_local();
      return;
    }
    _::PerfettoRuntimePayloadOwner payload_owner(payload);
    (void)m_writer->push(false, sizeof(_::PerfettoRuntimePayload), payload,
                         &_::encode_perfetto_runtime, &_::drop_perfetto_runtime);
    payload_owner.release();
  }
#endif

  io::Result<void> open() {
    if (m_writer) {
      return io::Result<void>(xpp::err, io::Error(io::ErrorKind::AlreadyExists));
    }
    if (!ensure_state()) return io::Result<void>(xpp::err, io::Error(io::ErrorKind::OutOfMemory));
    if (m_path_invalid || !m_path || m_path.unwrap().empty() || m_capacity_records == 0 ||
        m_capacity_bytes == 0 || !std::isfinite(m_sample) || m_sample < 0.0 || m_sample > 1.0) {
      return io::Result<void>(xpp::err, io::Error(io::ErrorKind::InvalidInput));
    }
    ensure_state()->m_rate = m_sample;

    xLogWriterOptions options = {};
    options.path              = m_path.unwrap().c_str();
    options.max_records       = m_capacity_records;
    options.max_bytes         = m_capacity_bytes;
    options.reserve_records   = 0;
    options.reserve_bytes     = 0;
    options.rotate_bytes      = 0;
    options.rotate_files      = 0;
    options.json_array        = true;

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
      const Stats writer     = m_writer->stats();
      result.accepted        = writer.accepted;
      result.dropped         = writer.dropped;
      result.errors          = writer.errors;
      result.pending_records = writer.pending_records;
      result.pending_bytes   = writer.pending_bytes;
    }
    if (m_state) {
      result.dropped = _::perfetto_counter_add(
        result.dropped, current_state()->m_dropped.load(std::memory_order_relaxed));
    }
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
  friend Perfetto perfetto(const char *path);

  Perfetto()
      : m_path_invalid(false), m_sample(1.0), m_capacity_records(_::kPerfettoDefaultRecords),
        m_capacity_bytes(_::kPerfettoDefaultBytes), m_state(none) {}

  _::PerfettoState *ensure_state() noexcept {
    if (m_state) return m_state.as_deref();
    try {
      m_state = Arc<_::PerfettoState>::make();
    } catch (...) {
      m_state = none;
    }
    return m_state.as_deref();
  }

  _::PerfettoState *current_state() const noexcept {
    return const_cast<_::PerfettoState *>(m_state.as_deref());
  }

#if X_TRACING
  static size_t find_entry(_::PerfettoSpan &span, uint64_t thread_id) noexcept {
    size_t index = span.entries.len();
    while (index != 0) {
      --index;
      if (span.entries[index].thread_id == thread_id) return index;
    }
    return SIZE_MAX;
  }

  static void remove_entry(_::PerfettoSpan &span, uint64_t flow_id) noexcept {
    size_t index = span.entries.len();
    while (index != 0) {
      --index;
      if (span.entries[index].flow_id == flow_id) {
        (void)span.entries.swap_remove(index);
        return;
      }
    }
  }
#endif

  void drop_local() noexcept {
    _::PerfettoState *state = current_state();
    if (state) _::perfetto_atomic_increment(state->m_dropped);
  }

  void submit(_::PerfettoPayloadOwner &owner, size_t retained) noexcept {
    _::PerfettoPayload *payload = owner.payload;
    if (!m_writer) {
      drop_local();
      return;
    }
    (void)m_writer->push(false, retained, payload, &_::encode_perfetto_payload,
                         &_::drop_perfetto_payload);
    owner.release();
  }

  Own<_::Writer>                m_writer;
  Option<CString>               m_path;
  bool                          m_path_invalid;
  double                        m_sample;
  size_t                        m_capacity_records;
  size_t                        m_capacity_bytes;
  Option<Arc<_::PerfettoState>> m_state;
};

/// Construct a bounded JSON-array Perfetto output. The path is copied.
inline Perfetto perfetto(const char *path) {
  Perfetto result;
  if (!path || path[0] == '\0') {
    result.m_path_invalid = true;
    return result;
  }
  result.m_path = Option<CString>(CString(path));
  return result;
}

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_PERFETTO_H
