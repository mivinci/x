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
#include <x/base/trace_private.h>
#if X_SIMULATION
#include <x/base/memory.h>
#include <x/sim/simulation_private.h>
#endif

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
#if X_SIMULATION
  /* The controller can wake or abort a task without entering a worker.
   * A signal racing finish must never chase the task's retired shard. */
  if (!task->trace.sink) return;
  if (task->sim_clock) {
    xTestClock previous = xSimSwapClock(task->sim_clock);
    xTraceRecordAt(task->trace, kind, task->trace.task_id, value);
    xSimSwapClock(previous);
    return;
  }
#endif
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
  SHARD_GATED = 1,
  ACTIVE_UNIT = 2
};

/* Active counts queued tasks and callbacks in progress, with the low bit
 * routing admission and the last finish through the lock during a drain
 * or lifecycle change. In steady state even an empty shard uses the CAS. */
struct xSchedulerShard_ {
  xScheduler scheduler;
  unsigned   active;
  bool       notify_on_empty;
  xMutex     lock;
  xList      live;
};

/* All waiters contribute WAITER_UNIT, including external pollers. Up to
 * three of the waiters can also be looking for work in user space. Keep
 * both counts and the two notification routes in one atomic snapshot. */
enum {
  NOTICE_PENDING = 1,
  SPIN_PENDING   = 2,
  ANY_PENDING    = NOTICE_PENDING | SPIN_PENDING,
  SPIN_UNIT      = 4,
  MAX_SPINNERS   = 3,
  SPIN_MASK      = MAX_SPINNERS * SPIN_UNIT,
  WAITER_UNIT    = 16,
  SPIN_SLICE_NS  = 2000,
  RECENT_NS      = 16000
};

struct xScheduler_ {
#if X_SIMULATION
  xTestClock sim_clock;
  unsigned   next_shard;
#endif
  int      refs;
  unsigned injected;     /* batch hint for the global FIFO only */
  unsigned waiters;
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
#if X_TRACING
  uint64_t trace_thread_id;
#endif
  xSchedulerWorker    previous;
  xRunnable           handoff; /* protected by scheduler->lock until the backend returns */
  bool                sleeping;
  bool                external;
  unsigned            producing; /* shallowest submitting depth, nonzero is a steal hint */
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

static bool current_worker(xSchedulerWorker worker, uintptr_t caller) {
  return worker && worker->owner == caller && worker->loop == xEventLoopCurrent();
}

static bool owns_worker(xSchedulerWorker worker) {
  return current_worker(worker, loop_thread_id());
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
  /* Freeze new admissions before checking the counts. A racing CAS
   * either contributes to the snapshot or must wait for the lock. */
  for (unsigned i = 0; i < SCHEDULER_SHARDS; ++i) {
    xMutexLock(&s->shards[i].lock);
    xAtomicOr(&s->shards[i].active, SHARD_GATED, xAtomicRelaxed);
  }
}

static void unlock_all_shards(xScheduler s) {
  for (unsigned i = SCHEDULER_SHARDS; i-- > 0;) {
    struct xSchedulerShard_ *shard = &s->shards[i];
    /* A watched shard must rendezvous with the last finish even after
     * a blocking drain releases the locks to wait for progress. */
    if (s->accepting && !shard->notify_on_empty)
      xAtomicAnd(&shard->active, ~(unsigned)SHARD_GATED, xAtomicRelaxed);
    xMutexUnlock(&shard->lock);
  }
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
    s->shards[i].active    = SHARD_GATED;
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
#if X_SIMULATION
  if (s->sim_clock) xRelease(s->sim_clock);
#endif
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
#if X_SIMULATION
  if (task->sim_clock && task->trace.sink) xRelease(task->sim_clock);
#endif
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
#if X_TRACING
  w->trace_thread_id = xTraceThreadId();
#endif

  xMutexLock(&s->lock);
  if (s->closed || xAtomicLoad(&s->stopping, xAtomicRelaxed)) {
    xMutexUnlock(&s->lock);
    free(w);
    return xErrno_InvalidState;
  }
#if X_SIMULATION
  /* A worker can steal only from peers in the same clock domain. Publish
   * that domain once, before opening admission on the first worker. */
  xTestClock clock = loop->simulation ? loop->test_clock : NULL;
  if (s->sim_clock != clock) {
    if (s->sim_clock || !xListEmpty(&s->workers)) {
      xMutexUnlock(&s->lock);
      free(w);
      return xErrno_InvalidContext;
    }
    xRetain(clock);
    xAtomicStore(&s->sim_clock, clock, xAtomicRelease);
  }
#endif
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

static int run_one(xSchedulerWorker w, int budget);

static int hook_run(void *arg, int budget) {
  uintptr_t caller = loop_thread_id();
  int       count  = 0;
  while (count < budget && current_worker(arg, caller)) {
    int used = run_one(arg, budget - count);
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
  return (!xAtomicLoad(&loop->pinned.closed, xAtomicAcquire) && !mpsc_empty(&loop->pinned.head)) ||
         (loop->worker && xSchedulerReady(loop->worker));
}

#if X_SIMULATION
/* Two ready workers can represent different legal choices when a shared
 * child is replaced by a pinned one. Include queue state in the replay
 * fingerprint before either entry can reach user code. */
uint64_t sim_task_state(struct xEventLoop_ *loop) {
  uint64_t hash           = xAtomicLoad(&loop->pinned_sequence, xAtomicRelaxed);
  hash                    = sim_mix(hash, !mpsc_empty(&loop->pinned.head));
  xSchedulerWorker worker = loop->worker;
  if (!worker) return hash;
  hash = sim_mix(hash, xAtomicLoad(&worker->scheduler->injected, xAtomicRelaxed));
  hash = sim_mix(hash, queue_count(queue_snapshot(&worker->local)));
  return sim_mix(hash, loop->pinned.prefer_shared);
}

size_t sim_shared_tasks(xSchedulerWorker worker) {
  if (!worker) return 0;
  xScheduler scheduler = worker->scheduler;
  /* Only the first attached worker accounts for a shared scheduler.
   * The controller never attaches or detaches while reading the counts. */
  if (scheduler->workers.next != &worker->link) return 0;
  size_t total = 0;
  for (unsigned i = 0; i < SCHEDULER_SHARDS; ++i)
    total += xAtomicLoad(&scheduler->shards[i].active, xAtomicRelaxed) / ACTIVE_UNIT;
  return total;
}
#endif

static xPinnedTask *pop_pinned(struct xEventLoop_ *loop) {
  xMpsc *node = xMpscPop(&loop->pinned.head, &loop->pinned.tail);
  return node ? xContainerOf(node, xPinnedTask, link) : NULL;
}

static int pinned_run(void *arg, int budget) {
  struct xEventLoop_ *loop = arg;
  uintptr_t           caller = loop_thread_id();
  if (loop->pinned.owner != caller) return 0;
  int count = 0;
  while (count < budget) {
    xSchedulerWorker w = loop->worker;
    if (xAtomicLoad(&loop->pinned.closed, xAtomicAcquire))
      return w ? count + hook_run(w, budget - count) : count;
    if (w && (loop->pinned.prefer_shared || mpsc_empty(&loop->pinned.head))) {
      loop->pinned.turns         = 0;
      loop->pinned.prefer_shared = false;
      /* The thread is fixed for this batch. User callbacks can still
       * change the bound loop or replace its worker between turns. */
      int used = current_worker(w, caller) ? run_one(w, budget - count) : 0;
#if X_SIMULATION
      if (loop->simulation && xSimStatus(loop->simulation)) return count + used;
#endif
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

xErrno xSchedulerRunPinned(xEventLoop handle) {
  struct xEventLoop_ *loop = handle;
  if (!loop) return xErrno_InvalidArg;
  if (handle != xEventLoopCurrent()) return xErrno_InvalidContext;
  if (loop_closing(loop) || loop->scheduler.run != pinned_run) return xErrno_InvalidState;
  if (loop->pinned.owner != loop_thread_id()) return xErrno_InvalidContext;
#if X_SIMULATION
  if (loop->simulation) return xErrno_InvalidContext;
#endif
  if (loop->run_depth) return xErrno_Busy;
  loop->pinned.driving = true;
  while (!xAtomicLoad(&loop->pinned.closed, xAtomicAcquire)) {
    bool ready = loop->worker && xSchedulerReady(loop->worker);
    xEventLoopRun(handle, ready ? X_RUN_NOWAIT : X_RUN_WAIT);
  }
  loop->pinned.driving = false;
  /* Close can race with a wake for the last shared item. */
  if (loop->worker) xSchedulerRelay(loop->worker);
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
#if X_SIMULATION
  if (loop->simulation) xAtomicAdd(&loop->pinned_sequence, 1, xAtomicRelaxed);
#endif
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

static bool has_local_work_locked(xScheduler s) {
  xList *link;
  xListForEach(link, &s->workers) {
    xSchedulerWorker w = xContainerOf(link, struct xSchedulerWorker_, link);
    if (queue_stealable(&w->local)) return true;
  }
  return false;
}

static bool has_work_locked(xScheduler s) {
  return !mpsc_empty(&s->head) || has_local_work_locked(s);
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

/* Only a backend wake needs a specific recipient. Concurrent publishers
 * inspect the notice bits without dereferencing a sleeping worker. */
static void set_notice(xScheduler s, xSchedulerWorker w) {
  s->notified = w;
  xAtomicOr(&s->waiters, NOTICE_PENDING, xAtomicAcqRel);
}

static void clear_notice(xScheduler s) {
  s->notified = NULL;
  xAtomicAnd(&s->waiters, ~(unsigned)NOTICE_PENDING, xAtomicSeqCst);
}

static void notify_locked(xScheduler s, bool published) {
  unsigned waiters = xAtomicLoad(&s->waiters, xAtomicRelaxed);
  if (!waiters || (waiters & ANY_PENDING)) return;
  if (!published && !has_work_locked(s)) return;
  if (waiters & SPIN_MASK) {
    xAtomicOr(&s->waiters, SPIN_PENDING, xAtomicAcqRel);
    return;
  }
  if (xListEmpty(&s->sleepers)) {
    /* The last internal sleeper may have claimed just one item. External
     * pollers also need the relay before that task enters user code. */
    xList *link;
    xListForEach(link, &s->workers) {
      xSchedulerWorker w = xContainerOf(link, struct xSchedulerWorker_, link);
      if (w->external) xEventLoopWake(w->loop);
    }
    return;
  }
  xSchedulerWorker w = pop_sleeper(s);
  set_notice(s, w);
  xEventLoopWake(w->loop);
}

/* Local publication precedes this load. A waiter registers or clears its
 * notice before rechecking the queues. The SC order prevents both sides
 * from missing each other, even when a pending notice covers many pushes.
 * MSVC's plain load is acquire-only, so keep the interlocked path there. */
static bool needs_notice(xScheduler s) {
#if defined(_MSC_VER) && !defined(__clang__)
  (void)s;
  return true;
#else
  unsigned waiters = xAtomicLoad(&s->waiters, xAtomicSeqCst);
  return waiters && !(waiters & ANY_PENDING);
#endif
}

/* Global publishers always use the RMW. A later waiter must see the MPSC
 * links. Clearing a notice also acquires the coalesced publications. */
static void notify_waiter(xScheduler s, bool published) {
  unsigned waiters = xAtomicFetchAdd(&s->waiters, 0, xAtomicAcqRel);
  if (!waiters || (waiters & ANY_PENDING)) return;
  /* The CAS must still see a spinner. If the last one just left, select
   * a sleeper under the lock instead. Relays first check for more work. */
  if (published && (waiters & SPIN_MASK) &&
      xAtomicCasStrong(&s->waiters, &waiters, waiters | SPIN_PENDING, xAtomicAcqRel))
    return;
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

static unsigned spin_budget(xSchedulerWorker w, bool may_spin) {
  bool sample = w->polled && may_spin && !xAtomicLoad(&w->loop->wake_pending, xAtomicAcquire);
  w->polled   = false;
  if (!sample) return 0;
  /* A burst can end on several peers before the producer refills its
   * queue. Account for the relay depth, with a fixed upper bound. A loop
   * with I/O keeps the short wait regardless of the pool size. */
  unsigned workers = xAtomicLoad(&w->scheduler->worker_count, xAtomicRelaxed);
  unsigned peers   = workers > 2 && !loop_has_io(w->loop) ? workers - 1 : 1;
  if (peers > MAX_SPINNERS) peers = MAX_SPINNERS;
  uint64_t now    = xMonoNs();
  uint64_t gap    = now - w->last_sample;
  bool     recent = w->has_sample && gap <= peers * RECENT_NS;
  w->last_sample  = now;
  w->has_sample   = true;
  /* After a longer gap, limit the CPU spent waiting for a refill. */
  if (gap > 2 * RECENT_NS && peers > 2) peers = 2;
  return recent ? peers * SPIN_SLICE_NS : 0;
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
  w->loop->fast_batches = 0;
  w->loop->slow_batches = 0;
  unsigned budget       = spin_budget(w, may_spin);
  xMutexLock(&s->lock);
  unsigned waiters = xAtomicAdd(&s->waiters, WAITER_UNIT, xAtomicSeqCst);
  if (budget && (waiters & SPIN_MASK) != SPIN_MASK && !xAtomicLoad(&s->stopping, xAtomicRelaxed) &&
      !has_work_locked(s)) {
    xAtomicAdd(&s->waiters, SPIN_UNIT, xAtomicAcqRel);
    xMutexUnlock(&s->lock);
    X_TRACE_DETAIL(xTraceKind_WorkerSpinBegin, w->trace_thread_id, budget);
    uint64_t start = xMonoNs();
    while (!(xAtomicLoad(&s->waiters, xAtomicAcquire) & SPIN_PENDING) &&
           !xAtomicLoad(&w->loop->wake_pending, xAtomicAcquire) && xMonoNs() - start < budget)
      spin_pause();
    X_TRACE_DETAIL(xTraceKind_WorkerSpinEnd, w->trace_thread_id, 0);
    xMutexLock(&s->lock);
    /* The first returning spinner owns the relay. Retire its slot before
     * clearing the bit so a racing publisher always has a recipient. */
    if (xAtomicFetchSub(&s->waiters, SPIN_UNIT, xAtomicAcqRel) & SPIN_PENDING) {
      xAtomicAnd(&s->waiters, ~(unsigned)SPIN_PENDING, xAtomicSeqCst);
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
    /* A single-step caller may pause before its next claim. Relay even
     * if another worker is already busy with the first child. */
    notify_locked(s, false);
  }
  xMutexUnlock(&s->lock);
#if X_TRACING
  if (wait) X_TRACE_DETAIL(xTraceKind_WorkerPark, w->trace_thread_id, 0);
#endif
  return wait;
}

static void inject(xScheduler s, xRunnable task) {
  xAtomicAdd(&s->injected, 1, xAtomicRelaxed);
  xMpscPush(&s->head, &s->tail, &task->ready);
}

/* Split a burst of external submissions before waking the next sleeper.
 * Never wait for a consumer or an unfinished MPSC link under s->lock.
 * The caller publishes the first item locally, still visible to thieves
 * even if this worker returns to its caller without taking a turn. */
static xRunnable prefetch_injected(xScheduler s) {
  if (xAtomicLoad(&s->injected, xAtomicRelaxed) < 2 || xListEmpty(&s->sleepers) ||
      xMutexTryLock(&s->consumer) != 0)
    return NULL;
  xMpsc *head = xAtomicLoad(&s->head, xAtomicAcquire);
  xMpsc *task =
    head && xAtomicLoad(&head->next, xAtomicAcquire) ? xMpscPop(&s->head, &s->tail) : NULL;
  xMutexUnlock(&s->consumer);
  if (!task) return NULL;
  xAtomicSub(&s->injected, 1, xAtomicRelaxed);
  return xContainerOf(task, struct xRunnable_, ready);
}

void scheduler_end_wait(xSchedulerWorker w) {
  xScheduler s = w->scheduler;
  xMutexLock(&s->lock);
  w->received = s->notified == w;
  if (w->received) clear_notice(s);
  remove_sleeper(w);
  xAtomicSub(&s->waiters, WAITER_UNIT, xAtomicAcqRel);
  /* Split an external burst before waking a peer. Otherwise both workers
   * can race for the same consumer lock on their first turn. */
  if (w->received && !w->handoff && queue_idle(&w->local)) {
    w->handoff = prefetch_injected(s);
    if (w->handoff) w->prefer_global = false;
  }
  if (w->handoff) {
    /* Publish before dispatching any other event. The owner can now run
     * the task, or relay it to a thief if a callback occupies this loop. */
    if (!queue_push(&w->local, &w->handoff, 1)) inject(s, w->handoff);
    w->handoff  = NULL;
    w->received = true;
  }
  /* A dedicated worker is about to claim a lone injected task. It
   * relays before any other callback and on exit. A standalone or nested
   * wait can pause indefinitely, so always pass its notice on here. */
  bool driving = w->loop->pinned.driving && w->loop->run_depth == 1;
  if (w->received &&
      (!driving || xAtomicLoad(&s->injected, xAtomicRelaxed) != 1 || has_local_work_locked(s)))
    notify_locked(s, false);
  xMutexUnlock(&s->lock);
  X_TRACE_DETAIL(xTraceKind_WorkerUnpark, w->trace_thread_id, w->received);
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
  notify_locked(s, !mpsc_empty(&s->head));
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

/* Keep the spill buffer off the common local submission path. */
static void enqueue_global(xScheduler s, xRunnable task, xSchedulerWorker w) {
  if (!w) {
    /* The last worker can finish and detach as soon as the MPSC link
     * becomes visible. Keep the scheduler through notification. */
    xSchedulerRetain(s);
    inject(s, task);
    notify_waiter(s, true);
    xSchedulerRelease(s);
    return;
  }
  xRunnable batch[QUEUE_CAPACITY / 2 + 1];
  unsigned  moved = queue_transfer(&w->local, batch, SpillNewest);
  batch[moved]    = task;
  publish_batch(s, batch, moved + 1);
  notify_waiter(s, true);
}

static void enqueue(xScheduler s, xRunnable task, xSchedulerWorker w) {
  task_trace(task, xTraceKind_TaskEnqueue, 0);
  if (w && queue_push(&w->local, &task, 1)) {
    X_TRACE_DETAIL(xTraceKind_WorkerQueue, w->trace_thread_id,
                   queue_count(queue_snapshot(&w->local)));
    if (w->external) xEventLoopWake(w->loop);
    if (needs_notice(s)) notify_waiter(s, true);
    return;
  }
  enqueue_global(s, task, w);
}

static void link_task(xRunnable task) {
  xListAddTail(&task->shard->live, &task->live);
  task->linked = true;
}

static bool admit_task(xRunnable task, const xTraceContext *child) {
  struct xSchedulerShard_ *shard  = task->shard;
  unsigned                active = xAtomicLoad(&shard->active, xAtomicRelaxed);
  bool                     track  = false;
#if X_TRACING
  /* A traced task must be reachable for a cancellation event even before
   * its first poll. */
  task->trace = child ? *child : xTraceCurrent();
  if (task->trace.sink) {
    xTraceRetain(task->trace);
    track = true;
  }
#else
  (void)child;
#endif
#if X_SIMULATION
  /* Stop walks the live list in order. Recording must not change whether
   * a simulated task joins it at admission or at its first suspension. */
  if (task->sim_clock) track = true;
#endif
  if (!track && !(active & SHARD_GATED) &&
      xAtomicCasStrong(&shard->active, &active, active + ACTIVE_UNIT, xAtomicRelaxed))
    return true;

  xMutexLock(&shard->lock);
  bool accepted = shard->scheduler->accepting;
  if (accepted) {
    xAtomicAdd(&shard->active, ACTIVE_UNIT, xAtomicRelaxed);
    if (track) link_task(task);
#if X_TRACING
    if (task->trace.sink) {
#if X_SIMULATION
      if (task->sim_clock) xRetain(task->sim_clock);
#endif
      if (!task->trace.task_id || task->trace.task_id == tl_active_task_id)
        task->trace.task_id = xTraceNextId();
      task_trace(task, xTraceKind_TaskSubmit, child ? xTraceCurrent().task_id : tl_active_task_id);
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
                     xRunnableReclaimFunc reclaim, xRunnable *out, const xTraceContext *child) {
  task->linked      = false;
  task->short_polls = 0;
  task->refs        = 2;
  task->phase       = Scheduled;
  task->poll        = poll;
  task->finish      = finish;
  task->body        = body;
  task->reclaim     = reclaim;
#if X_SIMULATION
  task->sim_clock  = xAtomicLoad(&s->sim_clock, xAtomicAcquire);
  task->first_poll = 0;
#endif
  /* A stolen batch usually completes together. Move the producer to
   * the next shard before peers start retiring that batch. */
  xSchedulerWorker w = local_worker(s);
  unsigned         index;
  if (w && w->active) index = w->shard_base + (w->submitted++ / STEAL_BATCH) % SHARDS_PER_WORKER;
#if X_SIMULATION
  else if (task->sim_clock)
    /* Stop traverses shards by index. A previous world on this thread
     * must not affect the order in which this world's tasks are aborted. */
    index = xAtomicFetchAdd(&s->next_shard, 1, xAtomicRelaxed) % SCHEDULER_SHARDS;
#endif
  else
    index = tl_shard++ % SCHEDULER_SHARDS;
  task->shard            = &s->shards[index];
  if (!admit_task(task, child)) {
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
  if (w && w->active) {
    /* A nested loop, shared poll or pinned callback can also enqueue
     * children. Only give the outer poll credit for its own submissions. */
    unsigned depth =
      w->active + w->loop->run_depth + (w->loop->pinned.dispatch_depth == w->active + 1);
    unsigned previous = xAtomicLoad(&w->producing, xAtomicRelaxed);
    if (!previous || depth < previous) xAtomicStore(&w->producing, depth, xAtomicRelaxed);
  }
  /* Keep a shared producer's children stealable while a notified peer
   * wakes. A pinned callback can give independent children to sleepers. */
  if (!w || w->active || !xAtomicLoad(&s->waiters, xAtomicAcquire)) {
    enqueue(s, task, w);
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
    /* A spinner can cover shared work while the backend wakes for this
     * private handoff. Don't occupy both notification routes. */
    if (!s->notified && !(xAtomicLoad(&s->waiters, xAtomicRelaxed) & SPIN_MASK))
      set_notice(s, idle);
    xEventLoopWake(idle->loop);
    xMutexUnlock(&s->lock);
    return xErrno_Ok;
  }
  xMutexUnlock(&s->lock);
  enqueue(s, task, w);
  return xErrno_Ok;
}

xErrno xSchedulerSubmit(xScheduler s, xPollFunc poll, xFinishFunc finish, void *body,
                        xRunnable *out) {
  if (!s || !poll || !finish || !out) return xErrno_InvalidArg;
  if (attached && !attached->spare_count) refill_cache(attached);
  xRunnable task = attached && attached->spare_count ? attached->spare[--attached->spare_count]
                                                     : malloc(sizeof(*task));
  if (!task) return xErrno_NoMemory;
  xErrno rc = submit(s, task, poll, finish, body, NULL, out, NULL);
  if (rc != xErrno_Ok) free(task);
  return rc;
}

xErrno xSchedulerSubmitInPlace(xScheduler s, xRunnableStorage *storage, xPollFunc poll,
                               xFinishFunc finish, void *body, xRunnableReclaimFunc reclaim) {
  if (!s || !storage || !poll || !finish || !reclaim) return xErrno_InvalidArg;
  return submit(s, storage, poll, finish, body, reclaim, NULL, NULL);
}

#if X_TRACING
xErrno xSchedulerSubmitInPlaceTraced(xScheduler s, xRunnableStorage *storage, xPollFunc poll,
                                     xFinishFunc finish, void *body, xRunnableReclaimFunc reclaim,
                                     xTraceContext child) {
  if (!s || !storage || !poll || !finish || !reclaim) return xErrno_InvalidArg;
  return submit(s, storage, poll, finish, body, reclaim, NULL, &child);
}
#endif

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
#if X_SIMULATION
      /* The Idle winner owns publication, so the worker and its clock
       * cannot retire until after we enqueue. */
      if (phase == Idle && task->sim_clock)
        xSimNoteWake(task->sim_clock, task->first_poll, aborting);
#endif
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
  xScheduler s = task->shard->scheduler;
  enqueue(s, task, local_worker(s));
}

void xRunnableWake(xRunnable task) {
  reschedule(task, false);
}

void xRunnableAbort(xRunnable task) {
  reschedule(task, true);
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
  s->accepting = false;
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
    s->accepting = false;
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
  if (queue_count(queue_snapshot(&w->local)) || !mpsc_empty(&s->head)) return true;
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
                     scheduler_has_peers(w) && queue_idle(&w->local);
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
#if X_SIMULATION
  if (w->loop->simulation && !loop_closing(w->loop)) {
    skip = (unsigned)xSimChoose(w->loop->simulation, xSimDomain_Scheduler, SimSteal, peers);
    if (xSimStatus(w->loop->simulation)) return NULL;
  }
#endif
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
 * than its poll. Sample an active producer without holding queue slots
 * or locks. A stable snapshot needs no further delay. */
static void coalesce_steal(xSchedulerWorker w, xSchedulerWorker peer) {
#if X_SIMULATION
  if (w->loop->simulation) return;
#endif
  if (!w->batch_until || w->external || !xListEmpty(&w->loop->ready_timers)) return;
  uint64_t start = xMonoNs();
  if (start >= w->batch_until) return;
  unsigned before = queue_snapshot(&peer->local);
  if (!queue_count(before) || queue_count(before) >= STEAL_BACKLOG) return;

  X_TRACE_DETAIL(xTraceKind_WorkerSpinBegin, w->trace_thread_id, STEAL_SAMPLE_NS);
  while (xMonoNs() - start < STEAL_SAMPLE_NS)
    spin_pause();
  X_TRACE_DETAIL(xTraceKind_WorkerSpinEnd, w->trace_thread_id, 0);
  unsigned after = queue_snapshot(&peer->local);
  unsigned count = queue_count(after);
  if (before == after || !count || count >= STEAL_BACKLOG || (after & QUEUE_TRANSFERRING)) return;
  /* If another worker started draining a backlog, take our share now.
   * For just a few entries, let that worker finish the turn locally. */
  bool small = count <= STEAL_BATCH / 4;
  if (((before ^ after) & QUEUE_MASK) && !small) return;
  /* A tiny, changing queue often means a producer is refilling as fast
   * as its children finish. Avoid bouncing it between workers. Keep the
   * shorter bound whenever this loop also services I/O or a timer. */
  unsigned limit = 2 * STEAL_SAMPLE_NS;
  if (small && !loop_has_io(w->loop) && !xHeapSize(w->loop->timer_heap)) limit *= 2;
  X_TRACE_DETAIL(xTraceKind_WorkerSpinBegin, w->trace_thread_id, limit);
  while (xMonoNs() - start < limit)
    spin_pause();
  X_TRACE_DETAIL(xTraceKind_WorkerSpinEnd, w->trace_thread_id, 0);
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
#if X_TRACING
  if (count) X_TRACE_DETAIL(xTraceKind_WorkerSteal, peer->trace_thread_id, count);
#endif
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
  /* Transfer release and local publication both precede the SC waiter
   * check. A fallback to the global FIFO still needs its publishing RMW. */
  if (count > 1 && !queue_push(&w->local, batch + 1, count - 1)) {
    publish_batch(s, batch + 1, count - 1);
    notify_waiter(s, true);
  } else if (needs_notice(s)) {
    notify_waiter(s, count > 1);
  }
  X_TRACE_DETAIL(xTraceKind_WorkerQueue, w->trace_thread_id,
                 queue_count(queue_snapshot(&w->local)));
  return batch[0];
}

static xRunnable claim(xSchedulerWorker w) {
  xScheduler s    = w->scheduler;
  xRunnable  task = w->prefer_global ? NULL : queue_pop(&w->local);
  if (!task && !mpsc_empty(&s->head)) {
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
    if (needs_notice(s)) notify_waiter(s, queue_stealable(&w->local));
    return task;
  }
  if (!scheduler_has_peers(w)) return NULL;
  task = steal(w);
  if (task) w->prefer_global = true;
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

static void finish_task(xScheduler s, xRunnable task, bool aborted) {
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
  if (xAtomicSub(&shard->active, ACTIVE_UNIT, xAtomicAcqRel) == SHARD_GATED) {
    xMutexLock(&shard->lock);
    bool notify            = shard->notify_on_empty;
    shard->notify_on_empty = false;
    if (s->accepting) xAtomicAnd(&shard->active, ~(unsigned)SHARD_GATED, xAtomicRelaxed);
    xMutexUnlock(&shard->lock);
    if (notify) notify_drains(s);
  }
  xRunnableRelease(task);
}

/* One expensive batch can be a preemption. Look for two and a fast
 * batch on this worker before shortening a producer's next turns. Keep
 * the hint across steals for at most one batch without another sample.
 * A poll that stops submitting children clears it immediately. */
static void update_producer_hint(xSchedulerWorker w, xRunnable task) {
  unsigned depth = xAtomicLoad(&w->producing, xAtomicRelaxed);
  if (w->active != 1 || depth != 1u + w->loop->run_depth) {
    task->short_polls = 0;
    return;
  }
  unsigned slow = w->loop->slow_batches;
  if (w->loop->fast_batches && (slow & (slow - 1)) && scheduler_has_peers(w))
    task->short_polls = EVENT_READY_BATCH_MAX;
  else if (task->short_polls)
    --task->short_polls;
}

static int run_task(xSchedulerWorker w, xRunnable task, int budget) {
  int phase = Scheduled;
  if (!xAtomicCasStrong(&task->phase, &phase, Running, xAtomicAcqRel) ||
      (!task->linked && xAtomicLoad(&w->scheduler->stopping, xAtomicAcquire))) {
    finish_task(w->scheduler, task, true);
    return 1;
  }

  int used = 0;
#if X_SIMULATION
  if (task->sim_clock && !task->first_poll) task->first_poll = xSimSteps(w->loop->simulation);
#endif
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
      finish_task(w->scheduler, task, false);
      return used;
    }

    /* Yield always republishes the task. Like an initial submission it
     * will observe a concurrent Stop at the next claim. Only a task that
     * can go idle must first join the abort list under the shard lock. */
    if (!task->linked) {
      bool stopped;
      if (result == xPoll_Yield) {
        stopped = xAtomicLoad(&w->scheduler->stopping, xAtomicAcquire);
      } else {
        struct xSchedulerShard_ *shard = task->shard;
        xMutexLock(&shard->lock);
        stopped = xAtomicLoad(&w->scheduler->stopping, xAtomicRelaxed);
        if (!stopped) link_task(task);
        xMutexUnlock(&shard->lock);
      }
      if (stopped) {
        finish_task(w->scheduler, task, true);
        return used;
      }
    }

    if (w->loop->slow_batches || task->short_polls) update_producer_hint(w, task);

    /* Commit suspension and notification with one atomic transition.
     * Once idle or republished, this worker must not touch task again. */
    phase = Running;
    for (;;) {
      if (phase == RunningAbort) {
        finish_task(w->scheduler, task, true);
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
      if (next == Running) {
        if (w->active == 1) xAtomicStore(&w->producing, 0, xAtomicRelaxed);
        break;
      }
      if (next == Scheduled) {
        if (result == xPoll_Yield) task_trace(task, xTraceKind_TaskYield, 0);
        enqueue(w->scheduler, task, w);
      }
      return used;
    }
  }
}

static int run_one(xSchedulerWorker w, int budget) {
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

int xSchedulerRunOne(xSchedulerWorker w, int budget) {
  if (budget <= 0 || !owns_worker(w)) return 0;
  return run_one(w, budget);
}
