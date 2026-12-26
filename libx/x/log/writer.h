/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * writer.h - Bounded asynchronous structured-output writer
 */

#ifndef XLOG_WRITER_H
#define XLOG_WRITER_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>

typedef struct xLogWriter_ *xLogWriter;

typedef struct xLogWriterOptions {
  // NULL selects stderr; non-stderr paths are copied by xLogWriterOpen.
  const char *path;
  size_t      max_records;
  size_t      max_bytes;
  size_t      reserve_records;
  size_t      reserve_bytes;
  size_t      rotate_bytes;
  unsigned    rotate_files;
  bool        json_array;
} xLogWriterOptions;

typedef struct xLogWriterStats {
  uint64_t accepted;
  uint64_t dropped;
  uint64_t errors;
  size_t   pending_records;
  size_t   pending_bytes;
} xLogWriterStats;

/** Encode a borrowed byte view from payload. Return zero or an errno value. */
typedef int (*xLogEncodeFunc)(void *payload, const char **bytes, size_t *length);
/** Release payload. Called exactly once, outside writer locks. */
typedef void (*xLogDropFunc)(void *payload);
/** Confirm a flush or close boundary. Called exactly once, outside locks. */
typedef void (*xLogFlushFunc)(void *context, int error);

/**
 * Open a writer. On success, *out owns a handle and zero is returned. On
 * failure, *out is NULL and an errno value is returned. Errors are errno
 * values and zero means success.
 */
XCAPI(int) xLogWriterOpen(const xLogWriterOptions *options, xLogWriter *out);

/**
 * Take ownership of payload and queue it for asynchronous encoding and
 * writing. Returns true if admitted and false if dropped, including when
 * the writer is closed. drop is called exactly once outside all locks,
 * including on failure.
 */
XCAPI(bool) xLogWriterPush(xLogWriter writer, bool priority, size_t size_bytes, void *payload,
                           xLogEncodeFunc encode, xLogDropFunc drop);

/**
 * Publish a completion barrier for records accepted before this call.
 * done(context, error) runs asynchronously exactly once after those records
 * are drained, written, and the output stream is flushed. error is sticky:
 * after any output failure, later barriers receive the same error.
 */
XCAPI(void) xLogWriterFlush(xLogWriter writer, xLogFlushFunc done, void *context);

/**
 * Stop accepting new records and publish a close barrier. Returns
 * immediately; done(context, error) runs exactly once after draining.
 * Repeated or concurrent calls are supported.
 */
XCAPI(void) xLogWriterClose(xLogWriter writer, xLogFlushFunc done, void *context);

/** Snapshot aggregate counters and pending admitted records/bytes. */
XCAPI(xLogWriterStats) xLogWriterGetStats(xLogWriter writer);

/**
 * Release one handle. Waits for the consumer to finish draining and closes
 * the output. Safe as the final action of a completion callback on the
 * consumer thread: the consumer thread finishes independently.
 */
XCAPI(void) xLogWriterDestroy(xLogWriter writer);

#endif
