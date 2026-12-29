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
#include <new>
#include <utility>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/compiler.h>
#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/sys/internal.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/field.h>
#include <xpp/tracing/format.h>
#include <xpp/tracing/layer.h>
#include <xpp/tracing/writer.h>
#include <xpp/vec.h>

#include <x/base/error.h>
#include <x/base/map.h>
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
  return static_cast<uint64_t>(::_getpid());
#else
  return static_cast<uint64_t>(::getpid());
#endif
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
        creator_thread(creator_thread) {}

  Text name_text() const noexcept {
    return Text(reinterpret_cast<const char *>(name.data()), name.size());
  }

  // Keep the count in the fallibly allocated span. The map owns one reference
  // until close or teardown, and each queued payload pins its own reference.
  PerfettoSpan *retain() noexcept {
    m_refs.fetch_add(1, std::memory_order_relaxed);
    return this;
  }

  void release() noexcept {
    if (m_refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
  }

  xpp::Vec<uint8_t>       name;
  OwnedFields             fields;
  const Context           context;
  uint64_t                started_ns;
  uint64_t                creator_thread;
  xpp::Vec<PerfettoEnter> entries;

private:
  std::atomic<size_t> m_refs{1};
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
  ~PerfettoState() {
    xMapIterate(
      m_spans,
      [](const void *, void *value, void *) {
        static_cast<PerfettoSpan *>(value)->release();
        return true;
      },
      nullptr);
    xMapDestroy(m_spans);
  }

  sys::_::Mutex m_mutex;

  // The caller holds m_mutex for the lookup and any changes to entries.
  PerfettoSpan *find_span(SpanId id) const noexcept {
    return static_cast<PerfettoSpan *>(xMapGet(m_spans, &id));
  }

  bool insert_span(PerfettoSpan *span) noexcept {
    if (!m_spans) {
      m_spans = xMapCreate(xMapType_Hash, 0, hash_id, same_id);
      if (!m_spans) return false;
    }
    // xMapSet on a duplicate would keep the old key and replace its owner.
    const SpanId *key = &span->context.span_id;
    if (xMapGet(m_spans, key) || xMapSet(m_spans, key, span) != xErrno_Ok) return false;
    span->retain();
    return true;
  }

  PerfettoSpan *remove_span(SpanId id) noexcept {
    return static_cast<PerfettoSpan *>(xMapDel(m_spans, &id));
  }

  uint64_t next_flow() noexcept {
    ++m_next_flow;
    if (m_next_flow == 0) ++m_next_flow;
    return m_next_flow;
  }

private:
  static uint64_t hash_id(const void *key) noexcept {
    const SpanId   id   = *static_cast<const SpanId *>(key);
    const uint64_t hash = (id ^ (id >> 32)) * UINT64_C(0x9e3779b97f4a7c15);
    return hash ^ (hash >> 32);
  }

  static bool same_id(const void *a, const void *b) noexcept {
    return *static_cast<const SpanId *>(a) == *static_cast<const SpanId *>(b);
  }

  xMap     m_spans     = nullptr;
  uint64_t m_next_flow = 0;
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
  PerfettoPayload(PerfettoPayloadKind kind_, uint64_t timestamp_ns_, uint64_t thread_id_) noexcept
      : kind(kind_), timestamp_ns(timestamp_ns_), thread_id(thread_id_) {}

  ~PerfettoPayload() {
    if (span) span->release();
  }
#endif

  PerfettoPayloadKind     kind;
  Option<Arc<OwnedEvent>> event;
#if X_TRACING
  PerfettoSpan    *span = nullptr;
  Own<OwnedFields> record_fields;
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
  uint64_t process_id = perfetto_process_id();
#if X_SIMULATION
  // Perfetto imports pid and tid as separate 32-bit identifiers. Preserve
  // the full logical ID in args while separating nodes on the timeline.
  if (thread_id >> 32) {
    process_id = thread_id >> 32;
    thread_id &= UINT32_MAX;
  }
#endif
  out.append_uint(process_id);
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
  out.append_literal(",\"args\":{\"trace_id\":\"");
  out.append_trace_id(span.context);
  out.append_literal("\",\"span_id\":\"");
  out.append_span_id(span.context.span_id, span.context);
  out.append_literal("\",\"parent_id\":\"");
  out.append_span_id(span.context.parent_id, span.context);
  out.append('"');
  if (include_span_fields) {
    out.append(',');
    perfetto_append_fields(out, span.fields.view());
  }
  if (!additional.empty()) {
    out.append(',');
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
    perfetto_append_span_args(out, span, payload.record_fields->view(), false);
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

inline void perfetto_append_runtime_args(FormatBuffer &out, const xTraceRecord &record,
                                         Text operation = {}) {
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
  // A 64-bit trace suffix loses precision in a JSON number in browsers.
  if (record.kind == xTraceKind_TraceBind)
    perfetto_append_id(out, record.value);
  else
    out.append_uint(record.value);
  if (!operation.empty()) {
    out.append_literal(",\"operation\":");
    append_json_text(out, operation);
  }
  out.append('}');
}

inline void perfetto_append_runtime(FormatBuffer &out, const xTraceRecord &record,
                                    Text operation = {}) {
  const char *kind = xTraceKindName(record.kind);
  perfetto_append_prefix(out, Text(kind), "xpp.runtime", "i", record.timestamp_ns,
                         record.thread_id);
  out.append_literal(",\"s\":\"t\"");
  perfetto_append_runtime_args(out, record, operation);
  out.append('}');
}

#endif

inline int encode_perfetto_payload(void *raw, const char **bytes, size_t *length) noexcept {
  PerfettoPayload *payload = static_cast<PerfettoPayload *>(raw);
  if (!payload || !bytes || !length) return EINVAL;
  *bytes  = nullptr;
  *length = 0;
  XPP_TRY {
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
    payload->formatted = out.finish();
    if (payload->formatted.empty()) return ENOMEM;
    const xpp::Span<const uint8_t> view = payload->formatted.as_bytes();
    *bytes                              = reinterpret_cast<const char *>(view.data());
    *length                             = view.size();
    return 0;
  }
  XPP_CATCH(...) {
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
  XPP_TRY {
    FormatBuffer out(384);
    perfetto_append_runtime(out, payload->record);
    payload->formatted = out.finish();
    if (payload->formatted.empty()) return ENOMEM;
    const xpp::Span<const uint8_t> view = payload->formatted.as_bytes();
    *bytes                              = reinterpret_cast<const char *>(view.data());
    *length                             = view.size();
    return 0;
  }
  XPP_CATCH(...) {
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
    if (!event || !state) return;
    if (!event->valid()) return drop_local();
    if (!state->sample_event(event->context())) return;

    Own<_::PerfettoPayload> payload(new (std::nothrow)
                                      _::PerfettoPayload(event, timestamp_ns, thread_id));
    if (!payload) return drop_local();
    size_t retained = sizeof(_::PerfettoPayload);
    retained        = _::perfetto_saturating_add(retained, sizeof(OwnedEvent));
    retained        = _::perfetto_saturating_add(retained, event->size_bytes());
    retained        = _::perfetto_saturating_add(retained, 2 * sizeof(size_t));
    submit(std::move(payload), retained);
  }

#if X_TRACING
  void on_new_span(const SpanData &span) noexcept {
    const uint64_t    thread_id = _::perfetto_thread_id();
    _::PerfettoState *state     = ensure_state();
    if (!state || !state->sample_span(span.context.trace_id)) return;
    XPP_TRY {
      Own<_::PerfettoPayload> payload(new (std::nothrow) _::PerfettoPayload(
        _::PerfettoPayloadKind::SpanBegin, span.started_ns, thread_id));
      if (!payload) return drop_local();
      payload->span = new (std::nothrow) _::PerfettoSpan(span, thread_id);
      auto *owned   = payload->span;
      if (!owned || !owned->fields.valid() || !_::try_copy_text(owned->name, span.name))
        return drop_local();
      {
        sys::_::Lock lock(state->m_mutex);
        if (!state->insert_span(owned)) return drop_local();
      }
      size_t retained = sizeof(_::PerfettoPayload);
      retained        = _::perfetto_saturating_add(retained, sizeof(_::PerfettoSpan));
      retained        = _::perfetto_saturating_add(retained, owned->name.size());
      retained        = _::perfetto_saturating_add(retained, owned->fields.size_bytes());
      submit(std::move(payload), retained);
    }
    XPP_CATCH(...) {
      drop_local();
    }
  }

  void on_record(SpanId id, Fields fields) noexcept {
    const uint64_t    timestamp_ns = xMonoNs();
    const uint64_t    thread_id    = _::perfetto_thread_id();
    _::PerfettoState *state        = current_state();
    if (!state || m_sample <= 0.0) return;
    XPP_TRY {
      Own<_::PerfettoPayload> payload;
      {
        sys::_::Lock lock(state->m_mutex);
        auto        *span = state->find_span(id);
        if (!span) return;
        payload.reset(new (std::nothrow) _::PerfettoPayload(_::PerfettoPayloadKind::SpanRecord,
                                                            timestamp_ns, thread_id));
        if (!payload) return drop_local();
        payload->span = span->retain();
      }
      payload->record_fields.reset(new (std::nothrow) OwnedFields(fields));
      if (!payload->record_fields || !payload->record_fields->valid()) return drop_local();
      size_t retained = sizeof(_::PerfettoPayload);
      retained        = _::perfetto_saturating_add(retained, sizeof(OwnedFields));
      retained        = _::perfetto_saturating_add(retained, payload->record_fields->size_bytes());
      submit(std::move(payload), retained);
    }
    XPP_CATCH(...) {
      drop_local();
    }
  }

  void on_enter(SpanId id) noexcept {
    const uint64_t    timestamp_ns = xMonoNs();
    const uint64_t    thread_id    = _::perfetto_thread_id();
    _::PerfettoState *state        = current_state();
    if (!state || m_sample <= 0.0) return;
    Own<_::PerfettoPayload> payload;
    {
      sys::_::Lock lock(state->m_mutex);
      auto        *span = state->find_span(id);
      if (!span) return;
      payload.reset(new (std::nothrow)
                      _::PerfettoPayload(_::PerfettoPayloadKind::Enter, timestamp_ns, thread_id));
      if (!payload) return drop_local();
      payload->entry.started_ns = timestamp_ns;
      payload->entry.thread_id  = thread_id;
      payload->entry.flow_id    = state->next_flow();
      if (span->entries.try_push(payload->entry).is_err()) return drop_local();
      payload->span = span->retain();
    }
    submit(std::move(payload), sizeof(_::PerfettoPayload));
  }

  void on_exit(SpanId id) noexcept {
    const uint64_t    timestamp_ns = xMonoNs();
    const uint64_t    thread_id    = _::perfetto_thread_id();
    _::PerfettoState *state        = current_state();
    if (!state || m_sample <= 0.0) return;
    Own<_::PerfettoPayload> payload;
    {
      sys::_::Lock lock(state->m_mutex);
      auto        *span = state->find_span(id);
      if (!span) return;
      const size_t index = find_entry(*span, thread_id);
      if (index == SIZE_MAX) return;
      const auto entry = span->entries.swap_remove(index);
      payload.reset(new (std::nothrow)
                      _::PerfettoPayload(_::PerfettoPayloadKind::Exit, timestamp_ns, thread_id));
      if (!payload) return drop_local();
      payload->entry = entry;
      payload->span  = span->retain();
    }
    submit(std::move(payload), sizeof(_::PerfettoPayload));
  }

  void on_close(SpanId id) noexcept {
    const uint64_t    timestamp_ns = xMonoNs();
    const uint64_t    thread_id    = _::perfetto_thread_id();
    _::PerfettoState *state        = current_state();
    if (!state || m_sample <= 0.0) return;
    _::PerfettoSpan *span;
    {
      sys::_::Lock lock(state->m_mutex);
      span = state->remove_span(id);
    }
    if (!span) return;
    // Removal transfers the map reference and exclusive access to entries.
    Own<_::PerfettoPayload> payload(new (std::nothrow) _::PerfettoPayload(
      _::PerfettoPayloadKind::Close, timestamp_ns, thread_id));
    if (!payload) {
      span->release();
      return drop_local();
    }
    payload->span         = span;
    payload->pending      = std::move(span->entries);
    const size_t retained = _::perfetto_saturating_add(
      sizeof(_::PerfettoPayload),
      _::perfetto_saturating_mul(payload->pending.capacity(), sizeof(_::PerfettoEnter)));
    submit(std::move(payload), retained);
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
    _::PerfettoState *state = ensure_state();
    if (!state) return io::Result<void>(xpp::err, io::Error(io::ErrorKind::OutOfMemory));
    if (m_path_invalid || !m_path || m_path.unwrap().empty() || m_capacity_records == 0 ||
        m_capacity_bytes == 0 || !std::isfinite(m_sample) || m_sample < 0.0 || m_sample > 1.0) {
      return io::Result<void>(xpp::err, io::Error(io::ErrorKind::InvalidInput));
    }
    state->m_rate = m_sample;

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
        m_capacity_bytes(_::kPerfettoDefaultBytes) {}

  _::PerfettoState *ensure_state() noexcept {
    if (m_state) return m_state.get();
    XPP_TRY {
      m_state.reset(new (std::nothrow) _::PerfettoState());
    }
    XPP_CATCH(...) {
      return nullptr;
    }
    return m_state.get();
  }

  _::PerfettoState *current_state() const noexcept {
    return m_state.get();
  }

#if X_TRACING
  static size_t find_entry(const _::PerfettoSpan &span, uint64_t thread_id) noexcept {
    size_t index = span.entries.len();
    while (index != 0) {
      --index;
      if (span.entries[index].thread_id == thread_id) return index;
    }
    return SIZE_MAX;
  }
#endif

  void drop_local() noexcept {
    _::PerfettoState *state = current_state();
    if (state) _::perfetto_atomic_increment(state->m_dropped);
  }

  void submit(Own<_::PerfettoPayload> payload, size_t retained) noexcept {
    if (!m_writer) return drop_local();
    (void)m_writer->push(false, retained, payload.release(), &_::encode_perfetto_payload,
                         &_::drop_perfetto_payload);
  }

  Own<_::Writer>        m_writer;
  Option<CString>       m_path;
  bool                  m_path_invalid;
  double                m_sample;
  size_t                m_capacity_records;
  size_t                m_capacity_bytes;
  Own<_::PerfettoState> m_state;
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
