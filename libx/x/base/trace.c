/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * trace.c - Low-level native tracing primitives.
 */

#include "trace.h"

#include "trace_private.h"

#if X_TRACING

#include <errno.h>
#include <string.h>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#include <x/base/atomic.h>
#include <x/base/time.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

#if defined(_MSC_VER)
#define X_TRACE_TLS __declspec(thread)
#else
#define X_TRACE_TLS __thread
#endif

static const char *const kTraceKindNames[xTraceKind_Count] = {
  "task.submit",        "task.enqueue",     "task.poll.begin",     "task.poll.end",
  "task.wake",          "task.yield",       "task.steal",          "task.cancel",
  "task.finish",        "task.publish",     "work.submit",         "work.begin",
  "work.end",           "work.publish",     "sync.wait",           "sync.wake",
  "sync.cancel",        "tcp.connect",      "tcp.accept",          "tcp.read",
  "tcp.write",          "tcp.close",        "tls.handshake.begin", "tls.handshake.end",
  "http.request.begin", "http.request.end", "http.response.begin", "http.response.end",
  "worker.park",        "worker.unpark",    "worker.spin.begin",   "worker.spin.end",
  "worker.steal",       "worker.queue",     "task.budget.exhausted", "timer.fire",
  "io.poll.begin",      "io.poll.end",      "service.begin",     "service.queue",
  "service.admit",      "service.retry",    "service.end",
#if X_SIMULATION
  "sim.step",           "sim.packet",
#endif
};

static uint64_t gTraceNextId;
static uint64_t gTraceNextThreadId;

static X_TRACE_TLS uint64_t      tlTraceThreadId;
static X_TRACE_TLS xTraceContext tlTraceContext;

static uint64_t trace_increment_counter(uint64_t *counter) {
#if defined(__GNUC__) || defined(__clang__)
  return __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED);
#elif defined(_MSC_VER)
  return (uint64_t)_InterlockedIncrement64((volatile __int64 *)counter);
#else
#error "Unsupported compiler for tracing counters"
#endif
}

static uint64_t trace_next_nonzero(uint64_t *counter) {
  uint64_t id = trace_increment_counter(counter);
  while (id == 0)
    id = trace_increment_counter(counter);
  return id;
}

const char *xTraceKindName(xTraceKind kind) {
  if (kind < 0 || kind >= xTraceKind_Count) return "unknown";
  return kTraceKindNames[kind];
}

uint64_t xTraceNextId(void) {
  return trace_next_nonzero(&gTraceNextId);
}

uint64_t xTraceThreadId(void) {
#if X_SIMULATION
  uint64_t worker = xSimWorkerId();
  if (worker) return worker;
#endif
  if (tlTraceThreadId == 0) tlTraceThreadId = trace_next_nonzero(&gTraceNextThreadId);
  return tlTraceThreadId;
}

xTraceContext xTraceCurrent(void) {
  return tlTraceContext;
}

xTraceContext xTraceSwap(xTraceContext next) {
  xTraceContext previous = tlTraceContext;
  tlTraceContext         = next;
  return previous;
}

void xTraceRetain(xTraceContext context) {
  if (context.sink && context.sink->retain) context.sink->retain(context.sink);
}

void xTraceRelease(xTraceContext context) {
  if (context.sink && context.sink->release) context.sink->release(context.sink);
}

void xTraceRecordAt(xTraceContext context, xTraceKind kind, uint64_t subject, uint64_t value) {
  int saved_errno = errno;
  if (kind >= 0 && kind < xTraceKind_Count && xTraceSinkAccepts(context.sink, kind) &&
      context.sink->record) {
    xTraceRecord record;
    record.timestamp_ns = xMonoNs();
    record.thread_id    = xTraceThreadId();
    record.trace_id     = context.trace_id;
    record.span_id      = context.span_id;
    record.task_id      = context.task_id;
    record.subject      = subject;
    record.value        = value;
    record.kind         = kind;
    context.sink->record(context.sink, &record);
  }
  errno = saved_errno;
}

bool xTraceSample(uint64_t id, double rate) {
  if (!(rate > 0.0)) return false;
  if (rate >= 1.0) return true;

  uint64_t hash = id + UINT64_C(0x9e3779b97f4a7c15);
  hash          = (hash ^ (hash >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  hash          = (hash ^ (hash >> 27)) * UINT64_C(0x94d049bb133111eb);
  hash          = hash ^ (hash >> 31);

  double unit = (double)(hash >> 11) * (1.0 / 9007199254740992.0);
  return unit < rate;
}

#endif // X_TRACING
