/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * trace_private.h - Internal sink vtable shared by xbase and xtrace.
 */

#ifndef XBASE_TRACE_PRIVATE_H
#define XBASE_TRACE_PRIVATE_H

#include <x/base/trace.h>

/*
 * A sink starts with one creation reference, owned by the component that
 * created it.  Copies of xTraceContext may retain additional references;
 * those copies must release them before their storage is discarded and keep
 * the sink allocation alive until the last release.  Stopping acceptance is
 * independent of reference count: retained sinks become inert after their
 * producer stops, then release their final storage when the last reference
 * is dropped.
 *
 * record is called from arbitrary threads, including under low-level locks,
 * and must not invoke user callbacks or allocate on the fast path.
 */
struct xTraceSink_ {
  void (*retain)(xTraceSink sink);
  void (*release)(xTraceSink sink);
  void (*record)(xTraceSink sink, const xTraceRecord *record);
  bool details; /* Opt in to high-frequency worker, timer and backend events. */
  /* Optional bounded copy of a span label into a recorder. */
  void (*span_begin)(xTraceSink sink, const xTraceRecord *record, const char *label, size_t size);
};

#if X_TRACING
/* Extra scheduler probes must not compete for space in a live subscriber's
 * delivery queue when a recorder is installed in front of that subscriber. */
XCAPI_INLINE(bool) xTraceSinkAccepts(xTraceSink sink, xTraceKind kind) {
#if X_SIMULATION
  if (kind == xTraceKind_SimStep || kind == xTraceKind_SimPacket) return sink && sink->details;
#endif
  return sink && (kind < xTraceKind_WorkerPark || kind > xTraceKind_IoPollEnd || sink->details);
}

#define X_TRACE_DETAIL(kind, subject, value)               \
  do {                                                     \
    xTraceContext _detail = xTraceCurrent();               \
    if (_detail.sink && _detail.sink->details)             \
      xTraceRecordAt(_detail, (kind), (subject), (value)); \
  } while (0)
#else
#define X_TRACE_DETAIL(kind, subject, value) ((void)0)
#endif

#endif // XBASE_TRACE_PRIVATE_H
