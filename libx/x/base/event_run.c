/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_run.c - Platform-agnostic event loop driver
 */

#ifdef __linux__
#define _GNU_SOURCE
#endif

#include "event_private.h"

#ifndef _WIN32
#include <pthread.h>
#include <signal.h>
#endif
#include <stdlib.h>
#include <string.h>

#include <x/base/memory.h>
#include <x/base/trace_private.h>
#if X_SIMULATION
#include <x/sim/simulation_private.h>
#endif

/* ───────────────── Backend selection ───────────────── */

#ifdef X_HAS_KQUEUE
#define X_BACKEND (&g_kqueue_backend)
#elif defined(X_HAS_EPOLL)
#define X_BACKEND (&g_epoll_backend)
#elif defined(_WIN32)
#define X_BACKEND (&g_wsapoll_backend)
#else
#define X_BACKEND (&g_poll_backend)
#endif

/* ───────────────── Thread-local event loop ───────────────── */

#ifdef _MSC_VER
static __declspec(thread) xEventLoop tl_loop;
static __declspec(thread) unsigned   tl_run_depth;
static __declspec(thread) unsigned   tl_nested_runs;
#else
static __thread xEventLoop tl_loop;
static __thread unsigned   tl_run_depth;
static __thread unsigned   tl_nested_runs;
#endif

#if X_TRACING
#ifdef _MSC_VER
static __declspec(thread) xTraceLoopScope tl_trace_loop_scope;
#else
static __thread xTraceLoopScope tl_trace_loop_scope;
#endif

xTraceLoopScope xTraceSwapLoopScope(xTraceLoopScope next) {
  xTraceLoopScope previous = tl_trace_loop_scope;
  tl_trace_loop_scope      = next;
  return previous;
}

struct TraceLoopSaved {
  bool          active;
  xTraceContext previous;
};

static struct TraceLoopSaved trace_loop_enter(void) {
  struct TraceLoopSaved saved = {0};
  saved.active                = tl_trace_loop_scope.active;
  if (saved.active) {
    xTraceContext inner = {0};
    inner.sink          = tl_trace_loop_scope.sink;
    saved.previous      = xTraceSwap(inner);
  }
  return saved;
}

static void trace_loop_leave(struct TraceLoopSaved saved) {
  if (saved.active) xTraceSwap(saved.previous);
}
#endif

/* Nesting chain ("which loop to restore on Leave") is per-THREAD state,
 * kept entirely in TLS. It must not live in the loop struct: Enter/Leave
 * may be called from any thread (e.g. workers binding the loop before
 * posting), and multiple threads entering the same loop would clobber
 * each other's chain — restoring a wrong (or NULL) previous loop, plus
 * an unsynchronized shared write (TSan-visible data race). */
/* Keep ordinary enters allocation-free. A deeper nesting level must
 * still save the binding that its matching Leave will restore. */
#define X_LOOP_INLINE_DEPTH 32
struct LoopBinding {
  xEventLoop          loop;
  struct LoopBinding *previous;
};

#ifdef _MSC_VER
static __declspec(thread) xEventLoop          tl_loop_stack[X_LOOP_INLINE_DEPTH];
static __declspec(thread) int                 tl_loop_depth;
static __declspec(thread) struct LoopBinding *tl_overflow;
#else
static __thread xEventLoop          tl_loop_stack[X_LOOP_INLINE_DEPTH];
static __thread int                 tl_loop_depth;
static __thread struct LoopBinding *tl_overflow;
#endif

static void loop_push_binding(xEventLoop loop) {
  if (tl_loop_depth < X_LOOP_INLINE_DEPTH) {
    tl_loop_stack[tl_loop_depth++] = tl_loop;
  } else {
    struct LoopBinding *binding = malloc(sizeof(*binding));
    /* Enter has no failure return. Silently skipping a push would cause
     * Leave to pop a different scope's binding. */
    if (!binding) abort();
    binding->loop     = tl_loop;
    binding->previous = tl_overflow;
    tl_overflow       = binding;
  }
  tl_loop = loop;
}

void xEventLoopEnter(xEventLoop loop) {
  struct xEventLoop_ *l = (struct xEventLoop_ *)loop;
  if (!l) return;
  loop_push_binding(loop);
  /* Set OS thread name if the loop has one configured */
  if (l->name[0]) {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), l->name);
#elif defined(__APPLE__)
    pthread_setname_np(l->name);
#endif
  }
}

static void loop_pop_binding(void) {
  if (tl_overflow) {
    struct LoopBinding *binding = tl_overflow;
    tl_loop                     = binding->loop;
    tl_overflow                 = binding->previous;
    free(binding);
  } else {
    tl_loop = tl_loop_stack[--tl_loop_depth];
  }
}

void xEventLoopLeave(void) {
  if (!tl_loop_depth) return;
#if X_SIMULATION
  /* Virtual loops never set the thread name. Avoid a syscall for every
   * worker considered by the simulation's readiness scan. */
  if (tl_loop && ((struct xEventLoop_ *)tl_loop)->simulation) {
    loop_pop_binding();
    return;
  }
#endif
  loop_pop_binding();
  /* Restore thread name from the previous loop in the chain */
#if defined(__linux__) || defined(__APPLE__)
  struct xEventLoop_ *prev = (struct xEventLoop_ *)tl_loop;
  if (prev && prev->name[0]) {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), prev->name);
#elif defined(__APPLE__)
    pthread_setname_np(prev->name);
#endif
  } else {
    /* No previous named loop — clear the thread name */
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "");
#elif defined(__APPLE__)
    pthread_setname_np("");
#endif
  }
#endif
}
xEventLoop xEventLoopCurrent(void) {
  return tl_loop;
}

/* ───────────────── Create / Destroy ───────────────── */

xEventLoop xEventLoopCreateWithConf(const xEventLoopConf *conf) {
  const struct xEventBackend_ *be   = X_BACKEND;
  struct xEventLoop_          *loop = (struct xEventLoop_ *)calloc(1, be->size);
  if (!loop) return NULL;

  loop->backend      = be;
  loop->ready_batch  = EVENT_READY_BATCH_MAX;
  loop->timer_bucket = (unsigned)((uintptr_t)loop >> 6);
  xListInit(&loop->ready_timers);

  /* Set the loop name: use user-provided name, or default to "xEventLoop" */
  if (conf && conf->name && conf->name[0]) {
    strncpy(loop->name, conf->name, sizeof(loop->name) - 1);
    loop->name[sizeof(loop->name) - 1] = '\0';
  } else {
    strncpy(loop->name, "xEventLoop", sizeof(loop->name) - 1);
    loop->name[sizeof(loop->name) - 1] = '\0';
  }

  if (be->init(loop) != xErrno_Ok) {
    free(loop);
    return NULL;
  }
  if (conf) loop->task_group = conf->group;
  return (xEventLoop)loop;
}

xEventLoop xEventLoopCreate(void) {
  return xEventLoopCreateWithConf(NULL);
}

xEventLoop xEventLoopCreatePaused(void) {
  static xVTable      clock_vtable = {0};
  struct xEventLoop_ *loop         = xEventLoopCreate();
  if (!loop) return NULL;
  loop->test_clock = xAlloc("xTestClock", sizeof(*loop->test_clock), 1, &clock_vtable);
  if (!loop->test_clock) {
    xEventLoopDestroy(loop);
    return NULL;
  }
  loop->test_clock->now_ns = 0;
#if X_SIMULATION
  loop->test_clock->simulated = false;
#endif
  return loop;
}

xTestClock xEventLoopTestClock(xEventLoop loop_) {
  struct xEventLoop_ *loop = loop_;
  return loop ? loop->test_clock : NULL;
}

uint64_t xTestClockNowNs(xTestClock clock_) {
  struct xTestClock_ *clock = clock_;
  return clock ? xAtomicLoad(&clock->now_ns, xAtomicRelaxed) : xMonoNs();
}

void xTestClockAdvanceNs(xTestClock clock_, uint64_t delta_ns) {
  struct xTestClock_ *clock = clock_;
  if (!clock) return;
  uint64_t now = xAtomicLoad(&clock->now_ns, xAtomicRelaxed);
  xAtomicStore(&clock->now_ns, timer_add_ns(now, delta_ns), xAtomicRelaxed);
}

xEventLoop xEventLoopCreateWithGroup(xTaskGroup group) {
  xEventLoopConf conf = {.group = group};
  return xEventLoopCreateWithConf(&conf);
}

void xEventLoopDestroy(xEventLoop loop_) {
  struct xEventLoop_ *loop = (struct xEventLoop_ *)loop_;
  if (!loop || xAtomicXchg(&loop->closing, 1, xAtomicAcqRel)) return;
  xAtomicStore(&loop->timer_owner, loop_thread_id(), xAtomicRelease);
  /* Cleanup can release registered sockets, including during timer
   * teardown after the original WaitScope has already been left. */
  loop_push_binding(loop_);
  ++tl_run_depth;
#if X_TRACING
  struct TraceLoopSaved trace_saved = trace_loop_enter();
#endif
  if (loop->worker) scheduler_destroy_worker(loop->worker);
  if (loop->scheduler.destroy) {
    loop->scheduler.destroy(loop->scheduler.context);
    memset(&loop->scheduler, 0, sizeof(loop->scheduler));
  }
  loop->backend->destroy(loop);
#if X_TRACING
  trace_loop_leave(trace_saved);
#endif
  --tl_run_depth;
  /* An owning handle can be released while its WaitScope still exists.
   * Preserve the matching Leave calls without restoring a retired loop. */
  for (int i = 0; i < tl_loop_depth; ++i) {
    if (tl_loop_stack[i] == loop_) tl_loop_stack[i] = NULL;
  }
  for (struct LoopBinding *b = tl_overflow; b; b = b->previous) {
    if (b->loop == loop_) b->loop = NULL;
  }
  loop_pop_binding();
  if (loop->test_clock) xRelease(loop->test_clock);
  free(loop);
}

/* ───────────────── Run modes ───────────────── */

xEventLoopScheduler *xEventLoopGetScheduler(xEventLoop loop_) {
  struct xEventLoop_ *loop = (struct xEventLoop_ *)loop_;
  return loop && !loop_closing(loop) ? &loop->scheduler : NULL;
}

static int loop_check_timers(struct xEventLoop_ *loop) {
  if (xHeapSize(loop->timer_heap) || !xListEmpty(&loop->ready_timers))
    return loop_run_timers(loop, loop_now_ns(loop));
  return 0;
}

/* Only move after an idle turn. A continuation at an intermediate
 * deadline gets to register its next timer before we skip any farther. */
static bool loop_advance_to(struct xEventLoop_ *loop, uint64_t target_ns) {
  struct xTimer_ *top = xHeapPeek(loop->timer_heap);
  if (top && top->deadline_ns < target_ns) target_ns = top->deadline_ns;
  if (target_ns <= loop_now_ns(loop)) return false;
  xAtomicStore(&loop->test_clock->now_ns, target_ns, xAtomicRelaxed);
  return true;
}

static int loop_next_timeout(struct xEventLoop_ *loop, int mode, int dispatched) {
  /* A pre-poll callback may have consumed the last wake in a nested run,
   * or drained the last post from an earlier, coalesced batch. */
  if (mode == X_RUN_NOWAIT || dispatched || !xListEmpty(&loop->ready_timers) ||
      loop_has_ready_tasks(loop))
    return 0;
  if (mode != X_RUN_WAIT && xAtomicLoad(&loop->stopped, xAtomicAcquire)) return 0;

  /* No pending timer: X_RUN_ONCE returns without blocking; X_RUN_DEFAULT
   * and X_RUN_WAIT block until an I/O event, signal, or wake. */
  struct xTimer_ *top = (struct xTimer_ *)xHeapPeek(loop->timer_heap);
  if (!top) return (mode == X_RUN_ONCE) ? 0 : -1;

  return timer_timeout_ms(top->deadline_ns, loop_now_ns(loop));
}

static bool loop_poll_and_dispatch(struct xEventLoop_ *loop, int timeout_ms, int mode,
                                   int ready_steps) {
  struct xPollEvent_ events[X_EVENT_IO_BATCH_MAX];
  bool               activity = loop->events_left != 0;
  if (!loop->events_left) {
    /* A compute-only loop can observe the wake flag in user space.
     * Keep the poll boundary when a shared worker ran out of work early,
     * so idle peers don't immediately race to steal the next small burst. */
    if (!timeout_ms && (!loop->worker || ready_steps == EVENT_READY_BATCH_MAX) &&
        !loop_has_io(loop) && !loop->scheduler.external_poll &&
        !xAtomicLoad(&loop->wake_pending, xAtomicAcquire))
      return false;
    bool waiting = false;
    if (loop->worker && timeout_ms != 0) {
      bool may_spin = mode == X_RUN_WAIT && timeout_ms < 0 && loop->run_depth == 1 &&
                      !loop->scheduler.external_poll &&
                      !xAtomicLoad(&loop->stopped, xAtomicAcquire);
      waiting = scheduler_prepare_wait(loop->worker, may_spin);
      if (!waiting) timeout_ms = 0;
    }
    X_TRACE_DETAIL(xTraceKind_IoPollBegin, xTraceThreadId(), (uint64_t)(int64_t)timeout_ms);
    int count = loop->backend->poll(loop, events, X_EVENT_IO_BATCH_MAX, timeout_ms);
    X_TRACE_DETAIL(xTraceKind_IoPollEnd, xTraceThreadId(), count > 0 ? (uint64_t)count : 0);
    if (waiting) scheduler_end_wait(loop->worker);
    if (count < 0) return true;
    activity          = count || loop->wake_received;
    loop->next_event  = events;
    loop->events_left = count;
    /* Keep wake callbacks ahead of I/O, independent of kernel event order.
     * Publish the entire batch first so a nested wait can make progress. */
    if (loop->wake_received) {
      loop->wake_received = 0;
      loop_run_done(loop, EVENT_DONE_BATCH_MAX);
    }
  }

  while (loop->events_left) {
    struct xPollEvent_ event = *loop->next_event++;
    loop->events_left--;
    switch (event.type) {
    case X_POLL_SIGNAL: {
      int signo = event.fd;
      if (signo > 0 && signo < X_SIGNAL_MAX && loop->signal_watches[signo].fn) {
        if (loop->worker) xSchedulerRelay(loop->worker);
        loop->signal_watches[signo].fn(signo, loop->signal_watches[signo].arg);
      }
      break;
    }
    case X_POLL_FD: {
      struct xEventSource_ *src = event.user_data;
      if (src && !src->deleted) {
        if (loop->worker) xSchedulerRelay(loop->worker);
        /* Strip LevelTriggered — it's a registration flag, not an event. */
        src->fn(src->fd, event.mask & ~xEvent_LevelTriggered, src->arg);
        /* Only the callback can drain a readable fd. A modification made
         * during dispatch cancels the saved poll/WSAPoll interests. */
        if (!src->deleted && src->rearm_mask) {
          src->mask       = src->rearm_mask;
          src->rearm_mask = 0;
          if ((event.mask & xEvent_Read) && !loop->backend->read_drained(src->fd))
            src->mask &= ~xEvent_Read;
        }
      }
      break;
    }
    }
  }
  loop->next_event = NULL;
  return activity;
}

/* ───────────────── Backend fd / timeout ───────────────── */

int xEventLoopFd(xEventLoop loop_) {
  struct xEventLoop_ *loop = (struct xEventLoop_ *)loop_;
  if (!loop || loop_closing(loop)) return -1;
  int fd = loop->backend->fd(loop);
  if (fd >= 0 && !loop->scheduler.external_poll) {
    loop->scheduler.external_poll = true;
    if (loop->worker) scheduler_external_poll(loop->worker);
  }
  return fd;
}

int xEventLoopNextTimeout(xEventLoop loop_) {
  struct xEventLoop_ *loop = (struct xEventLoop_ *)loop_;
  if (!loop || loop_closing(loop)) return -1;
  if (loop->events_left || !xListEmpty(&loop->ready_timers) || !xMpscEmpty(&loop->done_head) ||
      loop_has_ready_tasks(loop))
    return 0;

  struct xTimer_ *top = (struct xTimer_ *)xHeapPeek(loop->timer_heap);
  return top ? timer_timeout_ms(top->deadline_ns, loop_now_ns(loop)) : -1;
}

/* ───────────────── xEventLoopRun ───────────────── */

#define EVENT_READY_BATCH_NEAR_TIMER       4
#define EVENT_READY_BATCH_NEAR_TIMER_PEERS 2

static int loop_ready_budget(struct xEventLoop_ *loop) {
  int batch = loop->ready_batch;
  if (!loop->worker || batch <= 1) return batch;
  /* Limit the batch when a timer is due or within one millisecond. */
  struct xTimer_ *top = xHeapPeek(loop->timer_heap);
  if (!xListEmpty(&loop->ready_timers) ||
      (top && top->deadline_ns <= timer_add_ns(loop_now_ns(loop), TIMER_NS_PER_MS))) {
    /* A peer can run shared tasks while this loop checks its timers.
     * Keep longer batches when this loop must do all the work itself. */
    if (scheduler_has_peers(loop->worker) && xSchedulerReady(loop->worker)) {
      /* Two expensive polls can straddle the deadline. Recheck after
       * each one while the last eight samples include a slow batch. */
      return loop->slow_batches ? 1 : EVENT_READY_BATCH_NEAR_TIMER_PEERS;
    }
    if (batch > EVENT_READY_BATCH_NEAR_TIMER) return EVENT_READY_BATCH_NEAR_TIMER;
  }
  return batch;
}

static int loop_run_ready(struct xEventLoop_ *loop) {
  /* A nested run can park on an entirely different loop on this thread.
   * Exclude it, readiness checks and unrelated callbacks from the sample. */
  int budget = loop_ready_budget(loop);
  /* Fixed batches keep a paused loop independent of host scheduling. */
  if (loop->test_clock) return loop->scheduler.run(loop->scheduler.context, budget);
  unsigned nested   = tl_nested_runs;
  uint64_t start_ns = xMonoNs();
  int      steps    = loop->scheduler.run(loop->scheduler.context, budget);
  if (steps > 0 && nested == tl_nested_runs)
    loop_sample_ready_batch(loop, steps, xMonoNs() - start_ns);
  return steps;
}

unsigned xEventLoopRunDepth(void) {
  return tl_run_depth;
}

#if X_SIMULATION
/* The world has already selected a single ready source. Keep the same
 * callback boundaries, owner binding and deferred cleanup as a native turn. */
bool sim_dispatch(SimLoop *worker, enum SimWork kind) {
  struct xEventLoop_ *loop = &worker->base;
  xEventLoopEnter(loop);
  ++tl_run_depth;
  ++loop->run_depth;
#if X_TRACING
  struct TraceLoopSaved trace_saved = trace_loop_enter();
  X_TRACE_DETAIL(xTraceKind_SimStep, loop->simulation->steps,
                 xSimJournalCount(loop->simulation->journal) - 1);
#endif
  bool progress = false;
  switch (kind) {
  case SimPost:
    progress = loop_run_done(loop, 1) != 0;
    break;
  case SimTask:
    progress = loop->scheduler.run(loop->scheduler.context, 1) != 0;
    break;
  case SimTimer:
    progress = loop_check_timers(loop) != 0;
    break;
  case SimIo:
    progress = loop_poll_and_dispatch(loop, 0, X_RUN_NOWAIT, 0);
    break;
  case SimExit:
    progress = true;
    break;
  case SimPacket:
    break;
  }
  loop_sweep(loop);
#if X_TRACING
  trace_loop_leave(trace_saved);
#endif
  --loop->run_depth;
  --tl_run_depth;
  xEventLoopLeave();
  if (kind == SimExit) {
    /* Retire the slot before cleanup callbacks can ask for this worker.
     * The low word of the logical ID is its one-based worker index. */
    worker->node->loops[(uint32_t)worker->id - 1] = NULL;
    xEventLoopDestroy(loop);
  }
  return progress;
}
#endif

static int loop_run(xEventLoop loop_, int mode, bool *progress) {
  struct xEventLoop_ *loop = (struct xEventLoop_ *)loop_;
  if (!loop || loop_closing(loop)) return 0;
#if X_SIMULATION
  if (loop->simulation) {
    sim_fail(loop->simulation, xErrno_InvalidContext, "drive virtual workers through Simulation");
    return 0;
  }
#endif
  if (++tl_run_depth > 1) ++tl_nested_runs;
#if X_TRACING
  struct TraceLoopSaved trace_saved = trace_loop_enter();
#endif
  ++loop->run_depth;
  /* A C loop can be prepared on one thread and then run on another.
   * Its driver must be able to retire a timer before freeing its argument. */
  if (loop->run_depth == 1) xAtomicStore(&loop->timer_owner, loop_thread_id(), xAtomicRelease);

  /* A waiter runs one ready task per step. Charge it before dispatch so
   * nested waits share the limit. Bound the actual time between polls
   * without charging work between wait calls to the batch estimator. */
  int wait_steps = 0;
  if (mode == X_RUN_WAIT && loop->ready_steps < EVENT_READY_BATCH_MAX &&
      loop_has_ready_tasks(loop)) {
    if (!loop->ready_steps && !loop->test_clock) loop->wait_start_ns = xMonoNs();
    loop->ready_steps++;
    wait_steps = loop->scheduler.run(loop->scheduler.context, 1);
    if (loop->ready_steps < EVENT_READY_BATCH_MAX &&
        (loop->test_clock || xMonoNs() - loop->wait_start_ns < loop_ready_interval(loop))) {
      int alive = loop_alive(loop);
      --loop->run_depth;
#if X_TRACING
      trace_loop_leave(trace_saved);
#endif
      --tl_run_depth;
      return alive;
    }
  }

  if (mode == X_RUN_DEFAULT && !xAtomicLoad(&loop->stopped, xAtomicAcquire))
    loop_check_timers(loop);
  int alive = loop_alive(loop);

  /* A peer can take the last task after the backend signalled its host.
   * Drain that wake even on an idle loop so the next post gets a new edge. */
  bool idle_wake = !alive && loop->scheduler.external_poll &&
                   (mode == X_RUN_NOWAIT || mode == X_RUN_ONCE) &&
                   xAtomicLoad(&loop->wake_pending, xAtomicAcquire);

  /* X_RUN_WAIT always runs exactly one iteration — even when the loop is
   * not alive (its caller waits for a wake another thread will post) and
   * even when a stop is pending: it is a waiter's single step, not a run
   * of the loop, so it neither honours nor consumes xEventLoopStop. The
   * stop stays pending for the enclosing (or next) run. */
  int force = (mode == X_RUN_WAIT);

  while (force || ((alive || idle_wake) && !xAtomicLoad(&loop->stopped, xAtomicAcquire))) {
    int dispatched = loop_run_done(loop, EVENT_DONE_BATCH_MAX);
    int steps      = wait_steps;
    if (mode != X_RUN_WAIT && loop_has_ready_tasks(loop)) steps = loop_run_ready(loop);
    int  timeout_ms   = loop_next_timeout(loop, mode, dispatched || steps);
    bool skip_wait    = loop->test_clock && timeout_ms > 0;
    bool polled       = loop_poll_and_dispatch(loop, skip_wait ? 0 : timeout_ms, mode, steps);
    loop->ready_steps = 0;
    dispatched += loop_run_done(loop, EVENT_DONE_BATCH_MAX);

    /* A real wake can have satisfied a blocking waiter without leaving
     * any work on the queue. Let it observe the result before jumping. */
    if (skip_wait && !polled && !dispatched && xEventLoopNextTimeout(loop) > 0)
      loop_advance_to(loop, UINT64_MAX);
    int timers = loop_check_timers(loop);
    if (progress) *progress = dispatched || steps || polled || timers;
    if (loop->run_depth == 1) loop_sweep(loop);

    alive = loop_alive(loop);
    if (mode == X_RUN_ONCE || mode == X_RUN_NOWAIT || mode == X_RUN_WAIT) break;
  }

  /* Consume a stop only in the outermost run: a nested run that reset
   * it would swallow a stop aimed at the run that is driving the loop. */
  if (loop->run_depth == 1 && mode != X_RUN_WAIT) {
    int stopped = xAtomicXchg(&loop->stopped, 0, xAtomicAcqRel);
    /* A pending stop can skip the poll. A step must retry before jumping. */
    if (progress && stopped) *progress = true;
  }
  --loop->run_depth;
#if X_TRACING
  trace_loop_leave(trace_saved);
#endif
  --tl_run_depth;

  return alive;
}

int xEventLoopRun(xEventLoop loop, int mode) {
  return loop_run(loop, mode, NULL);
}

bool xEventLoopStepUntil(xEventLoop loop_, uint64_t target_ns) {
  struct xEventLoop_ *loop = loop_;
  if (!loop || !loop->test_clock || loop->run_depth || loop_closing(loop)) return false;
#if X_SIMULATION
  if (loop->simulation) return false;
#endif
  bool progress = false;
  loop_run(loop, X_RUN_NOWAIT, &progress);
  if (progress || xEventLoopNextTimeout(loop) == 0) return true;
  return loop_advance_to(loop, target_ns);
}

/* ───────────────── Stop / Wake ───────────────── */

void xEventLoopStop(xEventLoop loop_) {
  struct xEventLoop_ *loop = (struct xEventLoop_ *)loop_;
  if (!loop) return;
  xAtomicStore(&loop->stopped, 1, xAtomicRelease);
  xEventLoopWake(loop_);
}

xErrno xEventLoopWake(xEventLoop loop_) {
  struct xEventLoop_ *loop = (struct xEventLoop_ *)loop_;
  if (!loop) return xErrno_InvalidArg;
  /* Coalesce: only the first caller with a not-yet-consumed wake actually
   * triggers the backend syscall. Without this, any pattern that wakes the
   * loop frequently (e.g. xTimerStart restarting a timer every iteration)
   * forces the poll to return immediately each time — busy-wake churn. The
   * pending flag is cleared when the loop drains the wake event. */
  if (!loop_coalesced_wake(loop)) return xErrno_Ok;
  loop->backend->wake(loop);
  return xErrno_Ok;
}

/* ───────────────── fd registration ───────────────── */

xEventSource xEventAdd(int fd, xEventMask mask, xEventFunc fn, void *arg) {
  struct xEventLoop_ *loop = (struct xEventLoop_ *)xEventLoopCurrent();
  if (!loop || !fn || loop_closing(loop)) return NULL;

  /* Extract the LevelTriggered flag and store it on the source. */
  int level_triggered = (mask & xEvent_LevelTriggered) ? 1 : 0;
  mask &= ~xEvent_LevelTriggered; /* strip from mask — it's a reg flag */

  struct xEventSource_ *src = source_array_add(&loop->sources, fd, mask, fn, arg);
  if (!src) return NULL;
  src->level_triggered = level_triggered;

  if (loop->backend->add(loop, src) != xErrno_Ok) {
    source_array_remove(&loop->sources, src);
    return NULL;
  }

  loop->active_handles++;
  return (xEventSource)src;
}

xErrno xEventMod(xEventSource src_, xEventMask mask) {
  struct xEventLoop_   *loop = (struct xEventLoop_ *)xEventLoopCurrent();
  struct xEventSource_ *src  = (struct xEventSource_ *)src_;
  if (!loop || !src) return xErrno_InvalidArg;
  /* Strip LevelTriggered — trigger mode is set at Add time and preserved. */
  mask &= ~xEvent_LevelTriggered;
  return loop->backend->mod(loop, src, mask);
}

xErrno xEventDel(xEventSource src_) {
  struct xEventLoop_   *loop = (struct xEventLoop_ *)xEventLoopCurrent();
  struct xEventSource_ *src  = (struct xEventSource_ *)src_;
  if (!loop || !src) return xErrno_InvalidArg;
  loop->active_handles--;
  return loop->backend->del(loop, src);
}

/* ───────────────── Signal watch ───────────────── */

xErrno xSignal(int signo, xSignalFunc fn, void *arg) {
  struct xEventLoop_ *loop = (struct xEventLoop_ *)xEventLoopCurrent();
  if (!loop || signo < 1 || signo >= X_SIGNAL_MAX) return xErrno_InvalidArg;
  if (fn && loop_closing(loop)) return xErrno_InvalidState;
#ifndef _WIN32
  if (signo == SIGKILL || signo == SIGSTOP) return xErrno_InvalidArg;
#endif

  int is_new = (loop->signal_watches[signo].fn == NULL);

  if (fn) {
    loop->signal_watches[signo].fn  = fn;
    loop->signal_watches[signo].arg = arg;
    if (is_new) {
      xErrno rc = loop->backend->signal(loop, signo, fn);
      if (rc != xErrno_Ok) {
        loop->signal_watches[signo].fn  = NULL;
        loop->signal_watches[signo].arg = NULL;
        return rc;
      }
      ++loop->signal_count;
    }
  } else {
    if (!is_new) {
      loop->backend->signal(loop, signo, NULL);
      --loop->signal_count;
      loop->signal_watches[signo].fn  = NULL;
      loop->signal_watches[signo].arg = NULL;
    }
  }
  return xErrno_Ok;
}
