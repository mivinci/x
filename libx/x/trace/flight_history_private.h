/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * flight_history_private.h - Bounded rolling history, single snapshot reader.
 */

#ifndef X_TRACE_FLIGHT_HISTORY_PRIVATE_H
#define X_TRACE_FLIGHT_HISTORY_PRIVATE_H

#include <x/trace/flight_recorder.h>

#if X_TRACING

XDEF_HANDLE(xFlightHistory);

XCAPI_LOCAL(int) xFlightHistoryOpen(size_t bytes, size_t shards, xFlightHistory *out);
XCAPI_LOCAL(void) xFlightHistoryDestroy(xFlightHistory history);
XCAPI_LOCAL(bool) xFlightHistoryWrite(xFlightHistory history, const xTraceRecord *event);
XCAPI_LOCAL(bool)
xFlightHistoryWriteOperation(xFlightHistory history, const xTraceRecord *event,
                             const char *operation, size_t size);
XCAPI_LOCAL(void) xFlightHistoryStop(xFlightHistory history);
XCAPI_LOCAL(void) xFlightHistoryStats(xFlightHistory history, xFlightStats *stats);
/** Pin the pre-trigger window while a delayed snapshot collects its tail. */
XCAPI_LOCAL(void) xFlightHistoryPin(xFlightHistory history);
/** Seal the readable prefix on each shard. The calling thread does no decoding. */
XCAPI_LOCAL(void) xFlightHistoryFreeze(xFlightHistory history, xFlightSnapshotInfo *info);
/** On the export thread only. Thaw even when the iterator could not be allocated. */
XCAPI_LOCAL(int)
xFlightHistoryRead(xFlightHistory history, uint64_t history_ns, xFlightSnapshotInfo *info,
                   const char *service, xFlightSnapshot *out);
XCAPI_LOCAL(void) xFlightHistoryThaw(xFlightHistory history, xFlightSnapshot snapshot);

#endif
#endif // X_TRACE_FLIGHT_HISTORY_PRIVATE_H
