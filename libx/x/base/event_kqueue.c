/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_kqueue.c - kqueue-based event loop backend (edge-triggered)
 */

#ifdef X_HAS_KQUEUE

#include "event_private.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/event.h>
#include <sys/types.h>

#include <x/base/log.h>

/* ───────────────────── Helpers ───────────────────── */

static int set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) return -1;
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* Darwin's zero timespec can still sleep for a timer tick on an empty
 * queue. Only kevent64 has an explicit immediate flag, and Darwin rejects
 * mixing the two event formats on the same descriptor. */
#if defined(__APPLE__) && defined(KEVENT_FLAG_IMMEDIATE)
#define X_KQUEUE_64 1
typedef struct kevent64_s KqEvent;
#else
typedef struct kevent KqEvent;
#endif

static int kq_change(int fd, uintptr_t ident, int16_t filter, uint16_t flags, uint32_t fflags,
                     void *data) {
  KqEvent event;
#ifdef X_KQUEUE_64
  EV_SET64(&event, ident, filter, flags, fflags, 0, (uintptr_t)data, 0, 0);
  return kevent64(fd, &event, 1, NULL, 0, 0, NULL);
#else
  EV_SET(&event, ident, filter, flags, fflags, 0, data);
  return kevent(fd, &event, 1, NULL, 0, NULL);
#endif
}

/* Register or update both interests. A missing filter is already deleted. */
static int kq_apply(int kqfd, struct xEventSource_ *src, xEventMask mask) {
  uint16_t flags = EV_ADD | (src->level_triggered ? 0 : EV_CLEAR);
  if (kq_change(kqfd, src->fd, EVFILT_READ, mask & xEvent_Read ? flags : EV_DELETE, 0, src) < 0 &&
      errno != ENOENT)
    return -1;
  if (kq_change(kqfd, src->fd, EVFILT_WRITE, mask & xEvent_Write ? flags : EV_DELETE, 0, src) < 0 &&
      errno != ENOENT)
    return -1;
  return 0;
}

/* ───────────────────── Kqueue-specific loop data ───────────────────── */

/* Arbitrary ident for the EVFILT_USER wake event (not a real fd). */
#define KQ_WAKE_IDENT 0xBADC0FFEu

struct xEventLoopKqueue_ {
  struct xEventLoop_ base;
  int                kqfd;
};

/* ───────────────────── Signal helpers ───────────────────── */

__attribute__((unused)) static int signo_valid(int signo) {
  return signo > 0 && signo < X_SIGNAL_MAX && signo != SIGKILL && signo != SIGSTOP;
}

/* On macOS/BSD, kqueue's EVFILT_SIGNAL only fires if the signal is actually
 * delivered to the process.  Setting SIG_IGN prevents delivery entirely,
 * so the kqueue filter never triggers.  Use a no-op handler instead. */
static void signal_noop(int signo) {
  (void)signo;
}

/* ───────────────────── Backend vtable implementations ───────────────────── */

static xErrno kq_init(struct xEventLoop_ *loop) {
  struct xEventLoopKqueue_ *kl = (struct xEventLoopKqueue_ *)loop;

  kl->kqfd = -1;

  /* base fields already zeroed by calloc in event_run.c */
  loop->wake_rfd   = -1;
  loop->wake_wfd   = -1;
  loop->task_group = NULL;
  source_array_init(&loop->sources);
  loop->done_head     = NULL;
  loop->done_tail     = NULL;
  loop->work_freelist = NULL;
  xAtomicStore(&loop->inflight, 0, xAtomicRelaxed);
  xAtomicStore(&loop->wake_pending, 0, xAtomicRelaxed);

  loop->timer_heap = xHeapCreate(timer_cmp, timer_set_idx, 0);
  if (!loop->timer_heap) goto fail;

  kl->kqfd = kqueue();
  if (kl->kqfd < 0) goto fail;

  /* Register EVFILT_USER for lightweight wake (no pipe needed). */
  if (kq_change(kl->kqfd, KQ_WAKE_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR, 0, NULL) < 0) goto fail;

  return xErrno_Ok;

fail:
  if (kl->kqfd >= 0) close(kl->kqfd);
  source_array_free(&loop->sources);
  if (loop->timer_heap) {
    xHeapDestroy(loop->timer_heap);
  }
  return xErrno_SysError;
}

static void kq_destroy(struct xEventLoop_ *loop) {
  struct xEventLoopKqueue_ *kl = (struct xEventLoopKqueue_ *)loop;

  /* Discard all pending timers, invoking on_cancel for each, then free. */
  timer_heap_destroy(loop);
  timer_pool_destroy(loop);
  xHeapDestroy(loop->timer_heap);

  loop_wait_inflight(loop);
  loop_cleanup_done(loop);
  event_work_pool_destroy(loop);

  close(kl->kqfd);
  source_array_free(&loop->sources);
}

static int kq_poll(struct xEventLoop_ *loop, struct xPollEvent_ *events, int max_events,
                   int timeout_ms) {
  struct xEventLoopKqueue_ *kl = (struct xEventLoopKqueue_ *)loop;

  KqEvent          kevents[X_EVENT_IO_BATCH_MAX];
  struct timespec  ts;
  struct timespec *tsp = NULL;

  if (timeout_ms >= 0) {
    ts.tv_sec  = timeout_ms / 1000;
    ts.tv_nsec = (timeout_ms % 1000) * 1000000L;
    tsp        = &ts;
  }

  XDEBUGL1("kq: poll timeout=%d", timeout_ms);

#ifdef X_KQUEUE_64
  unsigned int flags = timeout_ms == 0 ? KEVENT_FLAG_IMMEDIATE : 0;
  int          n     = kevent64(kl->kqfd, NULL, 0, kevents, X_EVENT_IO_BATCH_MAX, flags, tsp);
#else
  int n = kevent(kl->kqfd, NULL, 0, kevents, X_EVENT_IO_BATCH_MAX, tsp);
#endif
  if (n < 0) n = 0; /* treat EINTR as no events */

  if (n > 0) XDEBUGL1("kq: got %d events", n);

  int count = 0;
  for (int i = 0; i < n && count < max_events; i++) {
    /* EVFILT_USER wake event */
    if (kevents[i].filter == EVFILT_USER && kevents[i].ident == KQ_WAKE_IDENT) {
      loop_record_wake(loop);
      continue;
    }

    /* Signal event */
    if (kevents[i].filter == EVFILT_SIGNAL) {
      int signo               = (int)kevents[i].ident;
      events[count].type      = X_POLL_SIGNAL;
      events[count].fd        = signo;
      events[count].mask      = 0;
      events[count].user_data = NULL;
      count++;
      continue;
    }

    /* FD event */
    struct xEventSource_ *src = (struct xEventSource_ *)(uintptr_t)kevents[i].udata;
    if (!src || src->deleted) continue;

    xEventMask mask = 0;
    if (kevents[i].filter == EVFILT_READ || kevents[i].filter == EVFILT_PROC) mask |= xEvent_Read;
    if (kevents[i].filter == EVFILT_WRITE) mask |= xEvent_Write;

    XDEBUGL1("kq: fd=%d %s%s src=%p", src->fd, (mask & xEvent_Read) ? "R" : "",
             (mask & xEvent_Write) ? "W" : "", (void *)src);

    events[count].type      = X_POLL_FD;
    events[count].fd        = src->fd;
    events[count].mask      = mask;
    events[count].user_data = src;
    count++;
  }

  return count;
}

static void kq_wake(struct xEventLoop_ *loop) {
  struct xEventLoopKqueue_ *kl = (struct xEventLoopKqueue_ *)loop;

  while (kq_change(kl->kqfd, KQ_WAKE_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, NULL) < 0 &&
         errno == EINTR)
    ;
}

static int kq_fd(struct xEventLoop_ *loop) {
  return ((struct xEventLoopKqueue_ *)loop)->kqfd;
}

xEventSource kq_watch_child(xEventLoop handle, int pid, xEventFunc fn, void *arg) {
  struct xEventLoopKqueue_ *loop = handle;
  if (loop_closing(&loop->base)) return NULL;
  struct xEventSource_ *src = source_array_add(&loop->base.sources, -1, xEvent_Read, fn, arg);
  if (!src) return NULL;
  src->process_id = pid;
  if (kq_change(loop->kqfd, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, src) < 0) {
    source_array_remove(&loop->base.sources, src);
    return NULL;
  }
  loop->base.active_handles++;
  return src;
}

static xErrno kq_add(struct xEventLoop_ *loop, struct xEventSource_ *src) {
  struct xEventLoopKqueue_ *kl = (struct xEventLoopKqueue_ *)loop;

  XDEBUGL1("kq: add fd=%d mask=%x lt=%d", src->fd, src->mask, src->level_triggered);

  if (set_nonblock(src->fd) != 0) return xErrno_SysError;
  if (kq_apply(kl->kqfd, src, src->mask) != 0) return xErrno_SysError;

  return xErrno_Ok;
}

static xErrno kq_mod(struct xEventLoop_ *loop, struct xEventSource_ *src, xEventMask mask) {
  struct xEventLoopKqueue_ *kl = (struct xEventLoopKqueue_ *)loop;

  if (kq_apply(kl->kqfd, src, mask) != 0) return xErrno_SysError;

  src->mask = mask;
  return xErrno_Ok;
}

static xErrno kq_del(struct xEventLoop_ *loop, struct xEventSource_ *src) {
  struct xEventLoopKqueue_ *kl = (struct xEventLoopKqueue_ *)loop;

  if (src->process_id) {
    kq_change(kl->kqfd, src->process_id, EVFILT_PROC, EV_DELETE, 0, NULL);
  } else {
    kq_change(kl->kqfd, src->fd, EVFILT_READ, EV_DELETE, 0, NULL);
    kq_change(kl->kqfd, src->fd, EVFILT_WRITE, EV_DELETE, 0, NULL);
  }

  source_array_remove(&loop->sources, src);
  return xErrno_Ok;
}

static xErrno kq_signal(struct xEventLoop_ *loop, int signo, xSignalFunc fn) {
  struct xEventLoopKqueue_ *kl = (struct xEventLoopKqueue_ *)loop;

  if (fn) {
    signal(signo, signal_noop);

    if (kq_change(kl->kqfd, signo, EVFILT_SIGNAL, EV_ADD | EV_CLEAR, 0, NULL) < 0) {
      signal(signo, SIG_DFL);
      return xErrno_SysError;
    }
  } else {
    kq_change(kl->kqfd, signo, EVFILT_SIGNAL, EV_DELETE, 0, NULL);

    signal(signo, SIG_DFL);
  }

  return xErrno_Ok;
}

/* ───────────────────── Backend vtable ───────────────────── */

const struct xEventBackend_ g_kqueue_backend = {
  .size    = sizeof(struct xEventLoopKqueue_),
  .init    = kq_init,
  .destroy = kq_destroy,
  .poll    = kq_poll,
  .wake    = kq_wake,
  .fd      = kq_fd,
  .add     = kq_add,
  .mod     = kq_mod,
  .del     = kq_del,
  .signal  = kq_signal,
};

#endif /* X_HAS_KQUEUE */
