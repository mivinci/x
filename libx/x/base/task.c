/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * task.c - N:M concurrent task model implementation
 *
 * Thread pool with lazy thread creation: threads are spawned on-demand
 * when the outstanding work exceeds the worker count, up to the
 * configured max. Beyond that, tasks are queued.
 */

#include "task.h"

#include <limits.h>
#include <stdlib.h>

#include <x/base/atomic.h>
#include <x/base/list.h>
#include <x/base/mpsc.h>
#include <x/base/note.h>
#include <x/base/slab.h>
#include <x/base/thread.h>

/* ───────────────────── Internal types ───────────────────── */

struct xTask_ {
  xTaskFunc fn;
  void     *arg;

  /* Completion notification — lightweight one-shot (4 bytes, no destroy). */
  xNote note;
  void *result;

  /* Back-pointer to owning group */
  struct xTaskGroup_ *group;

  /* Exactly one of dequeue, cancel or stop removes this link under qlock. */
  xList         link;
  xTaskStopFunc on_stop;

  /* Lock-free done-list linkage (xMpsc) */
  xMpsc done_link;

  enum {
    TASK_QUEUED,
    TASK_CLAIMED,
    TASK_CANCELLED
  } state;
  bool detached;
};

struct xTaskGroup_ {
  xThread *workers;
  size_t   max_threads;
  size_t   nthreads;

  /* Task queue (protected by qlock) */
  xMutex qlock;
  xCond  qcond;
  xList  queue;
  size_t qsize;
  size_t qcap;

  /* Completed tasks — lock-free MPSC queue.
   * Workers push via xMpscPush (multi-producer), drain happens on a
   * single thread in xTaskGroupWait / xTaskGroupDestroy. */
  xMpsc *done_head;
  xMpsc *done_tail;

  /* Workers waiting on qcond, including workers just signalled. */
  size_t idle;

  long pending; /* submitted minus finished or cancelled */

  /* Dedicated condition for xTaskGroupWait(), separate from qcond
   * which is shared with idle workers.  Using a single cond caused
   * lost wake-ups: signal could wake an idle worker instead of the
   * GroupWait caller, leaving it blocked forever. */
  xCond wcond;

  bool   shutdown;
  bool   stopping_jobs;
  bool   destroy_on_exit;
  size_t live_workers;

  /* Submission, worker completion and group waits may use different threads. */
  xSlabMt *task_pool;
};

static inline struct xTaskGroup_ *grp(xTaskGroup g) {
  return (struct xTaskGroup_ *)g;
}

static inline struct xTask_ *tsk(xTask t) {
  return (struct xTask_ *)t;
}

/* ───────────────── Task allocator (xSlabMt) ────────────── */

static void task_retire(struct xTaskGroup_ *g, struct xTask_ *t) {
  if (t->detached) {
    xSlabMtFree(g->task_pool, t);
  } else {
    xNoteSignal(&t->note);
    xMpscPush(&g->done_head, &g->done_tail, &t->done_link);
  }
}

static void task_finished(struct xTaskGroup_ *g) {
  if (xAtomicFetchSub(&g->pending, 1, xAtomicAcqRel) == 1) {
    xMutexLock(&g->qlock);
    xCondBroadcast(&g->wcond);
    xMutexUnlock(&g->qlock);
  }
}

/* ───────────────────── Worker ───────────────────── */

#ifdef _MSC_VER
static __declspec(thread) struct xTaskGroup_ *tl_task_group;
#else
static __thread struct xTaskGroup_ *tl_task_group;
#endif

bool xTaskIsWorker(void) {
  return tl_task_group != NULL;
}

static void group_free(struct xTaskGroup_ *g);

/* A callback can release the group's last owner. The final worker or
 * stop callback batch then inherits cleanup. Called with qlock held. */
static void group_leave(struct xTaskGroup_ *g) {
  bool last = g->destroy_on_exit && !g->live_workers && !g->stopping_jobs;
  xMutexUnlock(&g->qlock);
  if (last) group_free(g);
}

static void *worker_loop(void *arg) {
  struct xTaskGroup_ *g = grp(arg);
  tl_task_group         = g;

  for (;;) {
    xMutexLock(&g->qlock);

    /* Mark this thread as idle — waiting for work */
    g->idle++;
    while (xListEmpty(&g->queue) && !g->shutdown) {
      xCondWait(&g->qcond, &g->qlock);
    }
    g->idle--;

    if (xListEmpty(&g->queue)) {
      --g->live_workers;
      tl_task_group = NULL;
      group_leave(g);
      return NULL;
    }

    struct xTask_ *task = xContainerOf(g->queue.next, struct xTask_, link);
    xListDel(&task->link);
    --g->qsize;
    task->state = TASK_CLAIMED;
    xMutexUnlock(&g->qlock);

    task->result = task->fn(task->arg);
    task_retire(g, task);
    task_finished(g);
  }
}

/* ───────────────────── Helpers ───────────────────── */

/* Drain the done queue, freeing all completed tasks.
 * Must be called from a single thread (no concurrent pop). */
static void drain_done(struct xTaskGroup_ *g) {
  xMpsc *node;
  while ((node = xMpscPop(&g->done_head, &g->done_tail)) != NULL) {
    struct xTask_ *t = xContainerOf(node, struct xTask_, done_link);
    xSlabMtFree(g->task_pool, t);
  }
}

static bool spawn_one_worker(struct xTaskGroup_ *g) {
  xThread *new_workers;

  if (g->nthreads >= g->max_threads) return false;

  new_workers = (xThread *)realloc(g->workers, (g->nthreads + 1) * sizeof(xThread));
  if (!new_workers) return false;

  /* realloc may have moved the array even if thread creation below
   * fails. Keep the enlarged array on the group so the old pointer is
   * never left dangling and a later retry can reuse the slot. */
  g->workers = new_workers;
  if (xThreadCreate(&new_workers[g->nthreads], worker_loop, g) != 0) {
    return false;
  }

  g->nthreads++;
  g->live_workers++;
  return true;
}

/* ───────────────────── xTaskGroup API ───────────────────── */

xTaskGroup xTaskGroupCreate(const xTaskGroupConf *conf) {
  struct xTaskGroup_ *g;

  g = (struct xTaskGroup_ *)calloc(1, sizeof(struct xTaskGroup_));
  if (!g) return NULL;

  /* A zero thread limit means unlimited. */
  g->max_threads = (conf && conf->nthreads) ? conf->nthreads : (size_t)-1;
  g->qcap        = conf ? conf->queue_cap : 0;

  xListInit(&g->queue);
  xMutexInit(&g->qlock);
  xCondInit(&g->qcond);
  xCondInit(&g->wcond);

  g->task_pool = xSlabMtCreate(sizeof(struct xTask_), 0, 0);
  if (!g->task_pool) {
    xMutexDestroy(&g->qlock);
    xCondDestroy(&g->qcond);
    xCondDestroy(&g->wcond);
    free(g);
    return NULL;
  }

  return g;
}

void xTaskGroupStop(xTaskGroup g_) {
  struct xTaskGroup_ *g = grp(g_);
  if (!g) return;

  xList stopped;
  xListInit(&stopped);
  xMutexLock(&g->qlock);
  if (g->shutdown) {
    xMutexUnlock(&g->qlock);
    return;
  }
  g->shutdown = true;
  xList *link, *next;
  xListForEachSafe(link, next, &g->queue) {
    struct xTask_ *task = xContainerOf(link, struct xTask_, link);
    if (!task->on_stop) continue;
    task->state = TASK_CANCELLED;
    xListDel(link);
    --g->qsize;
    xListAddTail(&stopped, link);
  }
  g->stopping_jobs = !xListEmpty(&stopped);
  xCondBroadcast(&g->qcond);
  xMutexUnlock(&g->qlock);
  if (xListEmpty(&stopped)) return;

  /* Callbacks may release other jobs or submit again. Keep them out of
   * qlock and count them as pending until they release their arguments. */
  while (!xListEmpty(&stopped)) {
    struct xTask_ *task = xContainerOf(stopped.next, struct xTask_, link);
    xListDel(&task->link);
    task->on_stop(task->arg);
    xSlabMtFree(g->task_pool, task);
    task_finished(g);
  }
  xMutexLock(&g->qlock);
  g->stopping_jobs = false;
  group_leave(g);
}

static void group_free(struct xTaskGroup_ *g) {
  drain_done(g);
  free(g->workers);
  xMutexDestroy(&g->qlock);
  xCondDestroy(&g->qcond);
  xCondDestroy(&g->wcond);
  xSlabMtDestroy(g->task_pool);
  free(g);
}

void xTaskGroupDestroy(xTaskGroup g_) {
  struct xTaskGroup_ *g = grp(g_);
  if (!g) return;
  xTaskGroupStop(g);

  /* Joining inside a callback can wait on that callback, even via a peer. */
  xMutexLock(&g->qlock);
  if (tl_task_group == g || g->stopping_jobs) {
    for (size_t i = 0; i < g->nthreads; ++i)
      xThreadDetach(g->workers[i]);
    g->destroy_on_exit = true;
    xMutexUnlock(&g->qlock);
    return;
  }
  xMutexUnlock(&g->qlock);

  for (size_t i = 0; i < g->nthreads; ++i)
    xThreadJoin(g->workers[i]);
  group_free(g);
}

/* qlock protects admission and worker reservations. A signalled worker
 * stays in idle until it reacquires qlock, so consecutive submissions
 * must use outstanding demand, not idle, to decide whether to spawn. */
static xErrno task_admit(struct xTaskGroup_ *g) {
  if (g->shutdown) return xErrno_InvalidState;
  size_t pending = (size_t)xAtomicLoad(&g->pending, xAtomicAcquire);
  if (pending == LONG_MAX) return xErrno_Busy;
  if (g->qcap) {
    /* With a finite worker limit reserve one job per worker even while
     * the workers are starting up. An uncapped group limits its FIFO. */
    size_t waiting = g->qsize;
    if (g->max_threads != (size_t)-1)
      waiting = pending > g->max_threads ? pending - g->max_threads : 0;
    if (waiting >= g->qcap) return xErrno_Busy;
  }
  if (pending >= g->nthreads && g->nthreads < g->max_threads && !spawn_one_worker(g)) {
    if (!g->nthreads || (g->qcap && pending - g->nthreads >= g->qcap)) return xErrno_SysError;
  }
  return xErrno_Ok;
}

static xErrno task_submit(xTaskGroup g_, xTaskFunc fn, xTaskStopFunc on_stop, void *arg,
                          bool detached, xTask *out) {
  struct xTaskGroup_ *g = grp(g_);
  if (out) *out = NULL;
  if (!g || !fn) return xErrno_InvalidArg;

  struct xTask_ *task = xSlabMtAlloc(g->task_pool);
  if (!task) return xErrno_NoMemory;
  task->fn       = fn;
  task->arg      = arg;
  task->on_stop  = on_stop;
  task->note     = (xNote)X_NOTE_INIT;
  task->result   = NULL;
  task->group    = g;
  task->detached = detached;
  task->state    = TASK_QUEUED;

  xMutexLock(&g->qlock);
  xErrno err = task_admit(g);
  if (err != xErrno_Ok) {
    xMutexUnlock(&g->qlock);
    xSlabMtFree(g->task_pool, task);
    return err;
  }
  xListAddTail(&g->queue, &task->link);
  ++g->qsize;
  xAtomicFetchAdd(&g->pending, 1, xAtomicRelaxed);
  if (out) *out = task;
  if (g->idle) xCondSignal(&g->qcond);
  xMutexUnlock(&g->qlock);
  return xErrno_Ok;
}

xTask xTaskSubmit(xTaskGroup g, xTaskFunc fn, void *arg) {
  xTask task;
  task_submit(g, fn, NULL, arg, false, &task);
  return task;
}

xErrno xTaskSubmitDetached(xTaskGroup g, xTaskFunc fn, xTaskStopFunc on_stop, void *arg,
                           xTask *out) {
  return task_submit(g, fn, on_stop, arg, true, out);
}

xErrno xTaskWait(xTask t_, void **result) {
  struct xTask_ *t = tsk(t_);

  if (!t) return xErrno_InvalidArg;

  /* The fast path for an already signalled note is a single atomic load. */
  xNoteWait(&t->note);

  if (t->state == TASK_CANCELLED) return xErrno_Cancelled;
  if (result) *result = t->result;
  return xErrno_Ok;
}

xErrno xTaskCancel(xTask t_) {
  struct xTask_ *t = tsk(t_);
  if (!t) return xErrno_InvalidArg;

  struct xTaskGroup_ *g = t->group;
  xMutexLock(&g->qlock);
  if (t->state != TASK_QUEUED) {
    xMutexUnlock(&g->qlock);
    return xErrno_InProgress;
  }
  t->state = TASK_CANCELLED;
  xListDel(&t->link);
  --g->qsize;
  task_retire(g, t);
  if (xAtomicFetchSub(&g->pending, 1, xAtomicAcqRel) == 1) xCondBroadcast(&g->wcond);
  xMutexUnlock(&g->qlock);
  return xErrno_Ok;
}

xErrno xTaskGroupWait(xTaskGroup g_) {
  struct xTaskGroup_ *g = grp(g_);

  if (!g_) return xErrno_InvalidArg;

  xMutexLock(&g->qlock);
  while (xAtomicLoad(&g->pending, xAtomicAcquire) > 0) {
    xCondWait(&g->wcond, &g->qlock);
  }
  /* The done queue has a single consumer. Keep competing waiters and
   * new submissions out until this generation has been reclaimed. */
  drain_done(g);
  xMutexUnlock(&g->qlock);

  return xErrno_Ok;
}

size_t xTaskGroupThreads(xTaskGroup g_) {
  if (!g_) return 0;
  struct xTaskGroup_ *g = grp(g_);
  xMutexLock(&g->qlock);
  size_t threads = g->nthreads;
  xMutexUnlock(&g->qlock);
  return threads;
}

size_t xTaskGroupPending(xTaskGroup g_) {
  if (!g_) return 0;
  return (size_t)xAtomicLoad(&grp(g_)->pending, xAtomicSeqCst);
}

/* ───────────────────── Global task group ───────────────────── */

static xTaskGroup g_global_group = NULL;
static xOnce      g_global_once  = X_ONCE_INIT;

static void global_group_destroy(void) {
  if (g_global_group) {
    xTaskGroupDestroy(g_global_group);
    g_global_group = NULL;
  }
}

static void global_group_init(void) {
  g_global_group = xTaskGroupCreate(NULL);
  if (g_global_group) {
    atexit(global_group_destroy);
  }
}

xTaskGroup xTaskGroupGlobal(void) {
  xOnceCall(&g_global_once, global_group_init);
  return g_global_group;
}
