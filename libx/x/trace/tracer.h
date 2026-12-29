/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tracer.h - Bounded native tracing buffer with asynchronous batch delivery.
 */

#ifndef X_TRACE_TRACER_H
#define X_TRACE_TRACER_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/trace.h>

typedef struct xTracer_ *xTracer;

typedef void (*xTraceBatchFunc)(void *arg, const xTraceRecord *records, size_t count);
typedef void (*xTraceDoneFunc)(void *arg, int error);
/** Release callback-owned resources once after the last consume or done.
 * Never called when xTracerOpen fails. */
typedef void (*xTraceDropFunc)(void *arg);

#if X_TRACING

/** Open a tracer with bounded independent shard rings. *out owns the
 * initial reference on success and is set to NULL on error. */
XCAPI(int) xTracerOpen(size_t shards, size_t per_shard, double sample_rate, xTraceBatchFunc consume,
                       void *arg, xTraceDropFunc drop, xTracer *out);
/** Borrowed zero-ID context holding this tracer's sink without retaining it. */
XCAPI(xTraceContext) xTracerContext(xTracer tracer);
/** Wrap a borrowed sink with a deterministic native sample filter. The
 * returned context owns one reference, released with xTraceRelease().
 * Use for unbound work when remote trace decisions bypass root sampling. */
XCAPI(int) xTraceFilterOpen(xTraceContext source, double rate, xTraceContext *out);
/** Publish an asynchronous boundary for every record accepted before this
 * call. done runs exactly once after dispatch; later records do not extend
 * the boundary. May complete synchronously when no work is pending. */
XCAPI(void) xTracerFlush(xTracer tracer, xTraceDoneFunc done, void *arg);
/** Snapshot the number of records dropped because a shard was full. */
XCAPI(uint64_t) xTracerDropped(xTracer tracer);
/** Stop accepting, drain, join the consumer, and release the initial
 * reference. Retained sinks stay inert until released. */
XCAPI(void) xTracerDestroy(xTracer tracer);

#endif

#endif // X_TRACE_TRACER_H
