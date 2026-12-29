/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * otlp.h - Bounded asynchronous OTLP/HTTP trace exporter.
 */

#ifndef XPP_TRACING_OTLP_H
#define XPP_TRACING_OTLP_H

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/scheduler.h>
#include <xpp/sync/notify.h>
#include <xpp/sys/internal.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/field.h>
#include <xpp/tracing/layer.h>
#include <xpp/vec.h>

#include <x/base/error.h>
#include <x/base/event.h>
#include <x/base/map.h>
#include <x/base/task.h>
#include <x/base/thread.h>
#include <x/base/time.h>

#if X_TRACING
#include <xpp/serde/protobuf.h>
#include <xpp/tracing/otlp_http.h>
#include <xpp/tracing/otlp_proto.h>
#endif

namespace xpp {
namespace tracing {
namespace _ {

struct OtlpOptions {
  size_t   records    = 2048;
  size_t   bytes      = 8 * 1024 * 1024;
  size_t   batch      = 128;
  uint32_t delay_ms   = 200;
  long     timeout_ms = 5000;
};

#if X_TRACING

// Reject oversized input before copying any borrowed bytes. The storage cost mirrors
// OwnedFields and includes both the field array and the referenced text and bytes.
inline bool otlp_fits(Fields fields, size_t limit, size_t &size) {
  size_t available = limit - size;
  if (fields.size() > available / sizeof(Field)) return false;
  available -= fields.size() * sizeof(Field);
  for (const auto &field : fields) {
    if (field.key.size() > available) return false;
    available -= field.key.size();
    const size_t bytes = value_size(field.value);
    if (bytes > available) return false;
    available -= bytes;
  }
  size = limit - available;
  return true;
}

struct OtlpUpdate {
  uint64_t    revision;
  OwnedFields fields;
};

struct OtlpRecord {
  explicit OtlpRecord(const SpanData &data)
      : context(data.context), start_ns(data.started_ns), initial(data.fields) {}

  static size_t measure(const SpanData &data, size_t limit) {
    size_t size = sizeof(OtlpRecord);
    if (size > limit) return 0;
    for (Text text : {data.name, data.service, data.tracestate}) {
      if (text.size() > limit - size) return 0;
      size += text.size();
    }
    return otlp_fits(data.fields, limit, size) ? size : 0;
  }

  static Own<OtlpRecord> capture(const SpanData &data, size_t size) {
    Own<OtlpRecord> result(new (std::nothrow) OtlpRecord(data));
    if (!result || !result->initial.valid() ||
        result->text.try_resize(size - sizeof(OtlpRecord) - result->initial.size_bytes(), 0)
          .is_err())
      return nullptr;
    size_t offset      = 0;
    result->name       = copy_text(result->text.data(), offset, data.name);
    result->service    = copy_text(result->text.data(), offset, data.service);
    result->tracestate = copy_text(result->text.data(), offset, data.tracestate);
    result->retained   = size;
    return result;
  }

  void finish(uint64_t now, uint64_t wall) noexcept {
    // Only elapsed time comes from the monotonic clock. Anchor both endpoints to
    // the same wall reading, before any time spent in the export queue.
    const uint64_t elapsed = now > start_ns ? now - start_ns : 0;
    start_ns               = wall > elapsed ? wall - elapsed : 0;
    end_ns                 = wall;
  }

  bool append(OtlpScopeSpans &group) {
    OtlpSpan span(context, name, tracestate, start_ns, end_ns);
    if (!span.append(initial.view())) return false;
    // Field updates may arrive out of order on different threads. Sort
    // on the worker using the sequence assigned under the span's lock.
    if (updates.len() > 1) {
      std::sort(updates.begin(), updates.end(),
                [](const OtlpUpdate &a, const OtlpUpdate &b) { return a.revision < b.revision; });
    }
    for (const auto &update : updates) {
      if (!span.append(update.fields.view())) return false;
    }
    return span.finish(context.role()) && group.spans.try_push(std::move(span)).is_ok();
  }

  Context         context;
  uint64_t        start_ns;
  uint64_t        end_ns = 0;
  Vec<uint8_t>    text;
  Text            name;
  Text            service;
  Text            tracestate;
  OwnedFields     initial;
  Vec<OtlpUpdate> updates;
  size_t          retained    = 0;
  bool            flush_after = false;
  OtlpRecord     *next        = nullptr;
};

class OtlpQueue {
public:
  OtlpQueue(CString endpoint, OtlpOptions options)
      : m_endpoint(std::move(endpoint)), m_options(options) {}

  ~OtlpQueue() {
    discard_active();
  }

  static io::Result<void> start(const Arc<OtlpQueue> &queue) {
    if (!queue->m_active || queue->m_batch.try_reserve(queue->m_options.batch).is_err())
      return err(io::Error(io::ErrorKind::OutOfMemory));
    auto *arg = new (std::nothrow) Arc<OtlpQueue>(queue);
    if (!arg) return err(io::Error(io::ErrorKind::OutOfMemory));
    xThread   thread;
    const int rc = xThreadCreate(&thread, &worker, arg);
    if (rc != 0) {
      delete arg;
      return err(io::Error::from_errno(rc > 0 ? rc : EIO));
    }
    // The worker owns arg from successful submission, even if it has already exited.
    xThreadDetach(thread);
    return ok;
  }

  void begin(const SpanData &span) {
    if (!span.context.distributed() || !span.context.sampled()) return;
    const SpanId id   = span.context.span_id;
    const size_t size = OtlpRecord::measure(span, m_options.bytes);
    // Reserve before copying. Many producers can hit the same full
    // queue, and none should allocate a doomed multi-megabyte payload.
    {
      sys::_::Lock lock(m_gate);
      if (m_closing || !size || !id || xMapLen(m_active) + m_capturing >= m_options.records ||
          size > m_options.bytes - m_active_bytes || xMapGet(m_active, &id)) {
        ++m_stats.dropped;
        return;
      }
      ++m_capturing;
      m_active_bytes += size;
    }
    Own<OtlpRecord> record;
    XPP_TRY {
      record = OtlpRecord::capture(span, size);
    }
    XPP_CATCH(...) {}
    sys::_::Lock lock(m_gate);
    --m_capturing;
    // The map borrows the key from its value. Updating a duplicate would orphan that key.
    if (!record || m_closing || xMapGet(m_active, &id) ||
        xMapSet(m_active, &record->context.span_id, record.get()) != xErrno_Ok) {
      m_active_bytes -= size;
      ++m_stats.dropped;
      return;
    }
    record.release();
  }

  void record(SpanId id, Fields fields, uint64_t revision) {
    if (fields.empty()) return;
    size_t size = 0;
    bool   fits = otlp_fits(fields, m_options.bytes, size);
    {
      sys::_::Lock lock(m_gate);
      if (m_closing || !xMapGet(m_active, &id)) return;
      fits = fits && size <= m_options.bytes - m_active_bytes;
      if (fits) m_active_bytes += size;
    }
    Option<OwnedFields> update;
    XPP_TRY {
      if (fits) update = OwnedFields(fields);
    }
    XPP_CATCH(...) {}
    Own<OtlpRecord> dropped;
    sys::_::Lock    lock(m_gate);
    if (fits) m_active_bytes -= size;
    if (m_closing) return;
    auto *span = static_cast<OtlpRecord *>(xMapGet(m_active, &id));
    if (!span) return;
    const size_t before = span->updates.capacity();
    if (!revision) revision = span->updates.len() + 1;
    if (update && update.unwrap().valid() &&
        span->updates.try_push(OtlpUpdate{revision, std::move(update).unwrap()}).is_ok()) {
      const size_t extra = (span->updates.capacity() - before) * sizeof(OtlpUpdate);
      const size_t left  = m_options.bytes - m_active_bytes;
      if (extra <= left && size <= left - extra) {
        span->retained += extra + size;
        m_active_bytes += extra + size;
        return;
      }
    }
    // A failed update discards the whole span, so stale attributes cannot reach the collector.
    dropped.reset(static_cast<OtlpRecord *>(xMapDel(m_active, &id)));
    m_active_bytes -= dropped->retained;
    ++m_stats.dropped;
  }

  void end(SpanId id) {
    Own<OtlpRecord>         record;
    Option<xpp::_::LoopRef> wake;
    {
      sys::_::Lock lock(m_gate);
      if (m_closing) return;
      record.reset(static_cast<OtlpRecord *>(xMapDel(m_active, &id)));
      if (!record) return;
      m_active_bytes -= record->retained;
      if (m_stats.pending_records >= m_options.records ||
          record->retained > m_options.bytes - m_stats.pending_bytes) {
        ++m_stats.dropped;
        return;
      }
      const auto now  = xMonoNs();
      const auto wall = std::chrono::system_clock::now().time_since_epoch();
      record->finish(now, std::chrono::duration_cast<std::chrono::nanoseconds>(wall).count());
      ++m_stats.accepted;
      ++m_stats.pending_records;
      m_stats.pending_bytes += record->retained;
      if (!m_head || m_stats.pending_records == m_options.batch) wake = m_loop;
      if (m_tail)
        m_tail->next = record.get();
      else
        m_head = record.get();
      m_tail = record.release();
    }
    if (wake) wake.as_deref()->wake();
  }

  Stats stats() const {
    sys::_::Lock lock(m_gate);
    return m_stats;
  }

  // Pin the exact prefix now, even for an unpolled or subsequently dropped promise.
  uint64_t publish(bool close) {
    Option<xpp::_::LoopRef> wake;
    uint64_t                target;
    {
      sys::_::Lock lock(m_gate);
      if (close) m_closing = true;
      target = m_flush = m_stats.accepted;
      if (m_tail) m_tail->flush_after = true;
      wake = m_loop;
    }
    if (wake) wake.as_deref()->wake();
    return target;
  }

  static Barrier barrier(Option<Arc<OtlpQueue>> queue, bool close) {
    if (!queue) return ready_ok();
    const auto     self   = queue.take();
    const uint64_t target = self->publish(close);
    // WaitList unlinks a cancelled listener. The worker and other listeners retain their
    // own handles, and the exporter retains no per-flush allocation.
    return sync::_::wait_for<io::Result<void>>(
      [self, target, close](sync::_::WaitList::Listener &listener,
                            const PromiseContext        &cx) -> Option<io::Result<void>> {
        sys::_::Lock lock(self->m_gate);
        if (self->m_finished || (!close && self->m_completed >= target)) {
          if (self->m_error && self->m_first_failed <= target)
            return io::Result<void>(err, self->m_error.unwrap());
          return io::Result<void>(ok);
        }
        self->m_waiters.listen(listener, cx);
        return none;
      });
  }

private:
  static uint64_t hash_id(const void *key) noexcept {
    const auto id = *static_cast<const SpanId *>(key);
    return id ^ (id >> 32);
  }
  static bool same_id(const void *a, const void *b) noexcept {
    return *static_cast<const SpanId *>(a) == *static_cast<const SpanId *>(b);
  }

  // Once closing is visible, producer hooks stop touching the map.
  void discard_active() noexcept {
    xMapIterate(
      m_active,
      [](const void *, void *value, void *) {
        delete static_cast<OtlpRecord *>(value);
        return true;
      },
      nullptr);
    xMapDestroy(m_active);
    m_active = nullptr;
  }

  // Keep outstanding system DNS work off the process-global pool. A
  // resolver may still be in getaddrinfo when an HTTP deadline expires.
  struct ExportLoop {
    ExportLoop() {
      const xTaskGroupConf limits{1, 1};
      group = xTaskGroupCreate(&limits);
      if (group) loop = xEventLoopCreateWithGroup(group);
      if (loop) xEventLoopEnter(loop);
    }
    ~ExportLoop() {
      if (loop) {
        xEventLoopLeave();
        xEventLoopDestroy(loop);
      }
      xTaskGroupDestroy(group);
    }
    ExportLoop(const ExportLoop &)            = delete;
    ExportLoop &operator=(const ExportLoop &) = delete;
    xTaskGroup  group                         = nullptr;
    xEventLoop  loop                          = nullptr;
  };

  static void *worker(void *arg) noexcept {
    Own<Arc<OtlpQueue>> owner(static_cast<Arc<OtlpQueue> *>(arg));
    OtlpQueue          &self    = **owner;
    bool                drained = false;
    ExportLoop          worker;
    XPP_TRY {
      if (worker.loop) {
        OtlpHttp client(self.m_options.timeout_ms);
        // LoopRef serializes a late producer wake with loop destruction.
        const auto &ref = xpp::_::LoopState::get(worker.loop);
        {
          sys::_::Lock lock(self.m_gate);
          self.m_loop = ref;
        }
        while (self.take_batch(worker.loop))
          self.send(client);
        drained = true;
      }
    }
    XPP_CATCH(...) {}
    // The client has settled all requests. Signal waiters before destroying
    // the private resolver group, which can wait on a platform DNS call.
    self.finish(drained);
    return nullptr;
  }

  bool take_batch(xEventLoop loop) {
    xTimer timer = nullptr;
    bool   due   = m_options.delay_ms == 0;
    for (;;) {
      sys::_::Lock lock(m_gate);
      if (m_closing && !m_head) return false;
      if (m_head && (due || m_closing || m_flush > m_completed ||
                     m_stats.pending_records >= m_options.batch)) {
        do {
          OtlpRecord *record = m_head;
          m_head             = record->next;
          m_batch.push_unchecked(Own<OtlpRecord>(record));
          if (record->flush_after) break;
        } while (m_head && m_batch.len() < m_options.batch);
        if (!m_head) m_tail = nullptr;
        lock.unlock();
        if (timer && !due) xTimerStop(timer);
        return true;
      }
      const bool arm = m_head && !timer;
      lock.unlock();
      if (arm) {
        timer = xTimerStart([](void *arg) { *static_cast<bool *>(arg) = true; }, &due, nullptr,
                            m_options.delay_ms, 0);
        if (!timer) {
          due = true;
          continue;
        }
      }
      xEventLoopRun(loop, X_RUN_WAIT);
    }
  }

  io::Result<Vec<uint8_t>> encode() {
    OtlpRequest request;
    Text        previous;
    for (const auto &record : m_batch) {
      if (request.resources.empty() || previous != record->service) {
        if (request.resources.try_push(OtlpResourceSpans(record->service)).is_err())
          return err(io::Error(io::ErrorKind::OutOfMemory));
        previous = record->service;
      }
      if (!record->append(request.resources.last().unwrap().scope))
        return err(io::Error(io::ErrorKind::OutOfMemory));
    }
    // Bound the encoded payload independently of the retained span budget.
    auto bytes = serde::protobuf::encode(request, 0, 64 * 1024 * 1024);
    if (!bytes) return err(io::Error(io::ErrorKind::LimitExceeded));
    return ok(std::move(bytes).unwrap());
  }

  void send(OtlpHttp &client) {
    size_t retained = 0;
    for (const auto &record : m_batch)
      retained += record->retained;
    const size_t count    = m_batch.len();
    size_t       rejected = count;
    auto         bytes    = encode();
    m_batch.clear();
    auto result = bytes ? client.post(m_endpoint, *bytes, m_options.timeout_ms, rejected)
                        : io::Result<void>(err, bytes.unwrap_err());
    {
      sys::_::Lock lock(m_gate);
      if (!result) {
        if (!m_error) {
          m_error        = result.unwrap_err();
          m_first_failed = m_completed + 1;
        }
        ++m_stats.errors;
        m_stats.dropped += rejected;
      }
      m_completed += count;
      m_stats.pending_records -= count;
      m_stats.pending_bytes -= retained;
    }
    m_waiters.wake_all();
  }

  void finish(bool drained) noexcept {
    {
      sys::_::Lock lock(m_gate);
      if (!drained) {
        // Loop setup or worker failure must settle every outstanding barrier.
        m_closing = true;
        if (!m_error) {
          m_error        = io::Error(io::ErrorKind::Other);
          m_first_failed = m_stats.pending_records ? m_completed + 1 : m_completed;
        }
        ++m_stats.errors;
        m_stats.dropped += m_stats.pending_records;
        m_stats.pending_records = m_stats.pending_bytes = 0;
      }
      m_stats.dropped += xMapLen(m_active);
      m_tail = nullptr;
      m_loop = none;
    }
    discard_active();
    m_batch.clear();
    while (m_head) {
      Own<OtlpRecord> record(m_head);
      m_head = record->next;
    }
    {
      sys::_::Lock lock(m_gate);
      m_finished = true;
    }
    m_waiters.wake_all();
  }

  const CString           m_endpoint;
  const OtlpOptions       m_options;
  mutable sys::_::Mutex   m_gate;
  Option<xpp::_::LoopRef> m_loop;
  sync::_::WaitList       m_waiters;
  xMap                    m_active       = xMapCreate(xMapType_Hash, 0, hash_id, same_id);
  size_t                  m_active_bytes = 0;
  size_t                  m_capturing    = 0;
  OtlpRecord             *m_head         = nullptr;
  OtlpRecord             *m_tail         = nullptr;
  Vec<Own<OtlpRecord>>    m_batch;
  Stats                   m_stats;
  uint64_t                m_flush        = 0;
  uint64_t                m_completed    = 0;
  uint64_t                m_first_failed = 0;
  Option<io::Error>       m_error;
  bool                    m_closing  = false;
  bool                    m_finished = false;
};

#endif // X_TRACING

} // namespace _

/// A move-only OTLP/HTTP layer. Registration starts one worker. Span hooks copy borrowed
/// fields and enqueue completed distributed, sampled spans without waiting for network I/O.
/// Dropping the layer initiates a drain. Await close() to observe the final export result.
class Otlp {
public:
  Otlp(const Otlp &)            = delete;
  Otlp &operator=(const Otlp &) = delete;
  Otlp(Otlp &&) noexcept        = default;
  Otlp &operator=(Otlp &&other) noexcept {
    if (this != &other) {
      Otlp old(std::move(*this));
      m_options = other.m_options;
#if X_TRACING
      m_endpoint = std::move(other.m_endpoint);
      m_queue    = std::move(other.m_queue);
#endif
    }
    return *this;
  }
  ~Otlp() {
#if X_TRACING
    if (m_queue) m_queue.as_deref()->publish(true);
#endif
  }

  /// Apply the limits independently to active spans and to queued plus in-flight spans.
  Otlp &capacity(size_t records, size_t bytes) & noexcept {
    m_options.records = records;
    m_options.bytes   = bytes;
    return *this;
  }
  Otlp &&capacity(size_t records, size_t bytes) && noexcept {
    return std::move(capacity(records, bytes));
  }

  /// Send up to max_spans together. Flush and close bypass the coalescing delay.
  Otlp &batch(size_t max_spans, uint32_t delay_ms = 200) & noexcept {
    m_options.batch    = max_spans;
    m_options.delay_ms = delay_ms;
    return *this;
  }
  Otlp &&batch(size_t max_spans, uint32_t delay_ms = 200) && noexcept {
    return std::move(batch(max_spans, delay_ms));
  }

  /// Total HTTP deadline per batch, including retry delays.
  Otlp &timeout(long ms) & noexcept {
    m_options.timeout_ms = ms;
    return *this;
  }
  Otlp &&timeout(long ms) && noexcept {
    return std::move(timeout(ms));
  }

#if X_TRACING
  io::Result<void> open() {
    if (m_queue) return err(io::Error(io::ErrorKind::AlreadyExists));
    if (!m_endpoint) return err(m_endpoint.unwrap_err());
    if (!m_options.records || !m_options.bytes || !m_options.batch || m_options.timeout_ms <= 0 ||
        m_options.timeout_ms > INT32_MAX)
      return err(io::Error(io::ErrorKind::InvalidInput));
    if (m_options.batch > m_options.records) m_options.batch = m_options.records;
    auto queue  = Arc<_::OtlpQueue>::make(*m_endpoint, m_options);
    auto opened = _::OtlpQueue::start(queue);
    if (opened) m_queue = std::move(queue);
    return opened;
  }

  void on_new_span(const SpanData &data) {
    if (m_queue) m_queue.as_deref()->begin(data);
  }
  void on_record(SpanId id, Fields fields, uint64_t revision = 0) {
    if (m_queue) m_queue.as_deref()->record(id, fields, revision);
  }
  void on_close(SpanId id) {
    if (m_queue) m_queue.as_deref()->end(id);
  }

  /// Accepted and pending count completed spans. Dropped counts admission losses,
  /// incomplete spans at shutdown and spans rejected by the collector.
  Stats stats() const {
    return m_queue ? m_queue.as_deref()->stats() : Stats{};
  }

  /// Publish a barrier immediately. Dropping the wait leaves the export running.
  Promise<io::Result<void>> flush() {
    return _::OtlpQueue::barrier(m_queue, false);
  }

  /// Stop admission immediately. Resolve after the final batch and HTTP client teardown.
  /// An outstanding platform DNS call can finish later on the private worker.
  Promise<io::Result<void>> close() {
    return _::OtlpQueue::barrier(m_queue, true);
  }
#else
  io::Result<void> open() {
    return err(io::Error::from_xerrno(xErrno_NotSupported));
  }
  // Keep the span consumer signature available for Registry::with's compile-time check.
  void  on_new_span(const SpanData &) noexcept {}
  void  on_record(SpanId, Fields) noexcept {}
  void  on_close(SpanId) noexcept {}
  Stats stats() const noexcept {
    return {};
  }
  Promise<io::Result<void>> flush() {
    return _::ready_ok();
  }
  Promise<io::Result<void>> close() {
    return _::ready_ok();
  }
#endif

private:
  friend Otlp    otlp(Text endpoint);
  _::OtlpOptions m_options;
#if X_TRACING
  explicit Otlp(Text endpoint) : m_endpoint(_::otlp_endpoint(endpoint)) {}
  io::Result<CString>       m_endpoint;
  Option<Arc<_::OtlpQueue>> m_queue;
#else
  explicit Otlp(Text) {}
#endif
};

/// Copy an HTTP(S) collector endpoint. A bare origin uses /v1/traces. A custom path is
/// used as supplied. Registration requires X_TRACING.
inline Otlp otlp(Text endpoint) {
  return Otlp(endpoint);
}

} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_OTLP_H
