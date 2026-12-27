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

#include <x/base/trace.h>

/* Admission owns the completion reference through finish. A queued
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
  SCHEDULER_SHARDS  = 16,
  SHARDS_PER_WORKER = 4,
  RUNNABLE_CACHE    = 64,
  REFILL_BUSY       = STEAL_BATCH + 1
};

enum {
  SHARD_CLOSED  = 1,
  ACTIVE_UNIT   = 2
};

/* Active counts queued tasks and callbacks in progress, with the low bit
 * closing admission. Only the locked path can start an empty shard, so a
 * last detach or drain can still check for zero under all shard locks. */
struct xSchedulerShard_ {
  xScheduler scheduler;
  xMutex     lock;
  xList      live;
  unsigned   active;
  bool       notify_on_empty;
};

enum {
  WAITER_UNIT    = 2,
  NOTICE_PENDING = 1
};

struct xScheduler_ {
  int      refs;
  unsigned injected;     /* batch hint for the global FIFO only */
  unsigned waiters;      /* waiter count and notice mirror, see set_notice */
  unsigned worker_count; /* atomic; lifecycle writes are serialized by lock */
  int      stopping;
  bool     accepting; /* written under s->lock and all shard locks */
  xMpsc   *head;
  xMpsc   *tail;
  xMutex   consumer; /* serialize pops independently of admission and wakeup */

  xMutex           lock;
  xCond            drained;
  bool             closed;
  void (*on_drained)(void *);
  void            *drain_arg;
  xList            workers;
  xList            sleepers;
  xSchedulerWorker spinner;
  xSchedulerWorker notified;

  struct xSchedulerShard_ shards[SCHEDULER_SHARDS];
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
  int                 producing; /* steal hint, set while a poll submits children */
  /* Owner-only fields, apart from stealing from the queue. */
  bool                  received;
  bool                  polled;
  bool                  has_sample;
  uint64_t              last_sample;
  uint64_t              batch_until;
  unsigned              shard_base;
  unsigned              submitted;
  unsigned              seed;
  unsigned              active;
  bool                  prefer_global;
  struct SchedulerQueue local;
  unsigned              spare_count;
  xRunnable             spare[RUNNABLE_CACHE];
  /* One batch of raw storage can travel back from a thief. The producer
   * alone consumes it. Zero means empty, REFILL_BUSY reserves the slots. */
  unsigned  returned;
  xRunnable refill[STEAL_BATCH];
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
  if (xAtomicSub(&worker->refs, 1, xAtomicAcqRel)) return;
  /* A thief can finish a transfer after the owner detaches. */
  while (worker->spare_count)
    free(worker->spare[--worker->spare_count]);
  for (unsigned i = 0; i < worker->returned; ++i)
    free(worker->refill[i]);
  free(worker);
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

static struct xSchedulerShard_ *first_nonempty_shard_locked(xScheduler s) {
  for (unsigned i = 0; i < SCHEDULER_SHARDS; ++i) {
    if (xAtomicLoad(&s->shards[i].active, xAtomicAcquire) >= ACTIVE_UNIT) return &s->shards[i];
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
#if X_TRACING
  xTraceRelease(task->trace);
#endif
  if (task->reclaim) {
    task->reclaim(task);
    return;
  }
  /* Recycle raw storage on the releasing thread. A late wake handle
   * need not keep its original worker or scheduler alive. */
  if (attached && attached->spare_count < RUNNABLE_CACHE)
    attached->spare[attached->spare_count++] = task;
  else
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
  if (s->closed || xAtomicLoad(&s->stopping, xAtomicRelaxed)) {
    xMutexUnlock(&s->lock);
    free(w);
    return xErrno_InvalidState;
  }
  xSchedulerRetain(s);
  unsigned count = xAtomicAdd(&s->worker_count, 1, xAtomicRelaxed);
  w->shard_base  = (count - 1) * SHARDS_PER_WORKER % SCHEDULER_SHARDS;
  w->seed        = count;
  if (w->external) xAtomicAdd(&s->waiters, WAITER_UNIT, xAtomicSeqCst);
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

/* The loop owns the pinned queue even when there is no worker or the
 * worker detaches. Reload the worker across calls into user code. */
static bool pinned_ready(void *arg) {
  struct xEventLoop_ *loop = arg;
  return (!xAtomicLoad(&loop->pinned.closed, xAtomicAcquire) && !xMpscEmpty(&loop->pinned.head)) ||
         (loop->worker && xSchedulerReady(loop->worker));
}

static xPinnedTask *pop_pinned(struct xEventLoop_ *loop) {
  xMpsc *node = xMpscPop(&loop->pinned.head, &loop->pinned.tail);
  return node ? xContainerOf(node, xPinnedTask, link) : NULL;
}

static int pinned_run(void *arg, int budget) {
  struct xEventLoop_ *loop = arg;
  if (loop->pinned.owner != loop_thread_id()) return 0;
  int count = 0;
  while (count < budget) {
    xSchedulerWorker w = loop->worker;
    if (xAtomicLoad(&loop->pinned.closed, xAtomicAcquire))
      return w ? count + hook_run(w, budget - count) : count;
    if (w && (loop->pinned.prefer_shared || xMpscEmpty(&loop->pinned.head))) {
      loop->pinned.turns         = 0;
      loop->pinned.prefer_shared = false;
      int used                   = xSchedulerRunOne(w, budget - count);
      if (used) {
        count += used;
        continue;
      }
    }
    xPinnedTask *task = pop_pinned(loop);
    if (!task) break;
    /* The node is detached before dispatch, including for nested runs. */
    if (!w) {
      task->dispatch(task, false);
    } else {
      ++loop->pinned.turns;
      loop->pinned.prefer_shared = true;
      xSchedulerRelay(w);
      /* A pinned callback can nest a shared poll and vice versa. Only
       * submissions by the pinned producer itself earn another turn. */
      unsigned previous           = loop->pinned.dispatch_depth;
      loop->pinned.dispatch_depth = w->active + 1;
      task->dispatch(task, false);
      loop->pinned.dispatch_depth = previous;
    }
    ++count;
  }
  return count;
}

static void pinned_destroy(void *arg) {
  struct xEventLoop_ *loop = arg;
  xAtomicStore(&loop->pinned.closed, 1, xAtomicRelease);
  /* Let the owner fence remote publishers and cancel suspended operations
   * before we release the queue's references to their wake nodes. */
  loop->pinned.destroy(loop->pinned.context);
  xPinnedTask *task;
  while ((task = pop_pinned(loop)))
    task->dispatch(task, true);
}

xErrno xSchedulerInstallPinned(xEventLoop handle, void *context, void (*destroy)(void *)) {
  struct xEventLoop_ *loop = handle;
  if (!loop || !context || !destroy) return xErrno_InvalidArg;
  if (handle != xEventLoopCurrent()) return xErrno_InvalidContext;
  if (loop_closing(loop)) return xErrno_InvalidState;
  xEventLoopScheduler *hook = &loop->scheduler;
  if (hook->context || hook->run || hook->ready || hook->destroy) return xErrno_Busy;
  loop->pinned.context = context;
  loop->pinned.destroy = destroy;
  loop->pinned.owner   = loop_thread_id();
  hook->context        = loop;
  hook->ready          = pinned_ready;
  hook->run            = pinned_run;
  hook->destroy        = pinned_destroy;
  return xErrno_Ok;
}

void *xSchedulerPinnedContext(xEventLoop handle, void (*destroy)(void *)) {
  struct xEventLoop_ *loop = handle;
  if (!loop || loop_closing(loop) || loop->pinned.destroy != destroy) return NULL;
  return loop->pinned.context;
}

xErrno xSchedulerPostPinned(xEventLoop handle, xPinnedTask *task) {
  struct xEventLoop_ *loop = handle;
  if (!loop || !task || !task->dispatch) return xErrno_InvalidArg;
  if (!loop->pinned.destroy || xAtomicLoad(&loop->pinned.closed, xAtomicAcquire) ||
      loop_closing(loop))
    return xErrno_InvalidState;
  mpsc_push_range(&loop->pinned.head, &loop->pinned.tail, &task->link, &task->link);
  if (loop->pinned.owner != loop_thread_id() || loop->scheduler.external_poll) xEventLoopWake(loop);
  return xErrno_Ok;
}

void xSchedulerClosePinned(xEventLoop handle) {
  struct xEventLoop_ *loop = handle;
  if (!loop || !loop->pinned.destroy) return;
  xAtomicStore(&loop->pinned.closed, 1, xAtomicRelease);
  xEventLoopWake(loop);
}

void scheduler_external_poll(xSchedulerWorker w) {
  xScheduler s = w->scheduler;
  xMutexLock(&s->lock);
  if (!w->external) {
    xAtomicAdd(&s->waiters, WAITER_UNIT, xAtomicSeqCst);
    w->external = true;
  }
  xMutexUnlock(&s->lock);
}

static bool has_work_locked(xScheduler s) {
  if (!xMpscEmpty(&s->head)) return true;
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

/* Local publication (or releasing a stolen batch) precedes the waiter load.
 * Registration precedes the final queue snapshot. With all four operations
 * in the same SC order, the publisher and the waiter cannot miss each other.
 * MSVC's plain load is acquire-only, so keep the interlocked path there. */
static bool may_have_waiters(xScheduler s) {
#if defined(_MSC_VER) && !defined(__clang__)
  (void)s;
  return true;
#else
  return xAtomicLoad(&s->waiters, xAtomicSeqCst) != 0;
#endif
}

/* Global publishers always use the RMW. A later waiter must see the MPSC
 * links. Clearing a notice also acquires the coalesced publications. */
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

static inline void spin_pause(void) {
#if defined(_MSC_VER)
  YieldProcessor();
#elif defined(__aarch64__)
  __asm__ volatile("yield");
#elif defined(__x86_64__)
  __builtin_ia32_pause();
#endif
}

/* Register before the final ready check. Poll/timeout queries never
 * register a sleeper. The lock protects selection and backend lifetime. */
bool scheduler_prepare_wait(xSchedulerWorker w, bool may_spin) {
  xScheduler s = w->scheduler;
  w->received  = false;
  bool recent  = recent_activity(w, may_spin);
  xMutexLock(&s->lock);
  xAtomicAdd(&s->waiters, WAITER_UNIT, xAtomicSeqCst);
  if (recent && !xAtomicLoad(&s->stopping, xAtomicRelaxed) && !s->spinner && !has_work_locked(s)) {
    s->spinner = w;
    xAtomicXchg(&w->signalled, 0, xAtomicRelaxed);
    xMutexUnlock(&s->lock);
    uint64_t start = xMonoNs();
    while (!xAtomicLoad(&w->signalled, xAtomicAcquire) &&
           !xAtomicLoad(&w->loop->wake_pending, xAtomicAcquire) && xMonoNs() - start < 2000) {
      spin_pause();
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

static void inject(xScheduler s, xRunnable task) {
  xAtomicAdd(&s->injected, 1, xAtomicRelaxed);
  xMpscPush(&s->head, &s->tail, &task->ready);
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
    if (!queue_push(&w->local, &w->handoff, 1)) inject(s, w->handoff);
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
    inject(s, task);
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
  xAtomicAdd(&s->injected, count, xAtomicRelaxed);
  mpsc_push_range(&s->head, &s->tail, &batch[0]->ready, &batch[count - 1]->ready);
}

static void enqueue(xRunnable task, xSchedulerWorker w) {
  xScheduler s = task->shard->scheduler;
  task_trace(task, xTraceKind_TaskEnqueue, 0);
  if (!w) {
    /* The last worker can finish and detach as soon as the MPSC link
     * becomes visible. Keep the scheduler through notification. */
    xSchedulerRetain(s);
    inject(s, task);
    notify_waiter(s, true);
    xSchedulerRelease(s);
    return;
  }
  if (queue_push(&w->local, &task, 1)) {
    if (w->external) xEventLoopWake(w->loop);
    if (!may_have_waiters(s)) return;
  } else {
    xRunnable batch[QUEUE_CAPACITY / 2 + 1];
    unsigned  moved = queue_transfer(&w->local, batch, SpillNewest);
    batch[moved]    = task;
    publish_batch(s, batch, moved + 1);
  }
  notify_waiter(s, true);
}

static void link_task(xRunnable task) {
  xListAddTail(&task->shard->live, &task->live);
  task->linked = true;
}

static bool admit_task(xRunnable task) {
  struct xSchedulerShard_ *shard  = task->shard;
  unsigned                active = xAtomicLoad(&shard->active, xAtomicRelaxed);
#if X_TRACING
  /* A traced task must be reachable for a cancellation event even before
   * its first poll. */
  if (task->trace.sink) active = 0;
#endif
  if (active && !(active & SHARD_CLOSED) &&
      xAtomicCasStrong(&shard->active, &active, active + ACTIVE_UNIT, xAtomicRelaxed))
    return true;

  xMutexLock(&shard->lock);
  bool accepted = shard->scheduler->accepting;
  if (accepted) {
    xAtomicAdd(&shard->active, ACTIVE_UNIT, xAtomicRelaxed);
#if X_TRACING
    if (task->trace.sink) {
      if (!task->trace.task_id || task->trace.task_id == tl_active_task_id)
        task->trace.task_id = xTraceNextId();
      link_task(task);
      task_trace(task, xTraceKind_TaskSubmit, 0);
    }
#endif
  }
  xMutexUnlock(&shard->lock);
  return accepted;
}

static void refill_cache(xSchedulerWorker w) {
  unsigned count = xAtomicLoad(&w->returned, xAtomicAcquire);
  if (!count || count == REFILL_BUSY) return;
  for (unsigned i = 0; i < count; ++i)
    w->spare[i] = w->refill[i];
  w->spare_count = count;
  xAtomicStore(&w->returned, 0, xAtomicRelease);
}

static xErrno submit(xScheduler s, xRunnable task, xPollFunc poll, xFinishFunc finish, void *body,
                     xRunnableReclaimFunc reclaim, xRunnable *out) {
  task->linked  = false;
  task->refs    = 2;
  task->phase   = Scheduled;
  task->poll    = poll;
  task->finish  = finish;
  task->body    = body;
  task->reclaim = reclaim;
  /* A stolen batch usually completes together. Move the producer to
   * the next shard before peers start retiring that batch. */
  xSchedulerWorker w     = local_worker(s);
  unsigned         index = w && w->active
                             ? w->shard_base + (w->submitted++ / STEAL_BATCH) % SHARDS_PER_WORKER
                             : tl_shard++ % SCHEDULER_SHARDS;
  task->shard            = &s->shards[index];
#if X_TRACING
  xTraceContext trace = xTraceCurrent();
  if (trace.sink) xTraceRetain(trace);
  task->trace = trace;
#endif
  if (!admit_task(task)) {
#if X_TRACING
    xTraceRelease(task->trace);
#endif
    return xErrno_InvalidState;
  }
  if (out) *out = task;
  /* A pinned producer can feed waiting peers before it claims its own
   * children. Only a successful submission earns another pinned turn. */
  if (w && w->loop->pinned.dispatch_depth == w->active + 1 && w->loop->pinned.turns < 8 &&
      scheduler_has_peers(w))
    w->loop->pinned.prefer_shared = false;
  if (w && w->active && !xAtomicLoad(&w->producing, xAtomicRelaxed))
    xAtomicStore(&w->producing, 1, xAtomicRelaxed);
  /* Keep a shared producer's children stealable while a notified peer
   * wakes. A pinned callback can give independent children to sleepers. */
  if (!w || w->active || !xAtomicLoad(&s->waiters, xAtomicAcquire)) {
    enqueue(task, w);
    return xErrno_Ok;
  }
  xMutexLock(&s->lock);
  /* A worker can reclaim a new child before a sleeping peer even returns
   * from poll. Give each actual sleeper at most one first turn. Removing
   * it under the wait lock pairs this publication with scheduler_end_wait.
   * Until then the task still counts towards drain and last detach. */
  if (!xListEmpty(&s->sleepers)) {
    task_trace(task, xTraceKind_TaskEnqueue, 0);
    xSchedulerWorker idle = pop_sleeper(s);
    idle->handoff         = task;
    if (!s->notified) set_notice(s, idle);
    xEventLoopWake(idle->loop);
    xMutexUnlock(&s->lock);
    return xErrno_Ok;
  }
  xMutexUnlock(&s->lock);
  enqueue(task, w);
  return xErrno_Ok;
}

xErrno xSchedulerSubmit(xScheduler s, xPollFunc poll, xFinishFunc finish, void *body,
                        xRunnable *out) {
  if (!s || !poll || !finish || !out) return xErrno_InvalidArg;
  if (attached && !attached->spare_count) refill_cache(attached);
  xRunnable task = attached && attached->spare_count ? attached->spare[--attached->spare_count]
                                                     : malloc(sizeof(*task));
  if (!task) return xErrno_NoMemory;
  xErrno rc = submit(s, task, poll, finish, body, NULL, out);
  if (rc != xErrno_Ok) free(task);
  return rc;
}

xErrno xSchedulerSubmitInPlace(xScheduler s, xRunnableStorage *storage, xPollFunc poll,
                               xFinishFunc finish, void *body, xRunnableReclaimFunc reclaim) {
  if (!s || !storage || !poll || !finish || !reclaim) return xErrno_InvalidArg;
  return submit(s, storage, poll, finish, body, reclaim, NULL);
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

static void reschedule(xRunnable task, bool aborting) {
  if (!task || !signal_task(task, aborting)) return;
  /* Taking Idle guarantees an active task until publication. Closed
   * handles never dereference their old shard. */
  enqueue(task, local_worker(task->shard->scheduler));
}

void xRunnableWake(xRunnable task) {
  reschedule(task, false);
}

void xRunnableAbort(xRunnable task) {
  reschedule(task, true);
}

/* The scheduler and all shard locks are held. Seal the CAS path as well
 * as locked admission. The abort flag is independent of graceful close. */
static void close_admission_locked(xScheduler s) {
  if (!s->accepting) return;
  s->accepting = false;
  for (unsigned i = 0; i < SCHEDULER_SHARDS; ++i)
    xAtomicOr(&s->shards[i].active, SHARD_CLOSED, xAtomicRelaxed);
}

/* Watch one nonempty shard at a time. Its last finish wakes blocking
 * drains and advances the asynchronous drain to the next live shard. */
static bool drained_locked(xScheduler s) {
  struct xSchedulerShard_ *nonempty = first_nonempty_shard_locked(s);
  if (nonempty) nonempty->notify_on_empty = true;
  return !nonempty;
}

xErrno xSchedulerClose(xScheduler s, void (*drained)(void *), void *arg) {
  if (!s || !drained) return xErrno_InvalidArg;
  xMutexLock(&s->lock);
  if (s->closed) {
    xMutexUnlock(&s->lock);
    return xErrno_Busy;
  }
  s->closed = true;
  lock_all_shards(s);
  close_admission_locked(s);
  bool empty = drained_locked(s);
  if (!empty) {
    s->on_drained = drained;
    s->drain_arg  = arg;
  }
  unlock_all_shards(s);
  xMutexUnlock(&s->lock);
  if (empty) drained(arg);
  return xErrno_Ok;
}

void xSchedulerStop(xScheduler s) {
  if (!s) return;
  xMutexLock(&s->lock);
  if (!xAtomicLoad(&s->stopping, xAtomicRelaxed)) {
    lock_all_shards(s);
    close_admission_locked(s);
    xAtomicStore(&s->stopping, 1, xAtomicRelease);
    for (unsigned i = 0; i < SCHEDULER_SHARDS; ++i) {
      xList *link;
      xListForEach(link, &s->shards[i].live) {
        xRunnable task = xContainerOf(link, struct xRunnable_, live);
        if (signal_task(task, true)) {
          task_trace(task, xTraceKind_TaskEnqueue, 0);
          inject(s, task);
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
    bool empty = drained_locked(s);
    unlock_all_shards(s);
    if (empty) break;
    xCondWait(&s->drained, &s->lock);
  }
  xMutexUnlock(&s->lock);
  return xErrno_Ok;
}

bool xSchedulerReady(xSchedulerWorker w) {
  if (!owns_worker(w)) return false;
  xScheduler s = w->scheduler;
  if (queue_count(queue_snapshot(&w->local)) || !xMpscEmpty(&s->head)) return true;
  if (!scheduler_has_peers(w)) return false;
  xMutexLock(&s->lock);
  bool ready = has_work_locked(s);
  xMutexUnlock(&s->lock);
  return ready;
}

bool scheduler_has_peers(xSchedulerWorker w) {
  return xAtomicLoad(&w->scheduler->worker_count, xAtomicRelaxed) > 1;
}

/* Amortize the consumer lock under load. A peer can steal the second
 * item before the first poll returns. Leave single-worker FIFO order and
 * alternation with existing local work intact. */
static xRunnable take_global(xSchedulerWorker w) {
  xScheduler s     = w->scheduler;
  const bool batch = xAtomicLoad(&s->injected, xAtomicRelaxed) >= STEAL_BATCH &&
                     scheduler_has_peers(w) && !queue_count(queue_snapshot(&w->local));
  xMutexLock(&s->consumer);
  xMpsc *first = xMpscPop(&s->head, &s->tail);
  xMpsc *extra = first && batch ? xMpscPop(&s->head, &s->tail) : NULL;
  xMutexUnlock(&s->consumer);
  if (!first) return NULL;
  unsigned taken = 1;
  if (extra) {
    xRunnable next = xContainerOf(extra, struct xRunnable_, ready);
    if (queue_push(&w->local, &next, 1))
      ++taken;
    else
      xMpscPush(&s->head, &s->tail, extra);
  }
  xAtomicSub(&s->injected, taken, xAtomicRelaxed);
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

enum {
  SHORT_TASK_NS   = 640,
  STEAL_SAMPLE_NS = 2000,
  STEAL_BACKLOG   = 40
};

/* After a fast batch, taking a single child per transfer can cost more
 * than its poll. Give an active producer up to two short intervals to
 * fill a batch. No queue slots or locks are held while sampling. */
static void coalesce_steal(xSchedulerWorker w, xSchedulerWorker peer) {
  if (!w->batch_until || w->external || !xListEmpty(&w->loop->ready_timers)) return;
  uint64_t start = xMonoNs();
  if (start >= w->batch_until) return;
  unsigned before = queue_snapshot(&peer->local);
  if (!queue_count(before) || queue_count(before) >= STEAL_BACKLOG) return;

  while (xMonoNs() - start < STEAL_SAMPLE_NS)
    spin_pause();
  unsigned after = queue_snapshot(&peer->local);
  unsigned count = queue_count(after);
  if (before == after || !count || count >= STEAL_BACKLOG || (after & QUEUE_TRANSFERRING)) return;
  /* If another worker started draining a backlog, take our share now.
   * For just a few entries, let that worker finish the turn locally. */
  if (((before ^ after) & QUEUE_MASK) && count > STEAL_BATCH / 4) return;
  while (xMonoNs() - start < 2 * STEAL_SAMPLE_NS)
    spin_pause();
}

/* Send spare blocks back to the producer when taking another batch of its
 * children. Neither side waits for the other to complete a transfer. */
static void return_spares(xSchedulerWorker w, xSchedulerWorker peer) {
  if (w->spare_count < STEAL_BATCH / 2 || xAtomicLoad(&peer->returned, xAtomicRelaxed)) return;
  unsigned empty = 0;
  if (!xAtomicCasStrong(&peer->returned, &empty, REFILL_BUSY, xAtomicAcquire)) return;
  unsigned count = w->spare_count < STEAL_BATCH ? w->spare_count : STEAL_BATCH;
  w->spare_count -= count;
  for (unsigned i = 0; i < count; ++i)
    peer->refill[i] = w->spare[w->spare_count + i];
  xAtomicStore(&peer->returned, count, xAtomicRelease);
}

static xRunnable steal(xSchedulerWorker w) {
  xScheduler s = w->scheduler;
  xMutexLock(&s->lock);
  xSchedulerWorker peer = choose_peer_locked(w);
  xMutexUnlock(&s->lock);
  if (!peer) return NULL;

  bool producing = xAtomicLoad(&peer->producing, xAtomicRelaxed) != 0;
  if (producing) coalesce_steal(w, peer);
  xRunnable batch[STEAL_BATCH];
  unsigned  count = queue_transfer(&peer->local, batch, producing ? StealFromProducer : Steal);
  if (producing && count) return_spares(w, peer);
  worker_release(peer);
  if (!count) return NULL;
  w->batch_until = xMonoNs() + count * SHORT_TASK_NS;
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
  xScheduler s    = w->scheduler;
  xRunnable  task = w->prefer_global ? NULL : queue_pop(&w->local);
  if (!task && !xMpscEmpty(&s->head)) {
    task = take_global(w);
    if (task) {
      w->prefer_global = false;
      notify_waiter(s, false);
      return task;
    }
  }
  if (!task && w->prefer_global) task = queue_pop(&w->local);
  if (task) {
    w->prefer_global = true;
    if (may_have_waiters(s)) notify_waiter(s, false);
    return task;
  }
  if (!scheduler_has_peers(w)) return NULL;
  task = steal(w);
  if (task) {
    w->prefer_global = true;
    notify_waiter(s, false);
  }
  return task;
}

static void notify_drains(xScheduler s) {
  void (*callback)(void *) = NULL;
  void *arg                = NULL;
  xMutexLock(&s->lock);
  if (s->on_drained) {
    lock_all_shards(s);
    if (drained_locked(s)) {
      callback      = s->on_drained;
      arg           = s->drain_arg;
      s->on_drained = NULL;
    }
    unlock_all_shards(s);
  }
  xCondBroadcast(&s->drained);
  xMutexUnlock(&s->lock);
  if (callback) callback(arg);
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
  struct xSchedulerShard_ *shard = task->shard;
  if (task->linked) {
    xMutexLock(&shard->lock);
    xListDel(&task->live);
    xMutexUnlock(&shard->lock);
  }
  if (xAtomicSub(&shard->active, ACTIVE_UNIT, xAtomicAcqRel) < ACTIVE_UNIT) {
    xMutexLock(&shard->lock);
    bool notify            = shard->notify_on_empty;
    shard->notify_on_empty = false;
    xMutexUnlock(&shard->lock);
    if (notify) notify_drains(s);
  }
  xRunnableRelease(task);
}

static int run_task(xSchedulerWorker w, xRunnable task, int budget) {
  int phase = Scheduled;
  if (!xAtomicCasStrong(&task->phase, &phase, Running, xAtomicAcqRel) ||
      (!task->linked && xAtomicLoad(&w->scheduler->stopping, xAtomicAcquire))) {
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
    task->repoll = used > 1;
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

    /* A queued first poll observes stopping above. Before it can suspend,
     * either join the abort list or observe Stop under the same lock. */
    if (!task->linked) {
      struct xSchedulerShard_ *shard = task->shard;
      xMutexLock(&shard->lock);
      bool stopped = xAtomicLoad(&w->scheduler->stopping, xAtomicRelaxed);
      if (!stopped) link_task(task);
      xMutexUnlock(&shard->lock);
      if (stopped) {
        finish_task(task, true);
        return used;
      }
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
  if (!w->active && xAtomicLoad(&w->producing, xAtomicRelaxed))
    xAtomicStore(&w->producing, 0, xAtomicRelaxed);
  return used;
}
