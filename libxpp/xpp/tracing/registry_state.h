/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_REGISTRY_STATE_H
#define XPP_TRACING_REGISTRY_STATE_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/compiler.h>
#include <xpp/io/error.h>
#include <xpp/tracing/barrier_batch.h>
#include <xpp/tracing/layer.h>
#include <xpp/vec.h>

#include <x/base/trace.h>
#if X_TRACING
#include <x/trace/flight_recorder.h>
#include <x/trace/tracer.h>
#endif

namespace xpp {
namespace tracing {
namespace _ {

struct RegistryState {
private:
  Arc<LayerSet>         m_set;
  Arc<BarrierBatch>     m_close;
  xTracer               m_tracer;
#if X_TRACING
  xFlightRecorder m_recorder = nullptr;
  xTraceContext   m_default  = {};
#endif
  const double          m_root_rate;
  std::atomic<uint64_t> m_gate;
  double                m_native_rate;

  void start_close() {
    m_close->submit(true, m_tracer);
  }

#if X_TRACING
  static void consume(void *arg, const xTraceRecord *records, size_t count) {
    XPP_TRY {
      if (arg == nullptr || records == nullptr || count == 0) return;
      const Arc<LayerSet> &set = *static_cast<Arc<LayerSet> *>(arg);
      if (set->closing.load(std::memory_order_acquire)) return;

      for (size_t index = 0; index < count; ++index) {
        const xTraceRecord &record    = records[index];
        const uint64_t      sample_id = record.trace_id != 0
                                          ? record.trace_id
                                          : (record.task_id != 0 ? record.task_id : record.subject);
        for (size_t layer_index = 0; layer_index < set->layers.len(); ++layer_index) {
          Layer &layer = set->layers[layer_index];
          if (!layer.runtime()) continue;
          const double layer_rate = layer.sample_rate();
          const double rate       = layer_rate < set->rate ? layer_rate : set->rate;
          if (!xTraceSample(sample_id, rate)) continue;
          layer.runtime_record(record);
        }
      }
    }
    XPP_CATCH(...) {}
  }

  static void drop(void *arg) {
    delete static_cast<Arc<LayerSet> *>(arg);
  }
#endif

public:
  RegistryState(Vec<Layer> &&input, double rate, CString name = {})
      : m_set(Arc<LayerSet>::make(std::move(input))), m_close(Arc<BarrierBatch>::make(m_set)),
        m_tracer(nullptr), m_root_rate(rate), m_gate(0), m_native_rate(0.0), layers(m_set->layers),
        service(std::move(name)) {
    // A sampled remote parent can arrive even when this service samples
    // zero local roots. Leave native consumers available for that request.
    m_set->rate = service.empty() ? rate : 1.0;
  }

  ~RegistryState() {
#if X_TRACING
    xTraceRelease(m_default);
    if (m_recorder) xFlightRecorderDestroy(m_recorder);
    if (m_tracer != nullptr) xTracerDestroy(m_tracer);
#endif
  }

  io::Result<void> open(size_t shards, size_t per_shard) {
#if X_TRACING
    Layer *recorder = nullptr;
#endif
    // Reject an unsupported configuration before opening any file outputs.
    for (size_t index = 0; index < layers.len(); ++index) {
      if (!layers[index].recorder()) continue;
#if X_TRACING
      if (recorder) return io::Result<void>(xpp::err, io::Error(io::ErrorKind::InvalidInput));
      recorder = &layers[index];
#else
      return io::Result<void>(xpp::err, io::Error::from_xerrno(xErrno_NotSupported));
#endif
    }

    double max_runtime_rate = 0.0;
    for (size_t index = 0; index < layers.len(); ++index) {
      Layer &layer = layers[index];
      io::Result<void> opened = layer.open();
      if (opened.is_err()) return opened;
      if (!layer.runtime()) continue;
      const double layer_rate = layer.sample_rate();
      if (layer_rate > max_runtime_rate) max_runtime_rate = layer_rate;
    }
    m_native_rate = max_runtime_rate < m_set->rate ? max_runtime_rate : m_set->rate;

#if X_TRACING
    if (m_native_rate > 0.0) {
      Arc<LayerSet> *callback_arg = new (std::nothrow) Arc<LayerSet>(m_set);
      if (!callback_arg) return io::Result<void>(xpp::err, io::Error(io::ErrorKind::OutOfMemory));

      xTracer   opened_tracer = nullptr;
      const int error = xTracerOpen(shards, per_shard, m_native_rate, &RegistryState::consume,
                                    callback_arg, &RegistryState::drop, &opened_tracer);
      if (error != 0) {
        delete callback_arg;
        return io::Result<void>(xpp::err, io::Error::from_errno(error));
      }
      m_tracer = opened_tracer;
    }
    if (recorder) {
      const auto   bind      = recorder->recorder();
      const double requested = recorder->sample_rate();
      const double rate      = requested < m_set->rate ? requested : m_set->rate;
      const int    error     = bind(recorder->identity(), shards, rate, xTracerContext(m_tracer),
                                    service.c_str(), &m_recorder);
      if (error) return io::Result<void>(xpp::err, io::Error::from_errno(error));
      if (rate > m_native_rate) m_native_rate = rate;
    }
    if (!service.empty() && m_native_rate > 0) {
      const int error = xTraceFilterOpen(native_context(true), m_root_rate, &m_default);
      if (error) return io::Result<void>(xpp::err, io::Error::from_errno(error));
    }
#else
    (void)shards;
    (void)per_shard;
#endif
    return io::Result<void>(xpp::ok);
  }

  double native_sample_rate() const {
    return m_native_rate;
  }

  xTraceContext native_context(bool distributed = false) const {
    xTraceContext context = xTraceContext();
#if X_TRACING
    if (!closed() && m_native_rate > 0.0) {
      if (!distributed && !service.empty()) return m_default;
      context = m_recorder ? xFlightRecorderContext(m_recorder) : xTracerContext(m_tracer);
    }
#else
    (void)distributed;
#endif
    return context;
  }

  Stats stats() const {
    Stats total;
    for (size_t index = 0; index < layers.len(); ++index)
      total += layers[index].stats();
#if X_TRACING
    if (m_tracer != nullptr) total.runtime_dropped += xTracerDropped(m_tracer);
#endif
    return total;
  }

  bool enter(bool completing = false) {
    uint64_t current = m_gate.load(std::memory_order_acquire);
    while (!(current & 1u) || (completing && current != 1u)) {
      if (m_gate.compare_exchange_weak(current, current + 2u, std::memory_order_acq_rel,
                                       std::memory_order_acquire))
        return true;
    }
    return false;
  }

  void leave() {
    const uint64_t previous = m_gate.fetch_sub(2u, std::memory_order_acq_rel);
    if (previous == 3u) start_close();
  }

  bool closed() const {
    return (m_gate.load(std::memory_order_acquire) & 1u) != 0;
  }

  Barrier barrier(bool close) {
    if (close) {
      const uint64_t previous = m_gate.fetch_or(1u, std::memory_order_acq_rel);
      if (previous == 0u) start_close();
      return BarrierBatch::wait(m_close);
    }

    if (!enter()) return BarrierBatch::wait(m_close);
    struct LeaveGuard {
      explicit LeaveGuard(RegistryState *state) : self(state) {}
      ~LeaveGuard() {
        self->leave();
      }
      RegistryState *self;
    } guard(this);

    const Arc<BarrierBatch> batch = Arc<BarrierBatch>::make(m_set);
    batch->submit(false, m_tracer);
    return BarrierBatch::wait(batch);
  }

  Vec<Layer> &layers;
  const CString service;
};

} // namespace _
} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_REGISTRY_STATE_H
