/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * Deliver POSIX signals through ordinary reactor registrations.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "event_private.h"

#ifndef _WIN32
#include "pipe_private.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <unistd.h>

struct xSignalSubscription_ {
  struct xSignalSubscription_ *next; /* Read by the signal handler. */
  struct xSignalSubscription_ *loop_next;
  xEventSource                 source;
  xSignalFunc                  fn;
  void                        *arg;
  int                          signo;
  int                          pipe[2];
  unsigned                     pending;
  bool                         legacy;
};

struct SignalHub {
  struct xSignalSubscription_ *head;
  unsigned                     readers;
  struct sigaction             previous;
};

static pthread_mutex_t  registry_lock = PTHREAD_MUTEX_INITIALIZER;
static struct SignalHub signals[X_SIGNAL_MAX];

/* A kqueue EVFILT_SIGNAL can fire before the signal's target thread has
 * actually entered its handler. Restoring SIG_DFL from that event can kill
 * the process with the very signal it just handled. Publish only from the
 * handler, on every backend. The handler touches only lock-free atomics,
 * immutable descriptor numbers and async-signal-safe write(). */
static void deliver(int signo) {
  int               saved = errno;
  struct SignalHub *hub   = &signals[signo];
  xAtomicAdd(&hub->readers, 1, xAtomicSeqCst);
  for (struct xSignalSubscription_ *watch = xAtomicLoad(&hub->head, xAtomicSeqCst); watch;
       watch                              = xAtomicLoad(&watch->next, xAtomicSeqCst)) {
    if (xAtomicXchg(&watch->pending, 1, xAtomicRelaxed)) continue;
    char byte = 1;
    while (write(watch->pipe[1], &byte, 1) < 0 && errno == EINTR)
      ;
  }
  xAtomicSub(&hub->readers, 1, xAtomicSeqCst);
  errno = saved;
}

static int attach(struct xSignalSubscription_ *watch) {
  struct SignalHub *hub = &signals[watch->signo];
  pthread_mutex_lock(&registry_lock);
  watch->next = xAtomicLoad(&hub->head, xAtomicRelaxed);
  xAtomicStore(&hub->head, watch, xAtomicSeqCst);
  int error = 0;
  if (!watch->next) {
    struct sigaction action = {0};
    action.sa_handler       = deliver;
    action.sa_flags         = SA_RESTART;
    sigemptyset(&action.sa_mask);
    if (sigaction(watch->signo, &action, &hub->previous) < 0) {
      error = errno;
      xAtomicStore(&hub->head, NULL, xAtomicSeqCst);
    }
  }
  pthread_mutex_unlock(&registry_lock);
  return error;
}

static void detach(struct xSignalSubscription_ *watch) {
  struct SignalHub *hub = &signals[watch->signo];
  pthread_mutex_lock(&registry_lock);
  struct xSignalSubscription_ **link = &hub->head;
  while (xAtomicLoad(link, xAtomicRelaxed) != watch)
    link = &(*link)->next;
  xAtomicStore(link, watch->next, xAtomicSeqCst);
  if (!xAtomicLoad(&hub->head, xAtomicRelaxed)) sigaction(watch->signo, &hub->previous, NULL);
  pthread_mutex_unlock(&registry_lock);

  /* The SC order pairs entry into deliver() with unlink. A reader that
   * could have seen this node must leave before either fd can be reused.
   * Never hold the writer lock while waiting for a handler. */
  while (xAtomicLoad(&hub->readers, xAtomicSeqCst))
    sched_yield();
}

static void dispatch(int fd, xEventMask mask, void *arg) {
  (void)mask;
  struct xSignalSubscription_ *watch = arg;
  char                         byte;
  ssize_t                      n;
  do {
    n = read(fd, &byte, 1);
  } while (n < 0 && errno == EINTR);
  if (n != 1) return;
  xAtomicStore(&watch->pending, 0, xAtomicRelaxed);
  /* The callback may unsubscribe this or any other pending registration. */
  watch->fn(watch->signo, watch->arg);
}

static bool valid(int signo) {
  return signo > 0 && signo < X_SIGNAL_MAX && signo != SIGKILL && signo != SIGSTOP;
}

static void release_watch(struct xEventLoop_ *loop, struct xSignalSubscription_ *watch) {
  /* Restore the reference xEventDel consumes for an unreferenced legacy watch. */
  if (watch->legacy) ++loop->active_handles;
  if (watch->source) xEventDel(watch->source);
  if (!loop->run_depth && !loop_closing(loop)) source_array_sweep(&loop->sources);
  close(watch->pipe[0]);
  close(watch->pipe[1]);
  free(watch);
}

xErrno xSignalSubscribe(int signo, xSignalFunc fn, void *arg, xSignalSubscription *out) {
  if (!out) return xErrno_InvalidArg;
  *out                     = NULL;
  struct xEventLoop_ *loop = xEventLoopCurrent();
  if (!loop || !fn || !valid(signo)) return xErrno_InvalidArg;
  if (loop_closing(loop)) return xErrno_InvalidState;
#if X_SIMULATION
  if (loop->simulation) return xErrno_NotSupported;
#endif
  struct xSignalSubscription_ *watch = calloc(1, sizeof(*watch));
  if (!watch) return xErrno_NoMemory;
  if (pipe_cloexec_nonblock(watch->pipe) < 0) {
    free(watch);
    return xErrno_SysError;
  }
  watch->signo  = signo;
  watch->fn     = fn;
  watch->arg    = arg;
  watch->source = xEventAdd(watch->pipe[0], xEvent_Read | xEvent_LevelTriggered, dispatch, watch);
  int error     = watch->source ? attach(watch) : errno;
  if (!watch->source || error) {
    release_watch(loop, watch);
    errno = error;
    return error == EINVAL ? xErrno_InvalidArg : xErrno_SysError;
  }
  watch->loop_next = loop->signals;
  loop->signals    = watch;
  *out             = watch;
  return xErrno_Ok;
}

xErrno xSignalUnsubscribe(xSignalSubscription handle) {
  struct xEventLoop_ *loop = xEventLoopCurrent();
  if (!loop || !handle) return xErrno_InvalidArg;
  struct xSignalSubscription_ **link = &loop->signals;
  while (*link && *link != handle)
    link = &(*link)->loop_next;
  if (!*link) return xErrno_InvalidContext;
  struct xSignalSubscription_ *watch = *link;
  *link                              = watch->loop_next;
  detach(watch);
  release_watch(loop, watch);
  return xErrno_Ok;
}

xErrno xSignal(int signo, xSignalFunc fn, void *arg) {
  struct xEventLoop_ *loop = xEventLoopCurrent();
  if (!loop || !valid(signo)) return xErrno_InvalidArg;
  if (fn && loop_closing(loop)) return xErrno_InvalidState;
  for (struct xSignalSubscription_ *s = loop->signals; s; s = s->loop_next) {
    if (!s->legacy || s->signo != signo) continue;
    if (!fn) return xSignalUnsubscribe(s);
    s->fn  = fn;
    s->arg = arg;
    return xErrno_Ok;
  }
  if (!fn) return xErrno_Ok;
  xSignalSubscription subscription;
  xErrno              rc = xSignalSubscribe(signo, fn, arg, &subscription);
  if (rc == xErrno_Ok) {
    /* xSignal observes a running loop but has never kept it alive on its own. */
    ((struct xSignalSubscription_ *)subscription)->legacy = true;
    --loop->active_handles;
  }
  return rc;
}

#else

xErrno xSignalSubscribe(int signo, xSignalFunc fn, void *arg, xSignalSubscription *out) {
  (void)signo;
  (void)fn;
  (void)arg;
  if (out) *out = NULL;
  return xErrno_NotSupported;
}

xErrno xSignalUnsubscribe(xSignalSubscription handle) {
  (void)handle;
  return xErrno_NotSupported;
}

xErrno xSignal(int signo, xSignalFunc fn, void *arg) {
  (void)arg;
  struct xEventLoop_ *loop = xEventLoopCurrent();
  if (!loop || signo < 1 || signo >= X_SIGNAL_MAX) return xErrno_InvalidArg;
  if (fn && loop_closing(loop)) return xErrno_InvalidState;
  return fn ? xErrno_InvalidArg : xErrno_Ok;
}
#endif
