/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * task.c - N:M concurrent task model implementation
 *
 * Thread pool with lazy thread creation: threads are spawned on-demand
 * when tasks are submitted and no idle thread is available, up to the
 * configured max. Beyond that, tasks are queued.
 */

#include "task.h"

#include "task_private.h"

#include <stdlib.h>
#include <string.h>

#include <x/base/atomic.h>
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

  /* Intrusive queue linkage (task queue) */
  struct xTask_ *next;

  /* Lock-free done-list linkage (xMpsc) */
  xMpsc done_link;

  /* Task lifecycle state — used for cancel and drain.
   * Type is long for xAtomic* portability (MSVC Interlocked* operates on long). */
  long state;
  bool detached; /* internal offloads have no xTaskWait caller */
};

struct xTaskGroup_ {
  xThread *workers;
  size_t   max_threads;
  size_t   nthreads;

  /* Task queue (protected by qlock) */
  xMutex         qlock;
  xCond          qcond;
  struct xTask_ *qhead;
  struct xTask_ *qtail;
  size_t         qsize;
  size_t         qcap;

  /* Completed tasks — lock-free MPSC queue.
   * Workers push via xMpscPush (multi-producer), drain happens on a
   * single thread in xTaskGroupWait / xTaskGroupDestroy. */
  xMpsc *done_head;
  xMpsc *done_tail;

  /* Idle worker count: workers that have popped a task and finished
   * their work, waiting for more. When a new task arrives and
   * idle > 0, we signal qcond to wake one instead of spawning. */
  size_t idle;

  long pending; /* submitted minus finished or cancelled */

  /* Dedicated condition for xTaskGroupWait(), separate from qcond
   * which is shared with idle workers.  Using a single cond caused
   * lost wake-ups: signal could wake an idle worker instead of the
   * GroupWait caller, leaving it blocked forever. */
  xCond wcond;

  bool shutdown;

  /* Task slab pool — replaces per-thread freelist.  Lock-free multi-threaded
   * slab so submit thread and wait thread can differ without pessimising. */
  xSlabMt *task_pool;
};

static inline struct xTaskGroup_ *grp(xTaskGroup g) {
  return (struct xTaskGroup_ *)g;
}

static inline struct xTask_ *tsk(xTask t) {
  return (struct xTask_ *)t;
}

/* Task states for the CAS-based cancel protocol.
 * Transitions:
 *   QUEUED   → RUNNING    (worker picks up)
 *   QUEUED   → CANCELLED  (xTaskCancel succeeds)
 *   RUNNING  → DONE       (worker finishes fn)
 *   CANCELLED stays CANCELLED
 */
enum {
  TASK_QUEUED    = 0,
  TASK_RUNNING   = 1,
  TASK_DONE      = 2,
  TASK_CANCELLED = 3,
};

/* ───────────────── Task allocator (xSlabMt) ────────────── */

static inline struct xTask_ *task_alloc(struct xTaskGroup_ *g) {
  return (struct xTask_ *)xSlabMtAlloc(g->task_pool);
}

static inline void task_free(struct xTaskGroup_ *g, struct xTask_ *t) {
  xSlabMtFree(g->task_pool, t);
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
static __declspec(thread) bool tl_task_worker;
#else
static __thread bool tl_task_worker;
#endif

bool xTaskIsWorker(void) {
  return tl_task_worker;
}

static void *worker_loop(void *arg) {
  struct xTaskGroup_ *g = grp(arg);
  tl_task_worker        = true;

  for (;;) {
    xMutexLock(&g->qlock);

    /* Mark this thread as idle — waiting for work */
    g->idle++;
    while (!g->qhead && !g->shutdown) {
      xCondWait(&g->qcond, &g->qlock);
    }
    g->idle--;

    if (g->shutdown && !g->qhead) {
      xMutexUnlock(&g->qlock);
      tl_task_worker = false;
      return NULL;
    }

    /* Dequeue one task */
    struct xTask_ *task = g->qhead;
    g->qhead            = task->next;
    if (!g->qhead) g->qtail = NULL;
    g->qsize--;

    xMutexUnlock(&g->qlock);

    /* Try to transition QUEUED → RUNNING.  If the task was cancelled
     * between enqueue and here, the CAS fails and we skip execution. */
    long expected = TASK_QUEUED;
    bool executed = xAtomicCasStrong(&task->state, &expected, TASK_RUNNING, xAtomicAcqRel);
    if (executed) task->result = task->fn(task->arg);

    if (task->detached) {
      /* CAS failure is relaxed. Acquire the canceller's last access
       * before making this slot available to another submission. */
      if (!executed) (void)xAtomicLoad(&task->state, xAtomicAcquire);
      task_free(g, task);
    } else {
      if (executed) {
        xAtomicStore(&task->state, TASK_DONE, xAtomicRelease);
        xNoteSignal(&task->note);
      }
      /* A cancelled task was already signalled by xTaskCancel. Publishing
       * the done link must be the worker's last access to the slot. */
      xMpscPush(&g->done_head, &g->done_tail, &task->done_link);
    }
    if (executed) task_finished(g);
  }
}

/* ───────────────────── Helpers ───────────────────── */

/* Drain the done queue, freeing all completed tasks.
 * Must be called from a single thread (no concurrent pop). */
static void drain_done(struct xTaskGroup_ *g) {
  xMpsc *node;
  while ((node = xMpscPop(&g->done_head, &g->done_tail)) != NULL) {
    struct xTask_ *t = xContainerOf(node, struct xTask_, done_link);
    task_free(g, t);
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
  return true;
}

/* ───────────────────── xTaskGroup API ───────────────────── */

xTaskGroup xTaskGroupCreate(const xTaskGroupConf *conf) {
  struct xTaskGroup_ *g;

  g = (struct xTaskGroup_ *)calloc(1, sizeof(struct xTaskGroup_));
  if (!g) return NULL;

  /* max_threads: 0 means unlimited (no cap) — use a large default cap */
  g->max_threads = (conf && conf->nthreads) ? conf->nthreads : (size_t)-1;
  g->nthreads    = 0;
  g->workers     = NULL;
  g->qcap        = (conf && conf->queue_cap) ? conf->queue_cap : 0;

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

  xAtomicStore(&g->pending, 0, xAtomicSeqCst);
  g->idle     = 0;
  g->shutdown = false;

  return g;
}

void xTaskGroupDestroy(xTaskGroup g_) {
  struct xTaskGroup_ *g = grp(g_);
  size_t              i;

  if (!g) return;

  xMutexLock(&g->qlock);
  g->shutdown = true;
  xCondBroadcast(&g->qcond); /* wake all idle workers */
  xMutexUnlock(&g->qlock);

  for (i = 0; i < g->nthreads; i++) {
    xThreadJoin(g->workers[i]);
  }

  /* Drain and free any remaining queued tasks */
  while (g->qhead) {
    struct xTask_ *t = g->qhead;
    g->qhead         = t->next;
    xSlabMtFree(g->task_pool, t);
  }

  /* Free completed tasks (both waited and not-waited) */
  drain_done(g);

  free(g->workers);
  xMutexDestroy(&g->qlock);
  xCondDestroy(&g->qcond);
  xCondDestroy(&g->wcond);
  xSlabMtDestroy(g->task_pool);
  free(g);
}

static xTask task_submit(xTaskGroup g_, xTaskFunc fn, void *arg, bool detached) {
  struct xTaskGroup_ *g = grp(g_);
  struct xTask_      *task;

  if (!g_ || !fn) return NULL;

  task = task_alloc(g);
  if (!task) return NULL;

  task->fn       = fn;
  task->arg      = arg;
  task->note     = (xNote)X_NOTE_INIT;
  task->result   = NULL;
  task->group    = g;
  task->detached = detached;
  task->next     = NULL;
  xAtomicStore(&task->state, TASK_QUEUED, xAtomicRelaxed);

  xMutexLock(&g->qlock);

  /* Check queue capacity */
  if (g->shutdown || (g->qcap > 0 && g->qsize >= g->qcap)) {
    xMutexUnlock(&g->qlock);
    xSlabMtFree(g->task_pool, task);
    return NULL;
  }

  /* Enqueue the task first */
  if (g->qtail) {
    g->qtail->next = task;
  } else {
    g->qhead = task;
  }
  g->qtail = task;
  g->qsize++;

  xAtomicFetchAdd(&g->pending, 1, xAtomicRelaxed);

  /* Try to dispatch to an idle worker first */
  if (g->idle > 0) {
    xCondSignal(&g->qcond);
    xMutexUnlock(&g->qlock);
    return task;
  }

  /* No idle worker — try to spawn a new one if under the cap */
  if (spawn_one_worker(g)) {
    xCondSignal(&g->qcond);
  } else if (g->nthreads == 0) {
    /* No worker exists and the first one could not be started. Leaving
     * the task queued would hand out a handle that can never complete
     * (and xWorkSubmit would borrow a slot that xTaskGroupDestroy later
     * frees while xWork still references it). Roll the submission back. */
    struct xTask_ *prev = NULL;
    if (g->qhead == task) {
      g->qhead = NULL;
      g->qtail = NULL;
    } else {
      prev = g->qhead;
      while (prev && prev->next != task)
        prev = prev->next;
      if (prev) {
        prev->next = NULL;
        g->qtail   = prev;
      }
    }
    g->qsize--;
    xAtomicFetchSub(&g->pending, 1, xAtomicRelaxed);
    xMutexUnlock(&g->qlock);
    task_free(g, task);
    return NULL;
  }
  /* If at cap with existing workers, leave the task in the queue;
   * they will pick it up. */

  xMutexUnlock(&g->qlock);
  return task;
}

xTask xTaskSubmit(xTaskGroup g, xTaskFunc fn, void *arg) {
  return task_submit(g, fn, arg, false);
}

xTask task_submit_detached(xTaskGroup g, xTaskFunc fn, void *arg) {
  return task_submit(g, fn, arg, true);
}

xErrno xTaskWait(xTask t_, void **result) {
  struct xTask_ *t = tsk(t_);

  if (!t) return xErrno_InvalidArg;

  /* The fast path for an already signalled note is a single atomic load. */
  xNoteWait(&t->note);

  long s = xAtomicLoad(&t->state, xAtomicAcquire);
  if (s == TASK_CANCELLED) {
    return xErrno_Cancelled;
  }

  if (result) *result = t->result;
  return xErrno_Ok;
}

xErrno xTaskCancel(xTask t_) {
  struct xTask_ *t = tsk(t_);

  if (!t) return xErrno_InvalidArg;

  /* Try to transition QUEUED → CANCELLED.
   * If the CAS succeeds the task was still queued — the worker will
   * see CANCELLED when it dequeues and skip fn().  The caller may
   * safely release the arg.
   *
   * If the CAS fails the task is already RUNNING or DONE — we
   * return xErrno_InProgress so the caller knows fn() is (or was) in
   * flight and must xTaskWait() before releasing the arg. */
  /* Detached slots may be recycled as soon as the worker observes
   * CANCELLED. Read everything that path needs before the CAS. */
  struct xTaskGroup_ *g        = t->group;
  bool                detached = t->detached;
  long                expected = TASK_QUEUED;
  if (xAtomicCasStrong(&t->state, &expected, TASK_CANCELLED, xAtomicAcqRel)) {
    if (!detached) xNoteSignal(&t->note);
    task_finished(g);
    return xErrno_Ok;
  }

  return xErrno_InProgress;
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
