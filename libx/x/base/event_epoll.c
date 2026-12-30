/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_epoll.c - epoll-based event loop backend (edge-triggered)
 */

#ifdef X_HAS_EPOLL

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "event_private.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>

/* ───────────────────── Helpers ───────────────────── */

static int set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) return -1;
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static uint32_t mask_to_epoll(xEventMask mask, int level_triggered) {
  uint32_t ev = 0;
  if (!level_triggered) ev |= EPOLLET; /* edge-triggered by default */
  if (mask & xEvent_Read) ev |= EPOLLIN;
  if (mask & xEvent_Write) ev |= EPOLLOUT;
  return ev;
}

/* ───────────────────── Epoll-specific loop data ───────────────────── */

struct xEventLoopEpoll_ {
  struct xEventLoop_ base;
  int                epfd;
#ifdef X_HAS_EPOLL_PWAIT2
  bool legacy_wait;
#endif
};

/* ───────────────────── Backend vtable implementations ───────────────────── */

static xErrno ep_init(struct xEventLoop_ *loop) {
  struct xEventLoopEpoll_ *el = (struct xEventLoopEpoll_ *)loop;

  el->epfd         = -1;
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

  el->epfd = epoll_create1(EPOLL_CLOEXEC);
  if (el->epfd < 0) goto fail;

  /* Use eventfd for lightweight wake (single fd, no pipe). */
  loop->wake_rfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (loop->wake_rfd < 0) goto fail;

  /* Register eventfd with epoll (edge-triggered) */
  struct epoll_event ev;
  ev.events   = EPOLLIN | EPOLLET;
  ev.data.u64 = 0;
  if (epoll_ctl(el->epfd, EPOLL_CTL_ADD, loop->wake_rfd, &ev) != 0) goto fail;

  return xErrno_Ok;

fail:
  if (el->epfd >= 0) close(el->epfd);
  if (loop->wake_rfd >= 0) close(loop->wake_rfd);
  source_array_free(&loop->sources);
  if (loop->timer_heap) {
    xHeapDestroy(loop->timer_heap);
  }
  return xErrno_SysError;
}

static void ep_destroy(struct xEventLoop_ *loop) {
  struct xEventLoopEpoll_ *el = (struct xEventLoopEpoll_ *)loop;

  /* Discard all pending timers, invoking on_cancel for each, then free. */
  timer_heap_destroy(loop);
  timer_pool_destroy(loop);
  xHeapDestroy(loop->timer_heap);

  loop_wait_inflight(loop);
  loop_cleanup_done(loop);
  event_work_pool_destroy(loop);

  if (loop->wake_rfd >= 0) close(loop->wake_rfd);
  close(el->epfd);
  source_array_free(&loop->sources);
}

static int wait_events(struct xEventLoopEpoll_ *el, struct epoll_event *events, int timeout_ms) {
#ifdef X_HAS_EPOLL_PWAIT2
  if (timeout_ms > 0 && !el->legacy_wait) {
    struct timespec ts = loop_poll_interval(&el->base, timeout_ms);
    int             n  = epoll_pwait2(el->epfd, events, X_EVENT_IO_BATCH_MAX, &ts, NULL);
    if (n >= 0 || (errno != ENOSYS && errno != EPERM)) return n;
    /* A new libc can run on an older kernel. Probe once per loop. */
    el->legacy_wait = true;
  }
#endif
  return epoll_wait(el->epfd, events, X_EVENT_IO_BATCH_MAX, timeout_ms);
}

static int ep_poll(struct xEventLoop_ *loop, struct xPollEvent_ *events, int max_events,
                   int timeout_ms) {
  struct xEventLoopEpoll_ *el = (struct xEventLoopEpoll_ *)loop;
  struct epoll_event epevents[X_EVENT_IO_BATCH_MAX];
  int                      n = wait_events(el, epevents, timeout_ms);
  if (n < 0) n = 0;

  int count = 0;
  for (int i = 0; i < n && count < max_events; i++) {
    uint64_t tag = epevents[i].data.u64;

    if (!tag) {
      /* Drain the eventfd counter */
      uint64_t val;
      while (read(loop->wake_rfd, &val, sizeof(val)) < 0 && errno == EINTR)
        ;
      loop_record_wake(loop);
      continue;
    }

    struct xEventSource_ *src = (struct xEventSource_ *)(uintptr_t)tag;
    if (!src || src->deleted) continue;

    xEventMask mask = 0;
    if (epevents[i].events & EPOLLIN) mask |= xEvent_Read;
    if (epevents[i].events & EPOLLOUT) mask |= xEvent_Write;
    if (epevents[i].events & (EPOLLERR | EPOLLHUP)) mask |= src->mask;
    if (!mask) continue;

    events[count].mask      = mask;
    events[count].source    = src;
    count++;
  }

  return count;
}

static void ep_wake(struct xEventLoop_ *loop) {
  uint64_t val = 1;
  ssize_t  r;
  do {
    r = write(loop->wake_rfd, &val, sizeof(val));
  } while (r < 0 && errno == EINTR);
}

static int ep_fd(struct xEventLoop_ *loop) {
  return ((struct xEventLoopEpoll_ *)loop)->epfd;
}

static xErrno ep_add(struct xEventLoop_ *loop, struct xEventSource_ *src) {
  struct xEventLoopEpoll_ *el = (struct xEventLoopEpoll_ *)loop;

  if (set_nonblock(src->fd) != 0) return xErrno_SysError;

  struct epoll_event ev;
  ev.events   = mask_to_epoll(src->mask, src->level_triggered);
  ev.data.u64 = (uintptr_t)src;
  if (epoll_ctl(el->epfd, EPOLL_CTL_ADD, src->fd, &ev) != 0) return xErrno_SysError;

  return xErrno_Ok;
}

static xErrno ep_mod(struct xEventLoop_ *loop, struct xEventSource_ *src, xEventMask mask) {
  struct xEventLoopEpoll_ *el = (struct xEventLoopEpoll_ *)loop;

  struct epoll_event ev;
  ev.events   = mask_to_epoll(mask, src->level_triggered);
  ev.data.u64 = (uintptr_t)src;
  if (epoll_ctl(el->epfd, EPOLL_CTL_MOD, src->fd, &ev) != 0) return xErrno_SysError;

  src->mask = mask;
  return xErrno_Ok;
}

static xErrno ep_del(struct xEventLoop_ *loop, struct xEventSource_ *src) {
  struct xEventLoopEpoll_ *el = (struct xEventLoopEpoll_ *)loop;

  epoll_ctl(el->epfd, EPOLL_CTL_DEL, src->fd, NULL);
  source_array_remove(&loop->sources, src);
  return xErrno_Ok;
}

/* ───────────────────── Backend vtable ───────────────────── */

const struct xEventBackend_ g_epoll_backend = {
  .size    = sizeof(struct xEventLoopEpoll_),
  .init    = ep_init,
  .destroy = ep_destroy,
  .poll    = ep_poll,
  .wake    = ep_wake,
  .fd      = ep_fd,
  .add     = ep_add,
  .mod     = ep_mod,
  .del     = ep_del,
};

#endif /* X_HAS_EPOLL */
