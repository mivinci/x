/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_offload.c - Async offload: submit work to a thread pool,
 *                   deliver completion callback on the event loop thread.
 */

#include "event_private.h"
#include "task_private.h"

/* Publishing transfers ownership of w to the loop. Drop the liveness
 * count before waking: the loop may dispatch the item and check for
 * more work before the wake syscall returns. Keep the backend alive
 * separately until this publisher's last access to the loop. */
static void offload_publish(struct xEventLoop_ *loop, struct xWork_ *w) {
  xAtomicFetchAdd(&loop->work_wakers, 1, xAtomicRelaxed);
  xMpscPush(&loop->done_head, &loop->done_tail, &w->mpsc);
  xAtomicFetchSub(&loop->inflight, 1, xAtomicRelease);
  xEventLoopWake((xEventLoop)loop);
  xAtomicFetchSub(&loop->work_wakers, 1, xAtomicRelease);
}

static void *offload_worker(void *arg) {
  struct xWork_      *w    = (struct xWork_ *)arg;
  struct xEventLoop_ *loop = (struct xEventLoop_ *)w->loop;
  w->result                = w->work_fn(w->arg);

  /* A fast worker can finish before submission returns. The second
   * side to arrive publishes the item, so the submitter never writes
   * through a slot that the loop has already dispatched and recycled.
   * Retire the borrowed task handle before the group can reclaim it. */
  event_work_lock(loop);
  int submitted = w->task != NULL;
  w->task       = NULL;
  w->finished   = 1;
  event_work_unlock(loop);
  if (submitted) offload_publish(loop, w);
  return NULL;
}

/* ───────────────────── Public API ───────────────────── */

xWork xWorkSubmit(xTaskGroup group, xTaskFunc work_fn, xWorkDoneFunc done_fn,
                  xWorkCancelFunc on_cancel, void *arg) {
  struct xEventLoop_ *loop = (struct xEventLoop_ *)xEventLoopCurrent();
  if (!loop || !work_fn || loop_closing(loop)) return NULL;

  if (!group) {
    xTaskGroup g = loop->task_group;
    if (!g) g = xTaskGroupGlobal();
    if (!g) return NULL;
    group = g;
  }

  struct xWork_ *w = event_work_alloc(loop);
  if (!w) return NULL;

  w->work_fn   = work_fn;
  w->done_fn   = done_fn;
  w->on_cancel = on_cancel;
  w->arg       = arg;
  w->loop      = (xEventLoop)loop;

  xAtomicFetchAdd(&loop->inflight, 1, xAtomicRelease);
  xTask t = task_submit_detached(group, offload_worker, w);
  if (!t) {
    event_work_free(loop, w);
    xAtomicFetchSub(&loop->inflight, 1, xAtomicRelease);
    return NULL;
  }

  event_work_lock(loop);
  int finished = w->finished;
  if (!finished) w->task = t;
  event_work_unlock(loop);
  if (finished) offload_publish(loop, w);
  return (xWork)w;
}

xErrno xWorkCancel(xWork work) {
  if (!work) return xErrno_InvalidArg;

  struct xWork_      *w    = (struct xWork_ *)work;
  struct xEventLoop_ *loop = (struct xEventLoop_ *)xEventLoopCurrent();

  if (!loop || w->loop != (xEventLoop)loop) return xErrno_InvalidContext;
  event_work_lock(loop);
  if (w->state == WORK_DISPATCHING) {
    event_work_unlock(loop);
    return xErrno_InvalidState;
  }

  /* Only a successful queued cancellation takes over publication from
   * the worker. A running worker keeps the argument until it returns. */
  w->state   = WORK_CANCELLED;
  int queued = w->task && xTaskCancel(w->task) == xErrno_Ok;
  if (queued) w->task = NULL;
  event_work_unlock(loop);
  if (queued) offload_publish(loop, w);
  return xErrno_Ok;
}
