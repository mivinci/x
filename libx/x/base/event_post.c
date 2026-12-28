/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_post.c - Post a callback directly to the event loop thread
 *                without involving a thread pool.
 */

#include "event_private.h"

static xErrno post_impl(struct xEventLoop_ *l, xEventLoopPostFunc fn, void *arg,
                        xEventLoopPostFunc on_cancel) {
  if (!l || !fn) return xErrno_InvalidArg;
  if (loop_closing(l)) return xErrno_InvalidState;

  struct xWork_ *w = event_work_alloc(l);
  if (!w) return xErrno_NoMemory;

  w->post_fn     = fn;
  w->post_cancel = on_cancel;
  w->arg         = arg;

#if X_SIMULATION
  if (l->simulation) xAtomicAdd(&l->post_sequence, 1, xAtomicRelaxed);
#endif
  /* Enqueue into the done queue (lock-free). */
  xMpscPush(&l->done_head, &l->done_tail, &w->mpsc);

  /* Wake the event loop so it drains the queue promptly. Wakes are
   * coalesced, so a batch of posts issues at most one backend wake. */
  xEventLoopWake((xEventLoop)l);

  return xErrno_Ok;
}

xErrno xEventLoopPost(xEventLoop loop_, xEventLoopPostFunc fn, void *arg) {
  return post_impl((struct xEventLoop_ *)loop_, fn, arg, NULL);
}

xErrno xEventLoopPostManaged(xEventLoop loop_, xEventLoopPostFunc fn, void *arg,
                             xEventLoopPostFunc on_cancel) {
  if (!on_cancel) return xErrno_InvalidArg;
  return post_impl((struct xEventLoop_ *)loop_, fn, arg, on_cancel);
}
