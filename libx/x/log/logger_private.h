/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * logger_private.h - Internal structures for the async logger
 */

#ifndef XLOG_LOGGER_PRIVATE_H
#define XLOG_LOGGER_PRIVATE_H

#include <stdint.h>
#include <stdio.h>

#include <x/base/atomic.h>
#include <x/base/mpsc.h>
#include <x/base/thread.h>
#include <x/log/logger.h>

/* ── Default flush interval (ms) ── */

#define XLOG_DEFAULT_FLUSH_MS 100

/* ── Bounded global freelist size for log entries ── */

#ifndef XLOG_FREELIST_SIZE
#define XLOG_FREELIST_SIZE 64
#endif

enum xLogNodeKind_ {
  xLogNodeKind_Entry = 0,
  xLogNodeKind_Flush = 1,
};

/* Common prefix shared by queued entries and stack-resident flush markers.
 * The consumer reads @kind first and never dereferences a marker past the
 * point where it wakes the waiting thread. */
struct xLogNode_ {
  xMpsc link; /**< MPSC queue linkage */
  int   kind; /**< xLogNodeKind_ values */
};

struct xLogEntry_ {
  struct xLogNode_   node;                     /**< Queue header                    */
  xLogLevel          level;                    /**< Severity of this entry          */
  int                len;                      /**< Bytes written (excl NUL)        */
  char               buf[XLOG_ENTRY_BUF_SIZE]; /**< Pre-formatted message          */
  struct xLogEntry_ *free_next;                /**< Freelist linkage                */
};

/* ── Global freelist ──
 * The shared head is protected by a short spinlock. A lock-free Treiber
 * stack is unsafe here because a producer that pops a slot and rewrites the
 * MPSC link in its first word can invalidate a concurrently captured next
 * pointer. xSlabMt uses the same lock for the same reason. */

struct xLogFreeList_ {
  struct xLogEntry_ *head;
  int                count;
  int                lock;
};

/* Global freelist instance (defined in logger.c). XCAPI_LOCAL drops the
 * explicit `extern` because the macro itself expands to `extern ...`. */
XCAPI(struct xLogFreeList_) g_entry_freelist;

/* ── Stack-resident cross-thread flush marker ── */

struct xLogFlush_ {
  struct xLogNode_ node; /**< MPSC control node behind prior entries */
  int              done; /**< Set under flush_mu after fflush          */
};

/* ── Logger instance ── */

struct xLogger_ {
  /* Event loop */
  xEventLoop loop;

  /* Output */
  FILE *fp;   /**< Target file, or stderr          */
  char *path; /**< Heap-copied file path, or NULL  */

  /* Mode & level */
  xLogMode  mode;
  xLogLevel level;

  /* MPSC queue (producer: any thread, consumer: loop thread) */
  xMpsc *head;
  xMpsc *tail;

  /* Timer mode fields */
  xTimer   timer; /**< Active timer handle, or NULL    */
  uint64_t flush_interval_ms;

  /* Notify / Mixed mode fields */
  int          pipe_rfd; /**< Pipe read end (-1 if unused)    */
  int          pipe_wfd; /**< Pipe write end (-1 if unused)   */
  xEventSource pipe_src; /**< Registered event source         */

  /* File rotation */
  size_t max_size;
  int    max_files;
  size_t written; /**< Bytes written to current file   */

  /* Synchronous flush request wakeup */
  int          flush_req_rfd;
  int          flush_req_wfd;
  xEventSource flush_req_src;

  /* Queue completion barrier. Producers publish entries normally through
   * xMpscPush; publication counts track records not yet fflush'd. A flush
   * marker is queued on the same MPSC queue after the caller's boundary, so
   * the consumer observes it only after all earlier entries are written.
   * Cross-thread callers wait for their marker under flush_mu. */
  int       pending;
  xMutex    drain_mu;
  xMutex    flush_mu;
  xCond     flush_cv;
  int       waiters;
  int       destroying;
  uintptr_t creator;
};

/* ── Internal helpers (defined in logger.c) ── */

static inline struct xLogger_ *lgr(xLogger handle) {
  return (struct xLogger_ *)handle;
}

#endif /* XLOG_LOGGER_PRIVATE_H */
