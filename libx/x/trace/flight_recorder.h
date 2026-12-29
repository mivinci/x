/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * flight_recorder.h - Rolling native event history and asynchronous snapshots.
 */

#ifndef X_TRACE_FLIGHT_RECORDER_H
#define X_TRACE_FLIGHT_RECORDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <x/base/base.h>
#include <x/base/trace.h>
#include <x/trace/tracer.h>

XDEF_HANDLE(xFlightRecorder);
XDEF_HANDLE(xFlightSnapshot);

#ifdef _WIN32
typedef wchar_t xFlightChar;
#else
typedef char xFlightChar;
#endif

XDEF_ENUM(xFlightTrigger){
  xFlightTrigger_Manual,
  xFlightTrigger_SlowPoll,
  xFlightTrigger_SlowRequest,
  xFlightTrigger_LateTimer,
};

typedef struct xFlightSnapshotInfo {
  uint64_t       begin_ns; /**< First retained event, or end_ns when empty. */
  uint64_t       end_ns;   /**< Monotonic upper bound at capture. */
  uint64_t       records;
  uint64_t       bytes;       /**< Compact record bytes before JSON encoding. */
  uint64_t       overwritten; /**< Cumulative history evictions at capture. */
  uint64_t       dropped;     /**< Cumulative recording losses at capture. */
  uint64_t       trigger_ns;
  uint64_t       subject;
  uint64_t       duration_ns;
  double         sample_rate; /**< Effective rate after the subscriber ceiling. */
  xFlightTrigger trigger;
} xFlightSnapshotInfo;

typedef struct xFlightStats {
  uint64_t recorded;
  uint64_t overwritten;
  uint64_t dropped;
  uint64_t snapshots;
  uint64_t errors;
  uint64_t suppressed;
  uint64_t trigger_misses;
  bool     busy;
} xFlightStats;

/** Called on the export thread. Borrow both arguments until return.
 * Return zero on success or an errno value to discard the partial file. */
typedef int (*xFlightEncodeFunc)(FILE *output, xFlightSnapshot snapshot);
/** Runs on the exporter. The info pointer is borrowed for the callback.
 * A successful return from xFlightRecorderSnapshot guarantees one completion. */
typedef void (*xFlightDoneFunc)(void *arg, int error, const xFlightSnapshotInfo *info);

typedef struct xFlightOptions {
  size_t             capacity_bytes; /**< Total preallocated block budget. */
  size_t             shards;
  double             sample_rate;
  uint64_t           history_ms;   /**< Zero keeps all available history. */
  uint64_t           slow_poll_us; /**< Zero disables the corresponding trigger. */
  uint64_t           slow_request_ms;
  uint64_t           timer_late_us;
  uint64_t           cooldown_ms;
  uint64_t           post_trigger_ms;
  const xFlightChar *directory; /**< Copied on open. Required for automatic captures. */
  size_t             max_files; /**< Limit for automatic captures by this recorder. */
  xFlightEncodeFunc  encode;
} xFlightOptions;

#if X_TRACING

/** On success the caller owns *out. The optional downstream sink is retained
 * and receives its usual records independently of recorder sampling.
 * Flight-only detail events stay out of the live delivery queue. */
XCAPI(int) xFlightRecorderOpen(const xFlightOptions *options, xTraceContext downstream,
                               xFlightRecorder *out);
/** Like xFlightRecorderOpen, copying a UTF-8 service name for the encoder. */
XCAPI(int) xFlightRecorderOpenNamed(const xFlightOptions *options, xTraceContext downstream,
                                    const char *service, xFlightRecorder *out);
/** Borrow the zero-ID context. Retain copies used beyond the recorder's lifetime. */
XCAPI(xTraceContext) xFlightRecorderContext(xFlightRecorder recorder);
XCAPI(xFlightStats)  xFlightRecorderGetStats(xFlightRecorder recorder);
/** Freeze now and export asynchronously. The path is copied before return.
 * Zero transfers arg to done, called once outside locks, even on write failure.
 * On error (including EBUSY) the caller retains arg and no callback runs. */
XCAPI(int) xFlightRecorderSnapshot(xFlightRecorder recorder, const xFlightChar *path,
                                   xFlightDoneFunc done, void *arg);
/** Only during encode. Read up to capacity events in timestamp order. */
XCAPI(size_t) xFlightSnapshotRead(xFlightSnapshot snapshot, xTraceRecord *records, size_t capacity);
/** During encode, advance the same iterator as xFlightSnapshotRead by one
 * event. Return false at the end. Span begins retain the first 256 bytes of
 * the operation, or fewer for shorter labels. The borrowed bytes are valid
 * until encode returns and may contain embedded NULs. No terminator is added.
 * The optional operation and size outputs yield NULL and zero for unlabeled events. */
XCAPI(bool)                xFlightSnapshotNext(xFlightSnapshot snapshot, xTraceRecord *record,
                                               const char **operation, size_t *size);
XCAPI(xFlightSnapshotInfo) xFlightSnapshotGetInfo(xFlightSnapshot snapshot);
/** Borrow the service name during encode. NULL for unnamed recorders. */
XCAPI(const char *) xFlightSnapshotService(xFlightSnapshot snapshot);
/** Wait for the current export. An idle recorder reports the last export result
 * so automatic errors remain observable until a successful retry. Closing ends
 * the post-trigger window and stops recording. Live downstream delivery continues.
 * done is called exactly once, possibly inline, outside recorder locks. */
XCAPI(void) xFlightRecorderFlush(xFlightRecorder recorder, bool close, xTraceDoneFunc done,
                                 void *arg);
/** Stop admission and release the opening reference. Pending exports finish
 * independently. Retained contexts remain safe and inert. */
XCAPI(void) xFlightRecorderDestroy(xFlightRecorder recorder);

#endif
#endif // X_TRACE_FLIGHT_RECORDER_H
