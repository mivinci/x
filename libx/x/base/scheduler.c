/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * scheduler.c - Cooperative scheduling across independently driven loops.
 */

#include "scheduler.h"

#include "event_private.h"
#include "mpsc_private.h"
#include "scheduler_queue.h"

#include <stdlib.h>

#ifndef X_TRACING
#define X_TRACING 0
#endif

#if X_TRACING
#include <x/base/trace.h>
#endif

/* A shard list owns the completion reference through finish. A queued
 * pointer, a stolen batch and an executing worker successively borrow that
 * reference. Only the thread that changes Idle or Running to Scheduled may
 * publish it. */
enum Phase {
  Idle,
  Scheduled,
  ScheduledAbort,
  Running,
  RunningNotified,
  RunningAbort,
  Closed
};

struct xRunnable_ {
  xList                   live;
  xMpsc                   ready;
  int                     refs;
  int                     phase;
  struct SchedulerShard_ *shard;
  xPollFunc               poll;
  xFinishFunc             finish;
  void                   *body;
#if X_TRACING
  xTraceContext trace;
#endif
};

#if X_TRACING
static inline void task_trace(struct xRunnable_ *task, xTraceKind kind, uint64_t value) {
  X_TRACE_AT(task->trace, kind, task->trace.task_id, value);
}
#ifdef _MSC_VER
static __declspec(thread) uint64_t tl_active_task_id;
#else
static __thread uint64_t tl_active_task_id;
#endif
#else
#define task_trace(task, kind, value) ((void)0)
#endif

enum {
  SCHEDULER_SHARDS = 16
};

/* A runnable keeps its shard across steals and worker detach. The parent
 * pointer lets it share the scheduler reference without growing the task. */
struct SchedulerShard_ {
  xScheduler scheduler;
  xMutex     lock;
  xList      live;
  bool       notify_on_empty;
};

enum {
  WAITER_UNIT    = 2,
  NOTICE_PENDING = 1
};

struct xScheduler_ {
  /* Keep the shared counters and injection queue together on the hot path. */
  int      refs;
  int      ready_count;  /* hint, includes a batch while it is changing queues */
  unsigned waiters;      /* waiter count and notice mirror, see set_notice */
  unsigned worker_count; /* atomic; lifecycle writes are serialized by lock */
  bool     stopping;
  bool     accepting; /* written under s->lock and all shard locks */
  xMpsc   *head;
  xMpsc   *tail;
  xMutex   consumer; /* serialize pops independently of admission and wakeup */

  xMutex           lock;
  xCond            drained;
  xList            workers;
  xList            sleepers;
  xSchedulerWorker spinner;
  xSchedulerWorker notified;

  struct SchedulerShard_ shards[SCHEDULER_SHARDS];
};

struct xSchedulerWorker_ {
  xList               link;
  xList               sleeper;
  int                 refs;
  xScheduler          scheduler;
  struct xEventLoop_ *loop;
  uintptr_t           owner;
  xSchedulerWorker    previous;
  xRunnable           handoff; /* protected by scheduler->lock until the backend returns */
  bool                sleeping;
  bool                external;
  int                 signalled;
  /* Owner-only fields, apart from stealing from the queue. */
  bool                  received;
  bool                  polled;
  bool                  has_sample;
  uint64_t              last_sample;
  unsigned              seed;
  unsigned              active;
  bool                  prefer_global;
  struct SchedulerQueue local;
};

/* Entering a loop on a foreign thread for a post must never grant access
 * to its single-writer queue. A thread can own more than one loop. */
#ifdef _MSC_VER
static __declspec(thread) xSchedulerWorker attached;
static __declspec(thread) unsigned         tl_shard;
#else
static __thread xSchedulerWorker attached;
static __thread unsigned         tl_shard;
#endif

static xSchedulerWorker local_worker(xScheduler scheduler) {
  xEventLoop current = xEventLoopCurrent();
  for (xSchedulerWorker w = attached; w; w = w->previous) {
    if (w->scheduler == scheduler && w->loop == current) return w;
  }
  return NULL;
}

static bool owns_worker(xSchedulerWorker worker) {
  return worker && worker->owner == loop_thread_id() && worker->loop == xEventLoopCurrent();
}

static void worker_release(xSchedulerWorker worker) {
  if (xAtomicSub(&worker->refs, 1, xAtomicAcqRel) == 0) free(worker);
}

/* Cold-path lock order is s->lock, then all shards in ascending index order.
 * Nothing may acquire s->lock while holding a shard lock. */
static void lock_all_shards(xScheduler s) {
  for (unsigned i = 0; i < SCHEDULER_SHARDS; ++i)
    xMutexLock(&s->shards[i].lock);
}

static void unlock_all_shards(xScheduler s) {
  for (unsigned i = SCHEDULER_SHARDS; i-- > 0;)
    xMutexUnlock(&s->shards[i].lock);
}

static struct SchedulerShard_ *first_nonempty_shard_locked(xScheduler s) {
  for (unsigned i = 0; i < SCHEDULER_SHARDS; ++i) {
    if (!xListEmpty(&s->shards[i].live)) return &s->shards[i];
  }
  return NULL;
}

xScheduler xSchedulerCreate(void) {
  xScheduler s = calloc(1, sizeof(*s));
  if (!s) return NULL;
  s->refs = 1;
  xMutexInit(&s->lock);
  xCondInit(&s->drained);
  xListInit(&s->workers);
  xListInit(&s->sleepers);
  for (unsigned i = 0; i < SCHEDULER_SHARDS; ++i) {
    s->shards[i].scheduler = s;
    xMutexInit(&s->shards[i].lock);
    xListInit(&s->shards[i].live);
  }
  xMutexInit(&s->consumer);
  return s;
}

void xSchedulerRetain(xScheduler s) {
  if (s) xAtomicAdd(&s->refs, 1, xAtomicRelaxed);
}

void xSchedulerRelease(xScheduler s) {
  if (!s || xAtomicSub(&s->refs, 1, xAtomicAcqRel)) return;
  xCondDestroy(&s->drained);
  xMutexDestroy(&s->consumer);
  xMutexDestroy(&s->lock);
  for (unsigned i = 0; i < SCHEDULER_SHARDS; ++i)
    xMutexDestroy(&s->shards[i].lock);
  free(s);
}

void xRunnableRetain(xRunnable task) {
  if (task) xAtomicAdd(&task->refs, 1, xAtomicRelaxed);
}

void xRunnableRelease(xRunnable task) {
  if (!task || xAtomicSub(&task->refs, 1, xAtomicAcqRel)) return;
  xSchedulerRelease(task->shard->scheduler);
#if X_TRACING
  xTraceRelease(task->trace);
#endif
  free(task);
}

xErrno xSchedulerAttach(xScheduler s, xEventLoop handle, xSchedulerWorker *out) {
  if (!s || !handle || !out) return xErrno_InvalidArg;
  if (handle != xEventLoopCurrent()) return xErrno_InvalidContext;
  struct xEventLoop_ *loop = handle;
  if (loop_closing(loop)) return xErrno_InvalidState;
  if (loop->worker) return xErrno_Busy;

  xSchedulerWorker w = calloc(1, sizeof(*w));
  if (!w) return xErrno_NoMemory;
  w->refs      = 1;
  w->loop      = loop;
  w->owner     = loop_thread_id();
  w->scheduler = s;
  w->external  = loop->scheduler.external_poll;

  xMutexLock(&s->lock);
  if (s->stopping) {
    xMutexUnlock(&s->lock);
    free(w);
    return xErrno_InvalidState;
  }
  xSchedulerRetain(s);
  unsigned count = xAtomicAdd(&s->worker_count, 1, xAtomicRelaxed);
  w->seed        = count;
  if (w->external) xAtomicAdd(&s->waiters, WAITER_UNIT, xAtomicAcqRel);
  w->previous  = attached;
  attached     = w;
  loop->worker = w;
  xListAddTail(&s->workers, &w->link);
  if (count == 1) {
    lock_all_shards(s);
    s->accepting = true;
    unlock_all_shards(s);
  }
  xMutexUnlock(&s->lock);
  *out = w;
  return xErrno_Ok;
}

static bool hook_ready(void *arg) {
  return xSchedulerReady(arg);
}

static int hook_run(void *arg, int budget) {
  int count = 0;
  while (count < budget) {
    int used = xSchedulerRunOne(arg, budget - count);
    if (!used) break;
    count += used;
  }
  return count;
}

xErrno xSchedulerInstall(xSchedulerWorker w) {
  if (!w) return xErrno_InvalidArg;
  if (!owns_worker(w)) return xErrno_InvalidContext;
  xEventLoopScheduler *hook = &w->loop->scheduler;
  if (hook->context || hook->run || hook->ready || hook->destroy) return xErrno_Busy;
  hook->context = w;
  hook->ready   = hook_ready;
  hook->run     = hook_run;
  return xErrno_Ok;
}

void scheduler_external_poll(xSchedulerWorker w) {
  xScheduler s = w->scheduler;
  xMutexLock(&s->lock);
  if (!w->external) {
    xAtomicAdd(&s->waiters, WAITER_UNIT, xAtomicAcqRel);
    w->external = true;
  }
  xMutexUnlock(&s->lock);
}

static bool has_work_locked(xScheduler s) {
  if (!xMpscEmpty(&s->head)) return true;
  if (!xAtomicLoad(&s->ready_count, xAtomicAcquire)) return false;
  xList *link;
  xListForEach(link, &s->workers) {
    xSchedulerWorker w = xContainerOf(link, struct xSchedulerWorker_, link);
    if (queue_stealable(&w->local)) return true;
  }
  return false;
}

static void remove_sleeper(xSchedulerWorker w) {
  if (!w->sleeping) return;
  xListDel(&w->sleeper);
  w->sleeping = false;
}

static xSchedulerWorker pop_sleeper(xScheduler s) {
  xSchedulerWorker w = xContainerOf(s->sleepers.prev, struct xSchedulerWorker_, sleeper);
  remove_sleeper(w);
  return w;
}

/* Keep the recipient under s->lock. Only the low bit is visible to
 * concurrent publishers, which never touch the worker or its backend. */
static void set_notice(xScheduler s, xSchedulerWorker w) {
  s->notified = w;
  xAtomicOr(&s->waiters, NOTICE_PENDING, xAtomicAcqRel);
}

static void clear_notice(xScheduler s) {
  s->notified = NULL;
  xAtomicAnd(&s->waiters, ~(unsigned)NOTICE_PENDING, xAtomicAcqRel);
}

static void notify_locked(xScheduler s, bool published) {
  if (s->notified || !xAtomicLoad(&s->waiters, xAtomicRelaxed)) return;
  if (!published && !has_work_locked(s)) return;
  if (!s->spinner && xListEmpty(&s->sleepers)) {
    /* The last internal sleeper may have claimed just one item. External
     * pollers also need the relay before that task enters user code. */
    xList *link;
    xListForEach(link, &s->workers) {
      xSchedulerWorker w = xContainerOf(link, struct xSchedulerWorker_, link);
      if (w->external) xEventLoopWake(w->loop);
    }
    return;
  }
  if (s->spinner) {
    set_notice(s, s->spinner);
    xAtomicXchg(&s->spinner->signalled, 1, xAtomicRelease);
    return;
  }
  xSchedulerWorker w = pop_sleeper(s);
  set_notice(s, w);
  xEventLoopWake(w->loop);
}

/* Publish before the RMW. A waiter registering later must see the work
 * on its final check. If a notice is pending, clearing it acquires every
 * coalesced publication before the recipient claims or relays the work. */
static void notify_waiter(xScheduler s, bool published) {
  unsigned waiters = xAtomicFetchAdd(&s->waiters, 0, xAtomicAcqRel);
  if (!waiters || (waiters & NOTICE_PENDING)) return;
  xMutexLock(&s->lock);
  notify_locked(s, published);
  xMutexUnlock(&s->lock);
}

void xSchedulerRelay(xSchedulerWorker w) {
  if (!owns_worker(w) || !w->received) return;
  w->received  = false;
  xScheduler s = w->scheduler;
  xMutexLock(&s->lock);
  notify_locked(s, false);
  xMutexUnlock(&s->lock);
}

static bool recent_activity(xSchedulerWorker w, bool may_spin) {
  bool sample = w->polled && may_spin && !xAtomicLoad(&w->loop->wake_pending, xAtomicAcquire);
  w->polled   = false;
  if (!sample) return false;
  uint64_t now    = xMonoNs();
  bool     recent = w->has_sample && now - w->last_sample <= 16000;
  w->last_sample  = now;
  w->has_sample   = true;
  return recent;
}

/* Register before the final ready check. Poll/timeout queries never
 * register a sleeper. The lock protects selection and backend lifetime. */
bool scheduler_prepare_wait(xSchedulerWorker w, bool may_spin) {
  xScheduler s = w->scheduler;
  w->received  = false;
  bool recent  = recent_activity(w, may_spin);
  xMutexLock(&s->lock);
  xAtomicAdd(&s->waiters, WAITER_UNIT, xAtomicAcqRel);
  if (recent && !s->stopping && !s->spinner && !has_work_locked(s)) {
    s->spinner = w;
    xAtomicXchg(&w->signalled, 0, xAtomicRelaxed);
    xMutexUnlock(&s->lock);
    uint64_t start = xMonoNs();
    while (!xAtomicLoad(&w->signalled, xAtomicAcquire) &&
           !xAtomicLoad(&w->loop->wake_pending, xAtomicAcquire) && xMonoNs() - start < 2000) {
#if defined(_MSC_VER)
      YieldProcessor();
#elif defined(__aarch64__)
      __asm__ volatile("yield");
#elif defined(__x86_64__)
      __builtin_ia32_pause();
#endif
    }
    xMutexLock(&s->lock);
    s->spinner = NULL;
    if (s->notified == w) {
      clear_notice(s);
      w->received = true;
    }
  }
  bool wait = !w->received && !queue_count(queue_snapshot(&w->local)) && !has_work_locked(s);
  if (wait) {
    w->sleeping = true;
    xListAddTail(&s->sleepers, &w->sleeper);
  } else {
    xAtomicSub(&s->waiters, WAITER_UNIT, xAtomicAcqRel);
    w->received = true;
  }
  xMutexUnlock(&s->lock);
  return wait;
}

void scheduler_end_wait(xSchedulerWorker w) {
  xScheduler s = w->scheduler;
  xMutexLock(&s->lock);
  w->received = s->notified == w;
  if (w->received) clear_notice(s);
  remove_sleeper(w);
  xAtomicSub(&s->waiters, WAITER_UNIT, xAtomicAcqRel);
  if (w->handoff) {
    /* Publish before dispatching any other event. The owner can now run
     * the task, or relay it to a thief if a callback occupies this loop. */
    xAtomicAdd(&s->ready_count, 1, xAtomicRelease);
    if (!queue_push(&w->local, &w->handoff, 1)) xMpscPush(&s->head, &s->tail, &w->handoff->ready);
    w->handoff  = NULL;
    w->received = true;
  }
  xMutexUnlock(&s->lock);
}

xErrno xSchedulerDetach(xSchedulerWorker w) {
  if (!w) return xErrno_InvalidArg;
  if (!owns_worker(w)) return xErrno_InvalidContext;
  if (w->active) return xErrno_Busy;
  xScheduler s = w->scheduler;
  /* Lifecycle cold paths take s->lock before shard locks. No path takes
   * s->lock while holding a shard lock. */
  xMutexLock(&s->lock);
  if (xAtomicLoad(&s->worker_count, xAtomicRelaxed) == 1) {
    lock_all_shards(s);
    bool busy = first_nonempty_shard_locked(s) != NULL;
    if (!busy) s->accepting = false;
    unlock_all_shards(s);
    if (busy) {
      xMutexUnlock(&s->lock);
      return xErrno_Busy;
    }
  }
  xEventLoopScheduler *hook = &w->loop->scheduler;
  if (hook->run == hook_run && hook->context == w) {
    hook->context = NULL;
    hook->run     = NULL;
    hook->ready   = NULL;
  }
  w->loop->worker       = NULL;
  xSchedulerWorker *pos = &attached;
  while (*pos != w)
    pos = &(*pos)->previous;
  *pos = w->previous;
  xAtomicSub(&s->worker_count, 1, xAtomicRelaxed);
  if (w->external) xAtomicSub(&s->waiters, WAITER_UNIT, xAtomicAcqRel);
  xListDel(&w->link);
  xRunnable task;
  while ((task = queue_pop(&w->local)) != NULL) {
    task_trace(task, xTraceKind_TaskEnqueue, 0);
    xMpscPush(&s->head, &s->tail, &task->ready);
  }
  notify_locked(s, !xMpscEmpty(&s->head));
  xMutexUnlock(&s->lock);
  worker_release(w);
  xSchedulerRelease(s);
  return xErrno_Ok;
}

void scheduler_destroy_worker(xSchedulerWorker w) {
  if (xSchedulerDetach(w) != xErrno_Busy) return;
  /* A loop destroyed with no peers must not strand suspended tasks.
   * Concurrent publishers can still be completing an Idle -> Scheduled. */
  xSchedulerStop(w->scheduler);
  while (xSchedulerDetach(w) == xErrno_Busy)
    xSchedulerRunOne(w, 1);
}

static void publish_batch(xScheduler s, xRunnable const *batch, unsigned count) {
  for (unsigned i = 1; i < count; ++i)
    batch[i - 1]->ready.next = &batch[i]->ready;
  mpsc_push_range(&s->head, &s->tail, &batch[0]->ready, &batch[count - 1]->ready);
}

static void enqueue(xRunnable task, xSchedulerWorker w) {
  xScheduler s = task->shard->scheduler;
  task_trace(task, xTraceKind_TaskEnqueue, 0);
  xAtomicAdd(&s->ready_count, 1, xAtomicRelease);
  if (!w) {
    xMpscPush(&s->head, &s->tail, &task->ready);
  } else if (queue_push(&w->local, &task, 1)) {
    if (w->external) xEventLoopWake(w->loop);
  } else {
    xRunnable batch[QUEUE_CAPACITY / 2 + 1];
    unsigned  moved = queue_transfer(&w->local, batch, true);
    batch[moved]    = task;
    publish_batch(s, batch, moved + 1);
  }
  notify_waiter(s, true);
}

xErrno xSchedulerSubmit(xScheduler s, xPollFunc poll, xFinishFunc finish, void *body,
                        xRunnable *out) {
  if (!s || !poll || !finish || !out) return xErrno_InvalidArg;
  xRunnable task = calloc(1, sizeof(*task));
  if (!task) return xErrno_NoMemory;
  task->refs   = 2;
  task->phase  = Scheduled;
  task->poll   = poll;
  task->finish = finish;
  task->body   = body;
  task->shard  = &s->shards[tl_shard++ % SCHEDULER_SHARDS];
#if X_TRACING
  xTraceContext trace = xTraceCurrent();
  if (trace.sink) xTraceRetain(trace);
  task->trace = trace;
#endif
  xSchedulerWorker        w     = local_worker(s);
  struct SchedulerShard_ *shard = task->shard;
  xMutexLock(&shard->lock);
  if (!s->accepting) {
    xMutexUnlock(&shard->lock);
#if X_TRACING
    xTraceRelease(task->trace);
#endif
    free(task);
    return xErrno_InvalidState;
  }
  xSchedulerRetain(s);
#if X_TRACING
  if (task->trace.sink && (!task->trace.task_id || task->trace.task_id == tl_active_task_id))
    task->trace.task_id = xTraceNextId();
  task_trace(task, xTraceKind_TaskSubmit, 0);
#endif
  xListAddTail(&shard->live, &task->live);
  *out = task;
  xMutexUnlock(&shard->lock);
  /* Registration is complete; Stop can only mark an unpublished task
   * aborted, so this caller publishes it exactly once. No waiters means
   * there is no sleeper handoff to protect. Never take s->lock under a
   * shard lock. */
  if (!w || !xAtomicLoad(&s->waiters, xAtomicAcquire)) {
    enqueue(task, w);
    return xErrno_Ok;
  }
  xMutexLock(&s->lock);
  /* A worker can reclaim a new child before a sleeping peer even returns
   * from poll. Give each actual sleeper at most one first turn. Removing
   * it under the wait lock pairs this publication with scheduler_end_wait.
   * Until then the shard list owns the task and abort can still mark it. */
  if (!xListEmpty(&s->sleepers)) {
    task_trace(task, xTraceKind_TaskEnqueue, 0);
    xSchedulerWorker idle = pop_sleeper(s);
    idle->handoff         = task;
    xEventLoopWake(idle->loop);
    xMutexUnlock(&s->lock);
    return xErrno_Ok;
  }
  xMutexUnlock(&s->lock);
  enqueue(task, w);
  return xErrno_Ok;
}

/* A successful Idle transition transfers the enqueue obligation to the
 * caller. Even coalesced wakes publish their writes to the next poll. */
static bool signal_task(xRunnable task, bool aborting) {
  int phase = xAtomicLoad(&task->phase, xAtomicAcquire);
  for (;;) {
    int next;
    switch (phase) {
    case Idle:
    case Scheduled:
      next = aborting ? ScheduledAbort : Scheduled;
      break;
    case Running:
    case RunningNotified:
      next = aborting ? RunningAbort : RunningNotified;
      break;
    default:
      return false;
    }
    if (xAtomicCasStrong(&task->phase, &phase, next, xAtomicAcqRel)) {
#if X_TRACING
      if (aborting) {
        task_trace(task, xTraceKind_TaskCancel, 0);
      } else if (phase == Idle || phase == Running) {
        task_trace(task, xTraceKind_TaskWake, 0);
      }
#endif
      return phase == Idle;
    }
  }
}

void xRunnableWake(xRunnable task) {
  if (task && signal_task(task, false)) enqueue(task, local_worker(task->shard->scheduler));
}

void xRunnableAbort(xRunnable task) {
  if (task && signal_task(task, true)) enqueue(task, local_worker(task->shard->scheduler));
}

void xSchedulerStop(xScheduler s) {
  if (!s) return;
  xMutexLock(&s->lock);
  if (!s->stopping) {
    lock_all_shards(s);
    s->stopping  = true;
    s->accepting = false;
    for (unsigned i = 0; i < SCHEDULER_SHARDS; ++i) {
      xList *link;
      xListForEach(link, &s->shards[i].live) {
        xRunnable task = xContainerOf(link, struct xRunnable_, live);
        if (signal_task(task, true)) {
          task_trace(task, xTraceKind_TaskEnqueue, 0);
          xAtomicAdd(&s->ready_count, 1, xAtomicRelease);
          xMpscPush(&s->head, &s->tail, &task->ready);
        }
      }
    }
    unlock_all_shards(s);
    xList *link;
    xListForEach(link, &s->workers) {
      xSchedulerWorker w = xContainerOf(link, struct xSchedulerWorker_, link);
      xEventLoopWake(w->loop);
    }
  }
  xMutexUnlock(&s->lock);
}

xErrno xSchedulerDrain(xScheduler s) {
  if (!s) return xErrno_InvalidArg;
  for (xSchedulerWorker w = attached; w; w = w->previous)
    if (w->scheduler == s) return xErrno_Busy;
  xMutexLock(&s->lock);
  for (;;) {
    lock_all_shards(s);
    struct SchedulerShard_ *nonempty = first_nonempty_shard_locked(s);
    if (nonempty) nonempty->notify_on_empty = true;
    unlock_all_shards(s);
    if (!nonempty) break;
    xCondWait(&s->drained, &s->lock);
  }
  xMutexUnlock(&s->lock);
  return xErrno_Ok;
}

bool xSchedulerReady(xSchedulerWorker w) {
  if (!owns_worker(w)) return false;
  return xAtomicLoad(&w->scheduler->ready_count, xAtomicAcquire) != 0;
}

bool scheduler_has_peers(xSchedulerWorker w) {
  return xAtomicLoad(&w->scheduler->worker_count, xAtomicRelaxed) > 1;
}

/* Amortize the consumer lock under load. A peer can steal the second
 * item before the first poll returns. Leave single-worker FIFO order and
 * alternation with existing local work intact. */
static xRunnable take_global(xSchedulerWorker w, int ready) {
  xScheduler s = w->scheduler;
  const bool batch =
    ready >= STEAL_BATCH && scheduler_has_peers(w) && !queue_count(queue_snapshot(&w->local));
  xMutexLock(&s->consumer);
  xMpsc *first = xMpscPop(&s->head, &s->tail);
  xMpsc *extra = first && batch ? xMpscPop(&s->head, &s->tail) : NULL;
  xMutexUnlock(&s->consumer);
  if (!first) return NULL;
  if (extra) {
    xRunnable next = xContainerOf(extra, struct xRunnable_, ready);
    if (!queue_push(&w->local, &next, 1)) xMpscPush(&s->head, &s->tail, extra);
  }
  return xContainerOf(first, struct xRunnable_, ready);
}

static xSchedulerWorker choose_peer_locked(xSchedulerWorker w) {
  xScheduler s     = w->scheduler;
  unsigned   count = xAtomicLoad(&s->worker_count, xAtomicRelaxed);
  if (count < 2) return NULL;
  w->seed        = w->seed * 1664525u + 1013904223u;
  unsigned peers = count - 1;
  unsigned skip  = (w->seed >> 8) % peers;
  xList   *pos   = &w->link;
  for (unsigned i = 0; i < peers + skip; ++i) {
    do {
      pos = pos->next;
    } while (pos == &s->workers || pos == &w->link);
    if (i < skip) continue;
    xSchedulerWorker peer = xContainerOf(pos, struct xSchedulerWorker_, link);
    if (!queue_stealable(&peer->local)) continue;
    xAtomicAdd(&peer->refs, 1, xAtomicRelaxed);
    return peer;
  }
  return NULL;
}

static xRunnable steal(xSchedulerWorker w) {
  xScheduler s = w->scheduler;
  xMutexLock(&s->lock);
  xSchedulerWorker peer = choose_peer_locked(w);
  xMutexUnlock(&s->lock);
  if (!peer) return NULL;

  xRunnable batch[STEAL_BATCH];
  unsigned  count = queue_transfer(&peer->local, batch, false);
  worker_release(peer);
  if (!count) return NULL;
#if X_TRACING
  for (unsigned i = 0; i < count; ++i)
    task_trace(batch[i], xTraceKind_TaskSteal, count);
  if (count > 1)
    for (unsigned i = 1; i < count; ++i)
      task_trace(batch[i], xTraceKind_TaskEnqueue, 0);
#endif
  if (count > 1) {
    if (!queue_push(&w->local, batch + 1, count - 1)) publish_batch(s, batch + 1, count - 1);
  }
  return batch[0];
}

static xRunnable claim(xSchedulerWorker w) {
  xScheduler s     = w->scheduler;
  int        ready = xAtomicLoad(&s->ready_count, xAtomicAcquire);
  if (!ready) return NULL;
  /* Only this worker can grow its queue. If all observed work is local,
   * skip an empty global lookup even when it is the FIFO's turn. */
  bool local_first = !w->prefer_global || (unsigned)ready == queue_count(queue_snapshot(&w->local));
  xRunnable task   = local_first ? queue_pop(&w->local) : NULL;
  bool      from_global = false;
  if (!task) {
    task        = take_global(w, ready);
    from_global = task != NULL;
  }
  if (!task) {
    if (!local_first) task = queue_pop(&w->local);
    if (!task) task = steal(w);
    if (!task) return NULL;
  }
  w->prefer_global = !from_global;
  if (xAtomicSub(&s->ready_count, 1, xAtomicAcqRel)) notify_waiter(s, false);
  return task;
}

static void finish_task(xRunnable task, bool aborted) {
  xScheduler s = task->shard->scheduler;
  xAtomicXchg(&task->phase, Closed, xAtomicAcqRel);
#if X_TRACING
  uint64_t previous_task = tl_active_task_id;
  tl_active_task_id      = task->trace.task_id;
  xTraceContext previous = xTraceSwap(task->trace);
#endif
  task->finish(task->body, aborted);
#if X_TRACING
  task_trace(task, xTraceKind_TaskFinish, aborted ? 1 : 0);
  xTraceSwap(previous);
  tl_active_task_id = previous_task;
#endif
  struct SchedulerShard_ *shard = task->shard;
  xMutexLock(&shard->lock);
  xListDel(&task->live);
  bool notify = xListEmpty(&shard->live) && shard->notify_on_empty;
  if (notify) shard->notify_on_empty = false;
  xMutexUnlock(&shard->lock);
  if (notify) {
    xMutexLock(&s->lock);
    xCondBroadcast(&s->drained);
    xMutexUnlock(&s->lock);
  }
  xRunnableRelease(task);
}

static int run_task(xSchedulerWorker w, xRunnable task, int budget) {
  int phase = Scheduled;
  if (!xAtomicCasStrong(&task->phase, &phase, Running, xAtomicAcqRel)) {
    finish_task(task, true);
    return 1;
  }

  int used = 0;
  for (;;) {
    ++used;
#if X_TRACING
    uint64_t previous_task = tl_active_task_id;
    tl_active_task_id      = task->trace.task_id;
    xTraceContext previous = xTraceSwap(task->trace);
    task_trace(task, xTraceKind_TaskPollBegin, 0);
#endif
    xPoll result = task->poll(task->body, task);
#if X_TRACING
    task_trace(task, xTraceKind_TaskPollEnd, (uint64_t)result);
    xTraceSwap(previous);
    tl_active_task_id = previous_task;
#endif
    w->polled = true;
    if (result == xPoll_Ready) {
      finish_task(task, false);
      return used;
    }

    /* Commit suspension and notification with one atomic transition.
     * Once idle or republished, this worker must not touch task again. */
    phase = Running;
    for (;;) {
      if (phase == RunningAbort) {
        finish_task(task, true);
        return used;
      }
      int next = Idle;
      if (result == xPoll_Yield) {
        next = Scheduled;
      } else if (phase == RunningNotified) {
        bool can_continue =
          used < budget && used < 8 && !xSchedulerReady(w) && !loop_has_ready_tasks(w->loop);
        next = can_continue ? Running : Scheduled;
      }
      if (!xAtomicCasStrong(&task->phase, &phase, next, xAtomicAcqRel)) continue;
      if (next == Running) break;
      if (next == Scheduled) {
        if (result == xPoll_Yield) task_trace(task, xTraceKind_TaskYield, 0);
        enqueue(task, w);
      }
      return used;
    }
  }
}

int xSchedulerRunOne(xSchedulerWorker w, int budget) {
  if (budget <= 0 || !owns_worker(w)) return 0;
  xRunnable task = claim(w);
  if (!task) {
    xSchedulerRelay(w);
    return 0;
  }
  w->received = false;
  ++w->active;
  int used = run_task(w, task, budget);
  --w->active;
  return used;
}
