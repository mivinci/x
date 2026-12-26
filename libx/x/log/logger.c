/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * logger.c - Async logging implementation
 *
 * Implements the three operating modes (Timer / Notify / Mixed), log
 * entry formatting, file rotation, synchronous flush, and xbase/log
 * bridging.
 */

#include "logger_private.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <x/base/atomic.h>
#include <x/base/event_private.h>
#include <x/base/log.h>
#include <x/base/mpsc.h>
#include <x/base/thread.h>
#include <x/base/time.h>
#include <x/log/logger.h>
#if X_TRACING
#include <x/base/trace.h>
#endif

/* ── Level name table ── */

static const char *level_names[] = {"DEBUG", "INFO ", "WARN ", "ERROR", "FATAL"};

/* ── Forward declarations ── */

static void logger_drain(struct xLogger_ *lg, xMpsc *stop);
static void logger_rotate(struct xLogger_ *lg);
static void logger_timer_cb(void *arg);
static void logger_pipe_cb(int fd, xEventMask mask, void *arg);
static void logger_flush_req_cb(int fd, xEventMask mask, void *arg);
static void logger_notify(struct xLogger_ *lg);
static void logger_request_wake(struct xLogger_ *lg);
static void logger_format_entry(struct xLogEntry_ *entry, xLogLevel level, const char *fmt,
                                va_list ap);
static void logger_format_bridge(struct xLogEntry_ *entry, const char *msg);
static void logger_finish_entry(struct xLogEntry_ *entry);
static int  logger_make_pipe(int fds[2]);
static void logger_write_entry(struct xLogger_ *lg, const char *buf, int len);
static void logger_format_timestamp(char *buf, size_t cap);

/* ── Global short-locked entry freelist ── */

struct xLogFreeList_ g_entry_freelist = {
  .head  = NULL,
  .count = 0,
  .lock  = 0,
};

static void entry_pool_lock(void) {
  for (;;) {
    int expected = 0;
    if (xAtomicCasWeak(&g_entry_freelist.lock, &expected, 1, xAtomicAcquire)) return;
    while (xAtomicLoad(&g_entry_freelist.lock, xAtomicRelaxed)) {}
  }
}

static void entry_pool_unlock(void) {
  xAtomicStore(&g_entry_freelist.lock, 0, xAtomicRelease);
}

static uintptr_t logger_owner(struct xLogger_ *lg) {
  struct xEventLoop_ *loop  = (struct xEventLoop_ *)lg->loop;
  uintptr_t           owner = xAtomicLoad(&loop->timer_owner, xAtomicAcquire);
  return owner ? owner : lg->creator;
}

static int logger_destroying(struct xLogger_ *lg) {
  return xAtomicLoad(&lg->destroying, xAtomicAcquire);
}

static void logger_publish(struct xLogger_ *lg, struct xLogNode_ *node) {
  xAtomicFetchAdd(&lg->pending, 1, xAtomicRelaxed);
  xMpscPush(&lg->head, &lg->tail, &node->link);
}

/* Allocate an entry: pop one from the short-locked freelist, fallback to
 * malloc.  The lock closes the ABA race unavoidable with a raw Treiber
 * stack when a released entry's first word is overwritten by the caller. */
static struct xLogEntry_ *entry_alloc(void) {
  entry_pool_lock();
  struct xLogEntry_ *e = g_entry_freelist.head;
  if (e) {
    g_entry_freelist.head = e->free_next;
    g_entry_freelist.count--;
  }
  entry_pool_unlock();
  if (!e) e = (struct xLogEntry_ *)malloc(sizeof(struct xLogEntry_));
  if (e) e->node.kind = xLogNodeKind_Entry;
  return e;
}

/* Return an entry to the shared freelist, or free it when the pool is full. */
static void entry_free(struct xLogEntry_ *e) {
  entry_pool_lock();
  if (g_entry_freelist.count >= XLOG_FREELIST_SIZE) {
    entry_pool_unlock();
    free(e);
    return;
  }
  e->free_next          = g_entry_freelist.head;
  g_entry_freelist.head = e;
  g_entry_freelist.count++;
  entry_pool_unlock();
}

/* ═══════════════════════════════════════════════════════════════════
 *  Create / Destroy
 * ═══════════════════════════════════════════════════════════════════ */

xLogger xLoggerCreate(xLoggerConf conf) {
  if (!conf.loop) return NULL;

  int entered = xEventLoopCurrent() != conf.loop;
  if (entered) xEventLoopEnter(conf.loop);

  struct xLogger_ *lg = calloc(1, sizeof(*lg));
  if (!lg) {
    if (entered) xEventLoopLeave();
    return NULL;
  }

  lg->loop              = conf.loop;
  lg->mode              = conf.mode;
  lg->level             = conf.level;
  lg->max_size          = conf.max_size;
  lg->max_files         = conf.max_files;
  lg->flush_interval_ms = conf.flush_interval_ms ? conf.flush_interval_ms : XLOG_DEFAULT_FLUSH_MS;
  lg->head              = NULL;
  lg->tail              = NULL;
  lg->timer             = NULL;
  lg->pipe_rfd          = -1;
  lg->pipe_wfd          = -1;
  lg->pipe_src          = NULL;
  lg->flush_req_rfd     = -1;
  lg->flush_req_wfd     = -1;
  lg->flush_req_src     = NULL;
  lg->pending           = 0;
  lg->destroying        = 0;
  lg->waiters           = 0;
  lg->creator           = loop_thread_id();
  xMutexInit(&lg->drain_mu);
  xMutexInit(&lg->flush_mu);
  xCondInit(&lg->flush_cv);

  /* Copy path */
  if (conf.path) {
    lg->path = strdup(conf.path);
    if (!lg->path) goto fail;
  }

  /* Open file or use stderr */
  if (lg->path) {
    lg->fp = fopen(lg->path, "a");
    if (!lg->fp) goto fail;
    /* Recover written offset for rotation */
    fseek(lg->fp, 0, SEEK_END);
    lg->written = (size_t)ftell(lg->fp);
  } else {
    lg->fp      = stderr;
    lg->written = 0;
  }

  /* Timer mode: register periodic timer */
  if (lg->mode == xLogMode_Timer || lg->mode == xLogMode_Mixed) {
    lg->timer = xTimerStart(logger_timer_cb, lg, NULL, lg->flush_interval_ms, 0);
    if (!lg->timer) goto fail;
  }

  /* Notify / Mixed mode: create pipe */
  if (lg->mode == xLogMode_Notify || lg->mode == xLogMode_Mixed) {
    int fds[2];
    if (logger_make_pipe(fds) != 0) goto fail;
    lg->pipe_rfd = fds[0];
    lg->pipe_wfd = fds[1];
    lg->pipe_src = xEventAdd(lg->pipe_rfd, xEvent_Read, logger_pipe_cb, lg);
    if (!lg->pipe_src) goto fail;
  }

  /* Flush request pipe (for synchronous flush from any thread) */
  {
    int fds[2];
    if (logger_make_pipe(fds) != 0) goto fail;
    lg->flush_req_rfd = fds[0];
    lg->flush_req_wfd = fds[1];
    lg->flush_req_src = xEventAdd(lg->flush_req_rfd, xEvent_Read, logger_flush_req_cb, lg);
    if (!lg->flush_req_src) goto fail;
  }

  if (entered) xEventLoopLeave();
  return (xLogger)lg;

fail:
  if (lg->flush_req_src) (void)xEventDel(lg->flush_req_src);
  if (lg->flush_req_rfd >= 0) close(lg->flush_req_rfd);
  if (lg->flush_req_wfd >= 0) close(lg->flush_req_wfd);
  if (lg->pipe_src) (void)xEventDel(lg->pipe_src);
  if (lg->pipe_rfd >= 0) close(lg->pipe_rfd);
  if (lg->pipe_wfd >= 0) close(lg->pipe_wfd);
  if (lg->timer) (void)xTimerStop(lg->timer);
  if (lg->fp && lg->fp != stderr) fclose(lg->fp);
  free(lg->path);
  xCondDestroy(&lg->flush_cv);
  xMutexDestroy(&lg->flush_mu);
  xMutexDestroy(&lg->drain_mu);
  free(lg);
  if (entered) xEventLoopLeave();
  return NULL;
}

void xLoggerDestroy(xLogger logger) {
  if (!logger) return;
  struct xLogger_ *lg      = lgr(logger);
  int              entered = xEventLoopCurrent() != lg->loop;
  if (entered) xEventLoopEnter(lg->loop);

  /* Prevent new flush registrations, but do not wait for already-registered
   * waiters yet: their markers still sit in the queue and need this thread
   * to drain and complete them before they can unlink and return. */
  xMutexLock(&lg->flush_mu);
  xAtomicStore(&lg->destroying, 1, xAtomicRelease);
  /* Wake the owner loop so registered waiters can be serviced first. */
  logger_request_wake(lg);
  xMutexUnlock(&lg->flush_mu);

  /* Cancel timer and retract event sources before the owner stops running. */
  if (lg->timer) {
    (void)xTimerStop(lg->timer);
    lg->timer = NULL;
  }
  if (lg->pipe_src) {
    (void)xEventDel(lg->pipe_src);
    lg->pipe_src = NULL;
  }
  if (lg->pipe_rfd >= 0) {
    close(lg->pipe_rfd);
    lg->pipe_rfd = -1;
  }
  if (lg->pipe_wfd >= 0) {
    close(lg->pipe_wfd);
    lg->pipe_wfd = -1;
  }
  if (lg->flush_req_src) {
    (void)xEventDel(lg->flush_req_src);
    lg->flush_req_src = NULL;
  }
  if (lg->flush_req_rfd >= 0) {
    close(lg->flush_req_rfd);
    lg->flush_req_rfd = -1;
  }
  if (lg->flush_req_wfd >= 0) {
    close(lg->flush_req_wfd);
    lg->flush_req_wfd = -1;
  }

  /* Drain all queued entries and flush markers through a tail snapshot,
   * calling fflush at the end before we allow stack markers to unlink. */
  logger_drain(lg, NULL);
  if (lg->fp) fflush(lg->fp);

  /* Waiters unlink their stack-resident marker and notify this destroyer
   * before touching any logger state again. */
  xMutexLock(&lg->flush_mu);
  while (lg->waiters)
    xCondWait(&lg->flush_cv, &lg->flush_mu);
  xMutexUnlock(&lg->flush_mu);

  /* Close file */
  if (lg->fp && lg->fp != stderr) fclose(lg->fp);

  xCondDestroy(&lg->flush_cv);
  xMutexDestroy(&lg->flush_mu);
  xMutexDestroy(&lg->drain_mu);
  free(lg->path);
  free(lg);
  if (entered) xEventLoopLeave();
}

/* ═══════════════════════════════════════════════════════════════════
 *  Timer mode
 * ═══════════════════════════════════════════════════════════════════ */

static void logger_timer_cb(void *arg) {
  struct xLogger_ *lg = (struct xLogger_ *)arg;
  if (!logger_destroying(lg)) logger_drain(lg, NULL);

  /* Re-arm timer */
  lg->timer = xTimerStart(logger_timer_cb, lg, NULL, lg->flush_interval_ms, 0);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Notify mode (pipe)
 * ═══════════════════════════════════════════════════════════════════ */

static void logger_pipe_cb(int fd, xEventMask mask, void *arg) {
  (void)mask;
  struct xLogger_ *lg = (struct xLogger_ *)arg;
  if (logger_destroying(lg)) return;

  /* Drain pipe */
  char drain[64];
  while (read(fd, drain, sizeof(drain)) > 0) {}

  logger_drain(lg, NULL);
}

static void logger_notify(struct xLogger_ *lg) {
  if (lg->pipe_wfd >= 0) {
    char c = 1;
    (void)write(lg->pipe_wfd, &c, 1);
  }
}

/* ═══════════════════════════════════════════════════════════════════
 *  Core logging function
 * ═══════════════════════════════════════════════════════════════════ */

void xLoggerLog(xLogger logger, xLogLevel level, const char *fmt, ...) {
  struct xLogger_ *lg = lgr(logger);
  if (!lg) return;

  /* Level filter */
  if (level < lg->level) return;
  if (logger_destroying(lg)) return;

  /* Fatal path: synchronous write + abort */
  if (level == xLogLevel_Fatal) {
    struct xLogEntry_ *entry = entry_alloc();
    if (!entry) abort();
    va_list ap;
    va_start(ap, fmt);
    logger_format_entry(entry, level, fmt, ap);
    va_end(ap);

    /* Write directly */
    if (lg->fp) {
      fwrite(entry->buf, 1, (size_t)entry->len, lg->fp);
      lg->written += (size_t)entry->len;
      fflush(lg->fp);
    }
    entry_free(entry);
    abort();
    return; /* unreachable */
  }

  /* Async path: format on calling thread, enqueue */
  struct xLogEntry_ *entry = entry_alloc();
  if (!entry) return; /* drop on OOM */

  va_list ap;
  va_start(ap, fmt);
  logger_format_entry(entry, level, fmt, ap);
  va_end(ap);

  logger_publish(lg, &entry->node);

  /* Notify based on mode */
  switch (lg->mode) {
  case xLogMode_Notify:
    logger_notify(lg);
    break;
  case xLogMode_Mixed:
    if (level >= xLogLevel_Error) logger_notify(lg);
    break;
  default: /* Timer: no notification */
    break;
  }
}

/* ═══════════════════════════════════════════════════════════════════
 *  Queue drain: stop at a flush marker or the queue tail snapshot
 * ═══════════════════════════════════════════════════════════════════ */

/* Drain through all entries published before @stop (or through the tail
 * snapshot when NULL). Regular callbacks bound a large burst by taking a
 * tail snapshot once, then continue down to that closed boundary without
 * chasing later writes. */
static void logger_drain_locked(struct xLogger_ *lg, xMpsc *stop) {
  int count = 0;
  if (stop == NULL) return;

  for (;;) {
    xMpsc *node = xMpscPop(&lg->head, &lg->tail);
    if (node == NULL) {
      /* A producer may have exchanged tail but not published the link.
       * Wait for xMpscPop rather than returning with a marker in limbo. */
      continue;
    }
    int last = node == stop;
    count++;
    struct xLogNode_ *common = xContainerOf(node, struct xLogNode_, link);
    if (common->kind == xLogNodeKind_Flush) {
      struct xLogFlush_ *marker = (struct xLogFlush_ *)common;
      if (lg->fp) fflush(lg->fp);
      xAtomicFetchSub(&lg->pending, count, xAtomicRelease);
      xMutexLock(&lg->flush_mu);
      marker->done = 1;
      xCondBroadcast(&lg->flush_cv);
      xMutexUnlock(&lg->flush_mu);
      /* marker is stack-owned: once broadcast, never access it again. */
      if (last) return;
      count = 0;
      continue;
    }
    struct xLogEntry_ *entry = (struct xLogEntry_ *)common;
    logger_write_entry(lg, entry->buf, entry->len);
    entry_free(entry);
    if (last) break;
  }
  if (lg->fp) fflush(lg->fp);
  xAtomicFetchSub(&lg->pending, count, xAtomicRelease);
}

/* The owner, timer and pipes can briefly reside on different threads while a
 * loop is handed off. Serialize their tail snapshots and MPSC pops before
 * doing stdio work; producers continue without this mutex. */
static void logger_drain(struct xLogger_ *lg, xMpsc *stop) {
  xMutexLock(&lg->drain_mu);
  if (stop == NULL) stop = xAtomicLoad(&lg->tail, xAtomicAcquire);
  logger_drain_locked(lg, stop);
  xMutexUnlock(&lg->drain_mu);
}

static void logger_write_entry(struct xLogger_ *lg, const char *buf, int len) {
  if (!lg->fp || len <= 0) return;

  size_t n = fwrite(buf, 1, (size_t)len, lg->fp);
  lg->written += n;

  /* Check rotation */
  if (lg->max_size > 0 && lg->max_files > 1 && lg->written >= lg->max_size) {
    logger_rotate(lg);
  }
}

/* ═══════════════════════════════════════════════════════════════════
 *  File rotation
 * ═══════════════════════════════════════════════════════════════════ */

static void logger_rotate(struct xLogger_ *lg) {
  if (!lg->path) return; /* stderr: no rotation */

  fclose(lg->fp);
  lg->fp = NULL;

  /* Stack buffers for rename operations.  The suffix is at most
   * ".<max_files>" which fits comfortably in 16 extra bytes. */
  size_t plen = strlen(lg->path);
  size_t cap  = plen + 16;
  char   old_path[cap];
  char   new_path[cap];

  /* Delete the oldest file: path.{max_files-1} */
  snprintf(old_path, cap, "%s.%d", lg->path, lg->max_files - 1);
  remove(old_path);

  /* Cascade rename: path.{i-1} -> path.{i} */
  for (int i = lg->max_files - 1; i >= 2; i--) {
    snprintf(old_path, cap, "%s.%d", lg->path, i - 1);
    snprintf(new_path, cap, "%s.%d", lg->path, i);
    rename(old_path, new_path);
  }

  /* Rename current -> path.1 */
  snprintf(new_path, cap, "%s.1", lg->path);
  rename(lg->path, new_path);

  /* Reopen */
  lg->fp      = fopen(lg->path, "a");
  lg->written = 0;
}

/* ═══════════════════════════════════════════════════════════════════
 *  Synchronous flush
 * ═══════════════════════════════════════════════════════════════════ */

static void logger_flush_req_cb(int fd, xEventMask mask, void *arg) {
  (void)mask;
  struct xLogger_ *lg = (struct xLogger_ *)arg;

  /* Drain the request pipe */
  char drain[64];
  while (read(fd, drain, sizeof(drain)) > 0) {}

  logger_drain(lg, NULL);
}

void xLoggerFlush(xLogger logger) {
  if (!logger) return;
  struct xLogger_ *lg = lgr(logger);

  if (logger_destroying(lg)) return;
  if (logger_owner(lg) == loop_thread_id()) {
    /* No self-marker: a tail snapshot is already an unconditional boundary
     * for the owner, and cannot wait behind its own stack frame. */
    logger_drain(lg, NULL);
    return;
  }

  struct xLogFlush_ marker = {
    .node = {.kind = xLogNodeKind_Flush},
  };
  xMutexLock(&lg->flush_mu);
  if (logger_destroying(lg)) {
    xMutexUnlock(&lg->flush_mu);
    return;
  }
  if (xAtomicLoad(&lg->pending, xAtomicAcquire) == 0) {
    xMutexUnlock(&lg->flush_mu);
    return;
  }
  lg->waiters++;
  logger_publish(lg, &marker.node);
  logger_request_wake(lg);
  while (!marker.done)
    xCondWait(&lg->flush_cv, &lg->flush_mu);
  lg->waiters--;
  if (lg->waiters == 0) xCondBroadcast(&lg->flush_cv);
  xMutexUnlock(&lg->flush_mu);
}

static void logger_format_header(char *buf, size_t cap, xLogLevel level) {
  char ts[32];
  logger_format_timestamp(ts, sizeof(ts));

  int n = snprintf(buf, cap, "%s %s ", ts, level_names[level]);
  if (n < 0) n = 0;
  if ((size_t)n >= cap) return;
#if X_TRACING
  xTraceContext trace = xTraceCurrent();
  if (trace.trace_id != 0) {
    if ((size_t)n < cap)
      n += snprintf(buf + n, cap - (size_t)n, "trace_id=0x%" PRIx64 " ", trace.trace_id);
  }
  if (trace.span_id != 0 && (size_t)n < cap) {
    n += snprintf(buf + n, cap - (size_t)n, "span_id=0x%" PRIx64 " ", trace.span_id);
  }
#endif
}

static void logger_format_entry(struct xLogEntry_ *entry, xLogLevel level, const char *fmt,
                                va_list ap) {
  entry->level          = level;
  entry->node.link.next = NULL;

  char header[XLOG_ENTRY_BUF_SIZE];
  logger_format_header(header, sizeof(header), level);
  if (header[0] == '\0') {
    entry->len = 0;
    return;
  }

  int n = snprintf(entry->buf, sizeof(entry->buf), "%s", header);
  if (n < 0) n = 0;
  if ((size_t)n >= sizeof(entry->buf)) n = (int)sizeof(entry->buf) - 1;
  if ((size_t)n < sizeof(entry->buf)) {
    vsnprintf(entry->buf + n, sizeof(entry->buf) - (size_t)n, fmt, ap);
  }
  logger_finish_entry(entry);
}

static void logger_format_bridge(struct xLogEntry_ *entry, const char *msg) {
  entry->level          = xLogLevel_Info;
  entry->node.link.next = NULL;

  char header[XLOG_ENTRY_BUF_SIZE];
  logger_format_header(header, sizeof(header), xLogLevel_Info);
  int n = snprintf(entry->buf, sizeof(entry->buf), "%s", header);
  if (n < 0) n = 0;
  if ((size_t)n >= sizeof(entry->buf)) n = (int)sizeof(entry->buf) - 1;
  if ((size_t)n < sizeof(entry->buf)) {
    snprintf(entry->buf + n, sizeof(entry->buf) - (size_t)n, "%s", msg ? msg : "(null)");
  }
  logger_finish_entry(entry);
}

static void logger_finish_entry(struct xLogEntry_ *entry) {
  entry->len = (int)strlen(entry->buf);
  if ((size_t)entry->len + 1 < sizeof(entry->buf)) {
    entry->buf[entry->len] = '\n';
    entry->len++;
    entry->buf[entry->len] = '\0';
  }
}

/* ═══════════════════════════════════════════════════════════════════
 *  xbase/log bridging
 * ═══════════════════════════════════════════════════════════════════ */

static __thread xLogger tl_logger;

static void bridge_callback(const char *msg, const char *backtrace, void *userdata) {
  (void)backtrace;
  xLogger logger = (xLogger)userdata;
  if (!logger) return;

  /* The message from xLog() is already formatted. We treat it as Info
   * level unless it came from a fatal xLog() call (but fatal calls
   * abort() inside xLog itself, so we just log as Error here). */
  struct xLogger_ *lg = lgr(logger);
  if (logger_destroying(lg)) return;

  /* Respect the logger's level filter */
  if (xLogLevel_Info < lg->level) return;

  struct xLogEntry_ *entry = entry_alloc();
  if (!entry) return;

  logger_format_bridge(entry, msg);
  logger_publish(lg, &entry->node);

  /* Notify based on mode */
  switch (lg->mode) {
  case xLogMode_Notify:
    logger_notify(lg);
    break;
  case xLogMode_Mixed:
    /* Bridge messages are treated as Info, no urgent notify */
    break;
  default:
    break;
  }
}

void xLoggerEnter(xLogger logger) {
  tl_logger = logger;
  xLogSetCallback(bridge_callback, logger);
}

void xLoggerLeave(void) {
  tl_logger = NULL;
  xLogSetCallback(NULL, NULL);
}

xLogger xLoggerCurrent(void) {
  return tl_logger;
}

/* ═══════════════════════════════════════════════════════════════════
 *  Utility helpers
 * ═══════════════════════════════════════════════════════════════════ */

static int logger_make_pipe(int fds[2]) {
  if (pipe(fds) != 0) return -1;

  /* Set both ends non-blocking */
  for (int i = 0; i < 2; i++) {
    int flags = fcntl(fds[i], F_GETFL, 0);
    if (flags < 0) goto fail;
    if (fcntl(fds[i], F_SETFL, flags | O_NONBLOCK) < 0) goto fail;
  }
  return 0;

fail:
  close(fds[0]);
  close(fds[1]);
  return -1;
}

static void logger_request_wake(struct xLogger_ *lg) {
  if (lg->flush_req_wfd >= 0) {
    char c = 1;
    (void)write(lg->flush_req_wfd, &c, 1);
  }
}

static void logger_format_timestamp(char *buf, size_t cap) {
  if (cap == 0) return;
  buf[0] = '\0';

  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);

  struct tm tm;
  localtime_r(&ts.tv_sec, &tm);

  int n = (int)strftime(buf, cap, "%Y-%m-%d %H:%M:%S", &tm);
  if (n > 0 && (size_t)n + 5 <= cap) {
    snprintf(buf + n, cap - (size_t)n, ".%03d", (int)(ts.tv_nsec / 1000000));
  }
}
