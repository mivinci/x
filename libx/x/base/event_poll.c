/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_poll.c - poll(2)-based event loop (POSIX fallback)
 *
 * Used when neither kqueue nor epoll is available.
 * poll(2) is level-triggered by nature; we emulate edge-triggered
 * semantics by disabling events after each notification and requiring
 * the caller to re-arm via xEventMod().
 */

#if !defined(X_HAS_KQUEUE) && !defined(X_HAS_EPOLL)

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "event_private.h"
#include "pipe_private.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>

/* ───────────────────── Helpers ───────────────────── */

static int set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) return -1;
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static short mask_to_poll(xEventMask mask) {
  short ev = 0;
  if (mask & xEvent_Read) ev |= POLLIN;
  if (mask & xEvent_Write) ev |= POLLOUT;
  return ev;
}

/* ───────────────────── Poll-specific loop data ───────────────────── */

struct xEventLoopPoll_ {
  struct xEventLoop_ base;

  /* Parallel arrays: pollfds[i] corresponds to sources.items[i],
   * except pollfds[0] is always the wake pipe. */
  struct pollfd *pollfds;
  size_t         pfd_len;
  size_t         pfd_cap;
};

static int pfd_grow(struct xEventLoopPoll_ *loop) {
  size_t         newcap = loop->pfd_cap ? loop->pfd_cap * 2 : 16;
  struct pollfd *tmp    = (struct pollfd *)realloc(loop->pollfds, newcap * sizeof(struct pollfd));
  if (!tmp) return -1;
  loop->pollfds = tmp;
  loop->pfd_cap = newcap;
  return 0;
}

/* Rebuild pollfds array from sources list + wake pipe */
static int pfd_rebuild(struct xEventLoopPoll_ *loop) {
  size_t needed = 1 + loop->base.sources.len;
  while (loop->pfd_cap < needed) {
    if (pfd_grow(loop) != 0) return -1;
  }

  /* Slot 0: wake pipe */
  loop->pollfds[0].fd      = loop->base.wake_rfd;
  loop->pollfds[0].events  = POLLIN;
  loop->pollfds[0].revents = 0;

  for (size_t i = 0; i < loop->base.sources.len; i++) {
    struct xEventSource_ *src    = loop->base.sources.items[i];
    loop->pollfds[1 + i].fd      = src->deleted || !src->mask ? -1 : src->fd;
    loop->pollfds[1 + i].events  = mask_to_poll(src->mask);
    loop->pollfds[1 + i].revents = 0;
  }

  loop->pfd_len = needed;
  return 0;
}

/* ───────────────────── Backend vtable implementations ───────────────────── */

static xErrno poll_init(struct xEventLoop_ *loop) {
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

  int fds[2];
  if (pipe_cloexec_nonblock(fds) != 0) goto fail;
  loop->wake_rfd = fds[0];
  loop->wake_wfd = fds[1];

  return xErrno_Ok;

fail:
  loop_close_wake(loop);
  source_array_free(&loop->sources);
  if (loop->timer_heap) {
    xHeapDestroy(loop->timer_heap);
  }
  return xErrno_SysError;
}

static void poll_destroy(struct xEventLoop_ *loop) {
  struct xEventLoopPoll_ *pl = (struct xEventLoopPoll_ *)loop;

  /* Discard all pending timers, invoking on_cancel for each, then free. */
  timer_heap_destroy(loop);
  timer_pool_destroy(loop);
  xHeapDestroy(loop->timer_heap);

  loop_wait_inflight(loop);
  loop_cleanup_done(loop);
  event_work_pool_destroy(loop);

  loop_close_wake(loop);
  source_array_free(&loop->sources);
  free(pl->pollfds);
}

static int poll_poll(struct xEventLoop_ *loop, struct xPollEvent_ *events, int max_events,
                     int timeout_ms) {
  struct xEventLoopPoll_ *pl = (struct xEventLoopPoll_ *)loop;

  if (pfd_rebuild(pl) != 0) return -1;

  int n = poll(pl->pollfds, (nfds_t)pl->pfd_len, timeout_ms);
  if (n < 0) n = 0;

  int count = 0;

  /* Check wake pipe (slot 0) */
  if (pl->pollfds[0].revents & POLLIN) {
    loop_drain_wake(loop);
    loop_record_wake(loop);
  }

  /* Check sources (slots 1..sources.len) */
  for (size_t i = 0; i < loop->sources.len && count < max_events; i++) {
    struct pollfd *pfd = &pl->pollfds[1 + i];
    if (pfd->revents == 0) continue;

    struct xEventSource_ *src = loop->sources.items[i];
    if (src->deleted) continue;

    xEventMask ready = 0;
    if (pfd->revents & POLLIN) ready |= xEvent_Read;
    if (pfd->revents & POLLOUT) ready |= xEvent_Write;
    /* A failed connect or a closed pipe can report only an error/hangup.
     * Wake the requested operations so they can observe the error or EOF. */
    if (pfd->revents & (POLLERR | POLLHUP | POLLNVAL)) ready |= src->mask;

    if (ready) poll_record_fd(&events[count++], src, ready, pfd->revents & (POLLHUP | POLLNVAL));
  }

  return count;
}

static int poll_read_drained(int fd) {
  /* Linux listening sockets reject FIONREAD. Only suppress another
   * read when the descriptor actually reports unread bytes. */
  int avail = 0;
  return ioctl(fd, FIONREAD, &avail) != 0 || avail == 0;
}

static void poll_wake(struct xEventLoop_ *loop) {
  char    c = 1;
  ssize_t r;
  do {
    r = write(loop->wake_wfd, &c, 1);
  } while (r < 0 && errno == EINTR);
}

static int poll_fd(struct xEventLoop_ *loop) {
  (void)loop;
  return -1;
}

static xErrno poll_add(struct xEventLoop_ *loop, struct xEventSource_ *src) {
  if (set_nonblock(src->fd) != 0) return xErrno_SysError;
  return xErrno_Ok;
}

static xErrno poll_mod(struct xEventLoop_ *loop, struct xEventSource_ *src, xEventMask mask) {
  (void)loop;
  src->rearm_mask = 0;
  src->mask       = mask;
  return xErrno_Ok;
}

static xErrno poll_del(struct xEventLoop_ *loop, struct xEventSource_ *src) {
  (void)loop;
  source_array_remove(&loop->sources, src);
  return xErrno_Ok;
}

/* ───────────────────── Backend vtable ───────────────────── */

const struct xEventBackend_ g_poll_backend = {
  .size         = sizeof(struct xEventLoopPoll_),
  .init         = poll_init,
  .destroy      = poll_destroy,
  .poll         = poll_poll,
  .read_drained = poll_read_drained,
  .wake         = poll_wake,
  .fd           = poll_fd,
  .add          = poll_add,
  .mod          = poll_mod,
  .del          = poll_del,
};

#endif /* !X_HAS_KQUEUE && !X_HAS_EPOLL */
