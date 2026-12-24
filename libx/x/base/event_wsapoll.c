/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_wsapoll.c - WSAPoll-based event loop (Windows)
 *
 * Uses WSAPoll() for I/O multiplexing on Windows. API semantics are
 * identical to the POSIX poll() backend: edge-triggered emulation via
 * disabling events after each notification, requiring the caller to
 * re-arm via xEventMod().
 *
 * Wake mechanism: loopback socket pair (connect-to-localhost) replaces
 * the POSIX pipe(). Only sockets can be polled with WSAPoll; the
 * CreateEvent HANDLE in event_private.h is left unused by this backend.
 */

#ifdef _WIN32

#include "event_private.h"

#include <winsock2.h>
#include <ws2tcpip.h>

/* ───────────────────── WSAStartup ───────────────────── */

static INIT_ONCE wsa_init_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK wsa_init_fn(PINIT_ONCE once, PVOID param, PVOID *ctx) {
  (void)once;
  (void)param;
  (void)ctx;
  WSADATA d;
  return WSAStartup(MAKEWORD(2, 2), &d) == 0;
}

/* ───────────────────── Helpers ───────────────────── */

static int set_nonblock(SOCKET fd) {
  u_long mode = 1;
  return ioctlsocket(fd, FIONBIO, &mode);
}

static short mask_to_poll(xEventMask mask) {
  short ev = 0;
  if (mask & xEvent_Read) ev |= POLLIN;
  if (mask & xEvent_Write) ev |= POLLOUT;
  return ev;
}

/*
 * Create a loopback socket pair for the wake pipe.
 *
 * WSAPoll can only poll sockets, so we create a TCP connection to
 * localhost and use the two ends as read/write fds — same as a pipe().
 */
static int wake_socket_pair(SOCKET *rfd, SOCKET *wfd) {
  SOCKET listener = INVALID_SOCKET;
  SOCKET conn     = INVALID_SOCKET;
  SOCKET acceptor = INVALID_SOCKET;

  listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == INVALID_SOCKET) goto fail;

  /* Bind to loopback on an ephemeral port */
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port        = 0;
  if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0) goto fail;

  if (listen(listener, 1) != 0) goto fail;

  /* Get the assigned port */
  int addrlen = sizeof(addr);
  if (getsockname(listener, (struct sockaddr *)&addr, &addrlen) != 0) goto fail;

  /* Connect to self */
  conn = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (conn == INVALID_SOCKET) goto fail;

  if (connect(conn, (struct sockaddr *)&addr, sizeof(addr)) != 0) goto fail;

  acceptor = accept(listener, NULL, NULL);
  if (acceptor == INVALID_SOCKET) goto fail;

  /* Set both ends non-blocking */
  if (set_nonblock(acceptor) != 0 || set_nonblock(conn) != 0) goto fail;
  if (!SetHandleInformation((HANDLE)acceptor, HANDLE_FLAG_INHERIT, 0) ||
      !SetHandleInformation((HANDLE)conn, HANDLE_FLAG_INHERIT, 0))
    goto fail;

  closesocket(listener);

  *rfd = acceptor; /* read end */
  *wfd = conn;     /* write end */
  return 0;

fail:
  if (listener != INVALID_SOCKET) closesocket(listener);
  if (conn != INVALID_SOCKET) closesocket(conn);
  if (acceptor != INVALID_SOCKET) closesocket(acceptor);
  return -1;
}

/* ───────────────────── WSAPoll-specific loop data ───────────────────── */

struct xEventLoopWSAPoll_ {
  struct xEventLoop_ base;

  /* Loopback socket pair for wake (replaces pipe on POSIX) */
  SOCKET wake_rfd;
  SOCKET wake_wfd;
  xMutex wake_lock; /* serialize send with replacement of a failed pair */

  /* Parallel arrays: pollfds[i] corresponds to sources.items[i],
   * except pollfds[0] is always the wake socket. */
  WSAPOLLFD *pollfds;
  size_t     pfd_len;
  size_t     pfd_cap;
};

static int pfd_grow(struct xEventLoopWSAPoll_ *loop) {
  size_t     newcap = loop->pfd_cap ? loop->pfd_cap * 2 : 16;
  WSAPOLLFD *tmp    = (WSAPOLLFD *)realloc(loop->pollfds, newcap * sizeof(WSAPOLLFD));
  if (!tmp) return -1;
  loop->pollfds = tmp;
  loop->pfd_cap = newcap;
  return 0;
}

/* Rebuild pollfds array from sources list + wake socket */
static int pfd_rebuild(struct xEventLoopWSAPoll_ *loop) {
  size_t needed = 1 + loop->base.sources.len; /* wake + sources */
  while (loop->pfd_cap < needed) {
    if (pfd_grow(loop) != 0) return -1;
  }

  /* Slot 0: wake socket */
  loop->pollfds[0].fd      = (SOCKET)loop->wake_rfd;
  loop->pollfds[0].events  = POLLIN;
  loop->pollfds[0].revents = 0;

  for (size_t i = 0; i < loop->base.sources.len; i++) {
    struct xEventSource_ *src    = loop->base.sources.items[i];
    loop->pollfds[1 + i].fd      = src->deleted || !src->mask ? INVALID_SOCKET : (SOCKET)src->fd;
    loop->pollfds[1 + i].events  = mask_to_poll(src->mask);
    loop->pollfds[1 + i].revents = 0;
  }

  loop->pfd_len = needed;
  return 0;
}

/* ───────────────────── Backend vtable implementations ───────────────────── */

static xErrno wsapoll_init(struct xEventLoop_ *loop) {
  struct xEventLoopWSAPoll_ *wl = (struct xEventLoopWSAPoll_ *)loop;

  if (!InitOnceExecuteOnce(&wsa_init_once, wsa_init_fn, NULL, NULL)) return xErrno_SysError;

  loop->wake_event = NULL; /* not used by WSAPoll backend */
  loop->task_group = NULL;
  source_array_init(&loop->sources);
  loop->done_head     = NULL;
  loop->done_tail     = NULL;
  loop->work_freelist = NULL;
  xAtomicStore(&loop->inflight, 0, xAtomicRelaxed);
  xAtomicStore(&loop->wake_pending, 0, xAtomicRelaxed);

  loop->timer_heap = xHeapCreate(timer_cmp, timer_set_idx, 0);
  if (!loop->timer_heap) return xErrno_NoMemory;
  if (wake_socket_pair(&wl->wake_rfd, &wl->wake_wfd) != 0) {
    xHeapDestroy(loop->timer_heap);
    return xErrno_SysError;
  }
  xMutexInit(&wl->wake_lock);
  return xErrno_Ok;
}

static void close_wake_pair(struct xEventLoopWSAPoll_ *wl) {
  if (wl->wake_rfd != INVALID_SOCKET) closesocket(wl->wake_rfd);
  if (wl->wake_wfd != INVALID_SOCKET) closesocket(wl->wake_wfd);
  wl->wake_rfd = wl->wake_wfd = INVALID_SOCKET;
}

static void wsapoll_destroy(struct xEventLoop_ *loop) {
  struct xEventLoopWSAPoll_ *wl = (struct xEventLoopWSAPoll_ *)loop;

  /* Discard all pending timers, invoking on_cancel for each, then free. */
  timer_heap_destroy(loop);
  timer_pool_destroy(loop);
  xHeapDestroy(loop->timer_heap);

  loop_wait_inflight(loop);
  loop_cleanup_done(loop);
  event_work_pool_destroy(loop);

  close_wake_pair(wl);
  xMutexDestroy(&wl->wake_lock);

  source_array_free(&loop->sources);
  free(wl->pollfds);
}

static void drain_wake(struct xEventLoopWSAPoll_ *wl, short revents) {
  if (revents & POLLIN) {
    char buf[64];
    for (;;) {
      int n = recv(wl->wake_rfd, buf, sizeof(buf), 0);
      if (n > 0) continue;
      int error = n == SOCKET_ERROR ? WSAGetLastError() : 0;
      if (error == WSAEINTR) continue;
      if (error != WSAEWOULDBLOCK) revents |= POLLERR;
      break;
    }
  }
  if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
    xMutexLock(&wl->wake_lock);
    close_wake_pair(wl);
    xMutexUnlock(&wl->wake_lock);
  }
  loop_record_wake(&wl->base);
}

static void repair_wake_pair(struct xEventLoopWSAPoll_ *wl) {
  /* Only the polling thread uses the reader. Keep connect/accept outside
   * the lock since a publisher may be holding the scheduler lock. */
  SOCKET writer;
  if (wake_socket_pair(&wl->wake_rfd, &writer) != 0) return;
  xMutexLock(&wl->wake_lock);
  wl->wake_wfd = writer;
  xMutexUnlock(&wl->wake_lock);
}

static int wsapoll_poll(struct xEventLoop_ *loop, struct xPollEvent_ *events, int max_events,
                        int timeout_ms) {
  struct xEventLoopWSAPoll_ *wl = (struct xEventLoopWSAPoll_ *)loop;

  if (wl->wake_rfd == INVALID_SOCKET) {
    repair_wake_pair(wl);
    /* A producer may have published while the writer was unavailable. */
    if (xAtomicLoad(&loop->wake_pending, xAtomicAcquire)) {
      loop_record_wake(loop);
      timeout_ms = 0;
    }
  }
  if (pfd_rebuild(wl) != 0) return -1;

  /* Under socket exhaustion, keep dispatching I/O and retry next turn.
   * Bound the wait because a post cannot interrupt it until repair. */
  ULONG first = wl->wake_rfd == INVALID_SOCKET;
  if (first && timeout_ms != 0) timeout_ms = 1;
  if (wl->pfd_len == first) {
    if (timeout_ms) Sleep(1);
    return 0;
  }
  int n = WSAPoll(wl->pollfds + first, (ULONG)wl->pfd_len - first, timeout_ms);
  if (n <= 0) return n;

  int count = 0;

  /* Check wake socket (slot 0) */
  if (wl->pollfds[0].revents) drain_wake(wl, wl->pollfds[0].revents);

  /* Check sources (slots 1..sources.len) */
  for (size_t i = 0; i < loop->sources.len && count < max_events; i++) {
    WSAPOLLFD *pfd = &wl->pollfds[1 + i];
    if (pfd->revents == 0) continue;

    struct xEventSource_ *src = loop->sources.items[i];
    if (src->deleted) continue;

    xEventMask ready = 0;
    if (pfd->revents & POLLIN) ready |= xEvent_Read;
    if (pfd->revents & POLLOUT) ready |= xEvent_Write;
    if (pfd->revents & (POLLERR | POLLHUP | POLLNVAL)) ready |= src->mask;

    if (ready) poll_record_fd(&events[count++], src, ready, pfd->revents & (POLLHUP | POLLNVAL));
  }

  return count;
}

static int wsapoll_read_drained(int fd) {
  char buf;
  return recv((SOCKET)fd, &buf, 1, MSG_PEEK) <= 0;
}

static void wsapoll_wake(struct xEventLoop_ *loop) {
  struct xEventLoopWSAPoll_ *wl = (struct xEventLoopWSAPoll_ *)loop;

  xMutexLock(&wl->wake_lock);
  if (wl->wake_wfd != INVALID_SOCKET) {
    char c = 1;
    int  n;
    do {
      n = send(wl->wake_wfd, &c, 1, 0);
    } while (n == SOCKET_ERROR && WSAGetLastError() == WSAEINTR);
    if (n != 1) {
      /* The wake flag already covers other publishers. Closing the writer
       * delivers EOF to the blocked reader even if no byte was queued. */
      closesocket(wl->wake_wfd);
      wl->wake_wfd = INVALID_SOCKET;
    }
  }
  xMutexUnlock(&wl->wake_lock);
}

static int wsapoll_fd(struct xEventLoop_ *loop) {
  (void)loop;
  return -1;
}

static xErrno wsapoll_add(struct xEventLoop_ *loop, struct xEventSource_ *src) {
  (void)loop;
  if (set_nonblock((SOCKET)src->fd) != 0) return xErrno_SysError;
  return xErrno_Ok;
}

static xErrno wsapoll_mod(struct xEventLoop_ *loop, struct xEventSource_ *src, xEventMask mask) {
  (void)loop;
  src->rearm_mask = 0;
  src->mask       = mask;
  return xErrno_Ok;
}

static xErrno wsapoll_del(struct xEventLoop_ *loop, struct xEventSource_ *src) {
  (void)loop;
  source_array_remove(&loop->sources, src);
  return xErrno_Ok;
}

static xErrno wsapoll_signal(struct xEventLoop_ *loop, int signo, xSignalFunc fn) {
  (void)loop;
  (void)signo;
  (void)fn;
  /* POSIX signals are not available on Windows. */
  return xErrno_InvalidArg;
}

/* ───────────────────── Backend vtable ───────────────────── */

const struct xEventBackend_ g_wsapoll_backend = {
  .size         = sizeof(struct xEventLoopWSAPoll_),
  .init         = wsapoll_init,
  .destroy      = wsapoll_destroy,
  .poll         = wsapoll_poll,
  .read_drained = wsapoll_read_drained,
  .wake         = wsapoll_wake,
  .fd           = wsapoll_fd,
  .add          = wsapoll_add,
  .mod          = wsapoll_mod,
  .del          = wsapoll_del,
  .signal       = wsapoll_signal,
};

#endif /* _WIN32 */
