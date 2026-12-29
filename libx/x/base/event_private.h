/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_private.h - Shared base types for event loop backends
 */

#ifndef XBASE_EVENT_PRIVATE_H
#define XBASE_EVENT_PRIVATE_H

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <x/base/atomic.h>
#include <x/base/event.h>
#include <x/base/heap.h>
#include <x/base/list.h>
#include <x/base/mpsc.h>
#include <x/base/scheduler.h>
#include <x/base/task.h>
#include <x/base/thread.h>

#ifndef X_TRACING
#define X_TRACING 0
#endif

#if X_TRACING
#include <x/base/trace.h>
#endif

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

/* ───────────────────── Signal watch ───────────────────── */

#ifndef X_SIGNAL_MAX
#define X_SIGNAL_MAX 64
#endif

struct xSignalWatch_ {
  xSignalFunc fn;
  void       *arg;
};

/* ───────────────────── Source ───────────────────── */

struct xEventSource_ {
  int        fd;
  xEventMask mask; /* read/write flags (no LevelTriggered bit) */
  xEventFunc fn;
  void      *arg;
  int        deleted;         /* marked for deferred removal */
  int        level_triggered; /* 1 = LT mode, 0 = ET mode (default) */
  xEventMask rearm_mask;      /* poll/WSAPoll interests suspended during dispatch */
#if X_SIMULATION
  xEventMask delivered; /* virtual edge conditions already delivered */
#endif
#ifdef X_HAS_KQUEUE
  int process_id; /* EVFILT_PROC watches use the same deferred removal as fds. */
#endif
};

#ifdef X_HAS_KQUEUE
XCAPI_LOCAL(xEventSource) kq_watch_child(xEventLoop loop, int pid, xEventFunc fn, void *arg);
#endif

/* ───────────────────── Source list (simple dynamic array) ───────────────── */

struct xEventSourceArray_ {
  struct xEventSource_ **items;
  size_t                 len;
  size_t                 cap;
};

static inline void source_array_init(struct xEventSourceArray_ *s) {
  s->items = NULL;
  s->len   = 0;
  s->cap   = 0;
}

static inline int source_array_remove(struct xEventSourceArray_ *s, struct xEventSource_ *src) {
  (void)s;
  /* Mark for deferred removal — the source may still be referenced
   * by pending events in the current dispatch batch. */
  src->deleted = 1;
  return 0;
}

/* Non-inline implementations — see event_private.c */
XCAPI(void)                   source_array_free(struct xEventSourceArray_ *s);
XCAPI(struct xEventSource_ *) source_array_add(struct xEventSourceArray_ *s, int fd,
                                               xEventMask mask, xEventFunc fn, void *arg);
XCAPI(void)                   source_array_sweep(struct xEventSourceArray_ *s);

static inline struct xEventSource_ *source_array_find_fd(struct xEventSourceArray_ *s, int fd) {
  for (size_t i = 0; i < s->len; i++) {
    if (s->items[i]->fd == fd) return s->items[i];
  }
  return NULL;
}

/* ───────────────────── Builtin timer entry ───────────────────── */

#define TIMER_INVALID_IDX SIZE_MAX
#define TIMER_NS_PER_MS   1000000u

struct xTimer_ {
  uint64_t        deadline_ns;
  xTimerFunc      fn;
  void           *arg;
  xTimerFunc      on_cancel;
  size_t          heap_idx;
  int             ready;
  int             cancel_on_stop;
  struct xTimer_ *next_free;
  xEventLoop      loop;
  xList           ready_node;
  uint64_t        repeat_ns;
  uintptr_t       handle_id;
#if X_SIMULATION
  uint64_t ordinal;
#endif
  xList           registry_node;
};

static inline uint64_t timer_add_ns(uint64_t base_ns, uint64_t delay_ns) {
  return delay_ns > UINT64_MAX - base_ns ? UINT64_MAX : base_ns + delay_ns;
}

/* Round only the remaining wait up to a poll tick, even at UINT64_MAX. */
static inline int timer_timeout_ms(uint64_t deadline_ns, uint64_t now_ns) {
  if (deadline_ns <= now_ns) return 0;
  uint64_t wait_ms = 1 + (deadline_ns - now_ns - 1) / TIMER_NS_PER_MS;
  return wait_ms > INT_MAX ? INT_MAX : (int)wait_ms;
}

static inline uintptr_t loop_thread_id(void) {
#ifdef _WIN32
  return (uintptr_t)GetCurrentThreadId();
#else
  return (uintptr_t)pthread_self();
#endif
}

/* Defined in event_timer.c. Removes an active slot from the process-wide
 * handle registry before its storage can be recycled or freed. */
XCAPI_LOCAL(void) timer_unregister(struct xTimer_ *timer);

static inline int timer_cmp(const void *a, const void *b) {
  const struct xTimer_ *ta = (const struct xTimer_ *)a;
  const struct xTimer_ *tb = (const struct xTimer_ *)b;
  if (ta->deadline_ns < tb->deadline_ns) return -1;
  if (ta->deadline_ns > tb->deadline_ns) return 1;
#if X_SIMULATION
  if (ta->ordinal != tb->ordinal) return ta->ordinal < tb->ordinal ? -1 : 1;
#endif
  return 0;
}

static inline void timer_set_idx(void *elem, size_t idx) {
  ((struct xTimer_ *)elem)->heap_idx = idx;
}

/* ───────────────────── Batch limits ───────────────────── */

#define EVENT_READY_BATCH_MAX       16
#define EVENT_READY_BATCH_TARGET_NS 200000u
#define EVENT_READY_IO_TARGET_NS    50000u

/* Maximum number of done-queue items dispatched per iteration.
 * Prevents an unbounded done queue from starving timers and I/O
 * callbacks.  Matches libuv's 8-batch pending-queue limit.
 * Configurable at compile time via -DX_EVENT_DONE_BATCH_MAX=N.
 * Minimum: 4, Maximum: 64. */
#ifndef X_EVENT_DONE_BATCH_MAX
#define X_EVENT_DONE_BATCH_MAX 16
#endif
#if X_EVENT_DONE_BATCH_MAX < 4
#error X_EVENT_DONE_BATCH_MAX must be >= 4
#elif X_EVENT_DONE_BATCH_MAX > 64
#error X_EVENT_DONE_BATCH_MAX must be <= 64
#endif
#define EVENT_DONE_BATCH_MAX X_EVENT_DONE_BATCH_MAX

/* Maximum number of I/O events returned per kevent/epoll/poll call.
 * Configurable at compile time via -DX_EVENT_IO_BATCH_MAX=N.
 * Minimum: 8, Maximum: 64. */
#ifndef X_EVENT_IO_BATCH_MAX
#define X_EVENT_IO_BATCH_MAX 64
#endif
#if X_EVENT_IO_BATCH_MAX < 8
#error X_EVENT_IO_BATCH_MAX must be >= 8
#elif X_EVENT_IO_BATCH_MAX > 64
#error X_EVENT_IO_BATCH_MAX must be <= 64
#endif

/* ───────────────────── Offload work item ───────────────────── */

struct xWork_ {
  xMpsc     mpsc;    /* intrusive MPSC queue node                */
  xTaskFunc work_fn; /* NULL for xEventLoopPost                  */
  union {
    xWorkDoneFunc      done_fn;
    xEventLoopPostFunc post_fn;
  };
  xWorkCancelFunc on_cancel;
  void           *arg;
  union {
    void              *result;      /* offload work result, work_fn != NULL */
    xEventLoopPostFunc post_cancel; /* cleanup for managed posts, work_fn == NULL */
  };
  xEventLoop      loop; /* immutable while the handle is live */

  /* Protected by the loop's work_lock once submitted. */
  xTask task; /* available for cancellation until the worker finishes */
  int   finished;
  enum {
    WORK_ACTIVE,
    WORK_CANCELLED,
    WORK_DISPATCHING
  } state;
  struct xWork_ *next_free; /* freelist link (when on the pool) */
#if X_TRACING
  xTraceContext trace;
  uint64_t      trace_subject;
#endif
};

/* ───────────────────── Loop base ───────────────────── */

struct xTestClock_ {
  uint64_t now_ns; /* Single writer. Cleanup can read it from another thread. */
#if X_SIMULATION
  bool     simulated;
  uint64_t wake_order; /* Shared by the world's loops and late notifications. */
#endif
};

struct xEventLoop_ {
  const struct xEventBackend_ *backend;
#if X_SIMULATION
  struct xSim_ *simulation;
  uint64_t      timer_sequence;
  uint64_t      post_sequence;
  uint64_t      pinned_sequence;
#endif
  int                          closing;        /* reject submissions during teardown */
  int                          active_handles; /* ref-count: fds + timers + pending work */
  char                         name[16];       /* thread name, from xEventLoopConf */

  struct xEventSourceArray_ sources;
  /* The polling frame lends its batch to nested runs until it is exhausted.
   * Advance the cursor before invoking any callback, including a wake. */
  struct xPollEvent_ *next_event;
  int                 events_left;
  int                 wake_received; /* loop thread only */
#ifdef _WIN32
  HANDLE wake_event; /* manual-reset event for loop wakeup */
#else
  int wake_rfd; /* read end of wake pipe  */
  int wake_wfd; /* write end of wake pipe */
#endif

  /* Offload done queue (lock-free MPSC) */
  xMpsc *done_head;
  xMpsc *done_tail;
  int    inflight;    /* offloads awaiting publication to the done queue */
  int    work_wakers; /* publishers that may still be waking the loop */

  /* Builtin timer heap */
  struct xTestClock_ *test_clock;
  xHeap               timer_heap;
  uintptr_t           timer_owner;  /* thread driving the heap, read by cross-thread stops */
  unsigned            timer_bucket; /* owner-local cursor into the handle registry */
  xList               ready_timers;
  int                 stopped;

  /* Timer struct freelist (single-threaded) */
  struct xTimer_ *timer_free;  /* singly-linked freelist head */
  size_t          timer_nfree; /* current freelist length     */

#define TIMER_POOL_MAX 256 /* max cached timer structs    */

  /* Default task group for offload (may be NULL) */
  xTaskGroup task_group;

  /* Serializes work slot reuse and the offload task handoff. */
  int            work_lock;
  struct xWork_ *work_freelist;

  /* Wake coalescing: only the first writer performs the syscall */
  int wake_pending;

  /* xEventLoopRun nesting depth (loop thread only). A callback may run
   * the loop again (e.g. an await parking inside an I/O callback); only
   * the outermost run sweeps deleted sources — an inner sweep would free
   * sources the outer dispatch still holds in its event batch — and only
   * the outermost run consumes the stop flag. */
  int run_depth;

  xEventLoopScheduler scheduler;
  xSchedulerWorker    worker;        /* optional shared scheduler, separate from the public hook */
  struct {
    xMpsc *head;
    xMpsc *tail;
    void  *context;
    void (*destroy)(void *);
    uintptr_t owner;
    int       closed;
    unsigned  turns;
    unsigned  dispatch_depth;
    bool      prefer_shared;
    bool      driving; /* outermost wait belongs to xSchedulerRunPinned */
  } pinned;
  int                 ready_steps;   /* consecutive fast waits since the last I/O poll */
  int                 ready_batch;   /* adaptive limit before the per-turn timer cap */
  bool                ready_growing; /* previous batch had room to grow */
  uint8_t             fast_batches;  /* last eight samples, newest in the low bit */
  uint8_t             slow_batches;
  uint64_t            wait_start_ns; /* first fast wait since the last I/O poll */

  /* Signal watches (indexed by signal number) */
  unsigned             signal_count;
  struct xSignalWatch_ signal_watches[X_SIGNAL_MAX];
};

/* A scheduling hint. Peers may attach or detach at any time. */
XCAPI_LOCAL(bool) scheduler_has_peers(xSchedulerWorker worker);

/* Scheduler registration and backend sleep form a single wake protocol. */
XCAPI_LOCAL(bool) scheduler_prepare_wait(xSchedulerWorker worker, bool may_spin);
XCAPI_LOCAL(void) scheduler_end_wait(xSchedulerWorker worker);
XCAPI_LOCAL(void) scheduler_external_poll(xSchedulerWorker worker);
XCAPI_LOCAL(void) scheduler_destroy_worker(xSchedulerWorker worker);

static inline uint64_t loop_now_ns(const struct xEventLoop_ *loop) {
  return loop->test_clock ? xAtomicLoad(&loop->test_clock->now_ns, xAtomicRelaxed) : xMonoNs();
}

#ifndef _WIN32
/* Backends accepting a timespec can preserve a fractional millisecond.
 * Recheck after parking the worker, keeping the caller's wait as a cap. */
static inline struct timespec loop_poll_interval(struct xEventLoop_ *loop, int timeout_ms) {
  uint64_t ns = (uint64_t)timeout_ms * TIMER_NS_PER_MS;
  if (timeout_ms > 0) {
    const struct xTimer_ *first = (const struct xTimer_ *)xHeapPeek(loop->timer_heap);
    if (first && first->deadline_ns != UINT64_MAX) {
      uint64_t now  = loop_now_ns(loop);
      uint64_t left = first->deadline_ns > now ? first->deadline_ns - now : 0;
      if (left < ns) ns = left;
    }
  }
  struct timespec ts;
  ts.tv_sec  = (time_t)(ns / 1000000000u);
  ts.tv_nsec = (long)(ns % 1000000000u);
  return ts;
}
#endif

static inline bool loop_closing(struct xEventLoop_ *loop) {
  return xAtomicLoad(&loop->closing, xAtomicAcquire) != 0;
}

static inline int loop_init_wake(struct xEventLoop_ *loop) {
#ifdef _WIN32
  loop->wake_event = CreateEventW(NULL, TRUE, FALSE, NULL);
  return loop->wake_event ? 0 : -1;
#else
  int fds[2];
  if (pipe(fds) != 0) return -1;
  /* Set read end to non-blocking so loop_drain_wake never blocks. */
  if (fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK) < 0) {
    close(fds[0]);
    close(fds[1]);
    return -1;
  }
  loop->wake_rfd = fds[0];
  loop->wake_wfd = fds[1];
  return 0;
#endif
}

static inline void loop_close_wake(struct xEventLoop_ *loop) {
#ifdef _WIN32
  if (loop->wake_event) CloseHandle(loop->wake_event);
#else
  if (loop->wake_rfd >= 0) close(loop->wake_rfd);
  if (loop->wake_wfd >= 0) close(loop->wake_wfd);
#endif
}

/* ───────────────────── Timer pool helpers ───────────────────── */

/*
 * Allocate a timer struct, preferring the freelist over malloc.
 * Must be called from the event loop thread.
 */
static inline struct xTimer_ *timer_alloc(struct xEventLoop_ *loop) {
  struct xTimer_ *t = loop->timer_free;
  if (t) {
    loop->timer_free = t->next_free;
    loop->timer_nfree--;
    memset(t, 0, sizeof(*t));
    return t;
  }
  return (struct xTimer_ *)calloc(1, sizeof(struct xTimer_));
}

/*
 * Return a timer struct to the freelist (or free it if pool is full).
 * Must be called from the event loop thread.
 */
static inline void timer_free(struct xEventLoop_ *loop, struct xTimer_ *t) {
  timer_unregister(t);
  loop->active_handles--;

  if (loop->timer_nfree < TIMER_POOL_MAX) {
    t->next_free     = loop->timer_free;
    loop->timer_free = t;
    loop->timer_nfree++;
  } else {
    free(t);
  }
}

/* Drain the freelist (called during destroy, no lock needed). */
static inline void timer_pool_destroy(struct xEventLoop_ *loop) {
  struct xTimer_ *t = loop->timer_free;
  while (t) {
    struct xTimer_ *next = t->next_free;
    free(t);
    t = next;
  }
  loop->timer_free  = NULL;
  loop->timer_nfree = 0;
}

/* Retire the id before cleanup can release a reference to the timer. */
static inline void timer_cancel(struct xEventLoop_ *loop, struct xTimer_ *timer) {
  xTimerFunc cleanup = timer->on_cancel;
  void      *arg     = timer->arg;
  timer_free(loop, timer);
  if (cleanup) cleanup(arg);
}

/* Destroy all pending timers, including the unprocessed part of a batch. */
static inline void timer_heap_destroy(struct xEventLoop_ *loop) {
  /* Ready-list entries were already popped from the heap. A loop can still
   * reach destroy with siblings left in this list when a callback stops
   * dispatching. Give them the same on_cancel and handle invalidation. */
  while (!xListEmpty(&loop->ready_timers)) {
    struct xTimer_ *timer = xContainerOf(loop->ready_timers.next, struct xTimer_, ready_node);
    xListDel(&timer->ready_node);
    timer->ready = 0;
    timer_cancel(loop, timer);
  }
  while (xHeapSize(loop->timer_heap) > 0) {
    struct xTimer_ *t = (struct xTimer_ *)xHeapPop(loop->timer_heap);
    timer_cancel(loop, t);
  }
}

/* ── Loop state helpers ── */

static inline bool loop_has_io(const struct xEventLoop_ *loop) {
  return loop->sources.len || loop->signal_count;
}

/* The next I/O or signal arrival is unknown. Check more often while
 * CPU-bound tasks keep the loop runnable. Cheap tasks can still batch. */
static inline unsigned loop_ready_interval(const struct xEventLoop_ *loop) {
  return loop_has_io(loop) ? EVENT_READY_IO_TARGET_NS : EVENT_READY_BATCH_TARGET_NS;
}

static inline void loop_sample_ready_batch(struct xEventLoop_ *loop, int steps,
                                           uint64_t elapsed_ns) {
  if (steps <= 0) return;
  /* Reuse the I/O fairness samples. A quick batch can process two full
   * batches' worth of steps in one I/O interval. Ignore isolated cheap
   * callbacks between long computations. */
  bool fast =
    steps >= EVENT_READY_BATCH_MAX / 4 &&
    elapsed_ns <= (uint64_t)steps * EVENT_READY_IO_TARGET_NS / (2 * EVENT_READY_BATCH_MAX);
  bool slow          = elapsed_ns >= EVENT_READY_IO_TARGET_NS;
  loop->fast_batches = (uint8_t)((loop->fast_batches << 1) | fast);
  loop->slow_batches = (uint8_t)((loop->slow_batches << 1) | slow);

  int      current = loop->ready_batch;
  uint64_t target  = (uint64_t)steps * loop_ready_interval(loop);

  /* Estimate how many steps fit, allowing 1/8 overshoot before shrinking.
   * Fast batches avoid division. A single slow step always reduces to one. */
  int next = EVENT_READY_BATCH_MAX;
  if (elapsed_ns >= target) {
    next = 1;
  } else if (elapsed_ns > target / EVENT_READY_BATCH_MAX) {
    next = (int)(target / elapsed_ns);
    if (next < current && elapsed_ns * current <= target + target / 8) next = current;
  }

  /* A single quick I/O callback between slow compute polls must not
   * double the next batch. Require two cheap samples to start growing. */
  bool growing = next > current;
  if (!growing || loop->ready_growing) loop->ready_batch = next > current * 2 ? current * 2 : next;
  loop->ready_growing = growing;
}

static inline bool loop_has_ready_tasks(struct xEventLoop_ *loop) {
  return loop->scheduler.ready && loop->scheduler.ready(loop->scheduler.context);
}

static inline int loop_alive(struct xEventLoop_ *loop) {
  if (loop_has_ready_tasks(loop) || !xListEmpty(&loop->ready_timers)) return 1;
  if (loop->active_handles > 0 || loop->events_left > 0) return 1;
  if (xHeapSize(loop->timer_heap) > 0) return 1;
  if (xAtomicLoad(&loop->inflight, xAtomicAcquire) > 0) return 1;
  /* Atomic load: producers on other threads push to done_head
   * concurrently (xEventLoopPost from any thread). */
  return !xMpscEmpty(&loop->done_head);
}

static inline void loop_sweep(struct xEventLoop_ *loop) {
  source_array_sweep(&loop->sources);
}

/* Non-inline implementations — see event_private.c */
XCAPI(int)  loop_run_timers(struct xEventLoop_ *loop, uint64_t now_ns);
XCAPI(int)  loop_run_done(struct xEventLoop_ *loop, int max_batch);
XCAPI(void) loop_cleanup_done(struct xEventLoop_ *loop);
XCAPI(void) loop_wait_inflight(struct xEventLoop_ *loop);

/* ───────────────────── Wake helpers ───────────────────── */

static inline void loop_drain_wake(struct xEventLoop_ *loop) {
#ifdef _WIN32
  ResetEvent(loop->wake_event);
#else
  char buf[64];
  while (read(loop->wake_rfd, buf, sizeof(buf)) > 0)
    ;
#endif
}

/*
 * Wake coalescing: use an atomic flag so that only the first caller
 * after the loop clears the flag actually performs the wake syscall.
 * Returns 1 if the caller should proceed with the real wake, 0 to skip.
 */
static inline int loop_coalesced_wake(struct xEventLoop_ *loop) {
  return xAtomicXchg(&loop->wake_pending, 1, xAtomicAcqRel) == 0;
}

/*
 * A producer that coalesced its wake into the one just drained will not
 * issue its own syscall. Acquire its publication before reading the queue.
 * Later producers see zero and send another wake. Dispatch happens only
 * after the backend has collected the complete I/O batch.
 */
static inline void loop_record_wake(struct xEventLoop_ *loop) {
  xAtomicXchg(&loop->wake_pending, 0, xAtomicAcqRel);
  loop->wake_received = 1;
}

/* Like xSlabMt, protect the head and its link as a unit. A concurrent
 * pop could otherwise read next_free while a recycled slot is being
 * cleared, or install a stale link after an ABA on the head. */
static inline void event_work_lock(struct xEventLoop_ *loop) {
  for (;;) {
    int expected = 0;
    if (xAtomicCasWeak(&loop->work_lock, &expected, 1, xAtomicAcquire)) return;
    while (xAtomicLoad(&loop->work_lock, xAtomicRelaxed))
      ;
  }
}

static inline void event_work_unlock(struct xEventLoop_ *loop) {
  xAtomicStore(&loop->work_lock, 0, xAtomicRelease);
}

static inline struct xWork_ *event_work_alloc(struct xEventLoop_ *loop) {
  event_work_lock(loop);
  struct xWork_ *w = loop->work_freelist;
  if (w) loop->work_freelist = w->next_free;
  event_work_unlock(loop);

  if (w) {
    memset(w, 0, sizeof(*w));
    return w;
  }
  return (struct xWork_ *)calloc(1, sizeof(struct xWork_));
}

#if X_TRACING
static inline void event_work_trace_drop(struct xWork_ *w) {
  if (w->trace.sink) {
    xTraceContext trace = w->trace;
    w->trace.sink       = NULL;
    w->trace.trace_id   = 0;
    w->trace.span_id    = 0;
    w->trace.task_id    = 0;
    w->trace_subject    = 0;
    xTraceRelease(trace);
  }
}
#endif

static inline void event_work_free(struct xEventLoop_ *loop, struct xWork_ *w) {
#if X_TRACING
  event_work_trace_drop(w);
#endif
  event_work_lock(loop);
  w->next_free        = loop->work_freelist;
  loop->work_freelist = w;
  event_work_unlock(loop);
}

static inline void event_work_pool_destroy(struct xEventLoop_ *loop) {
  struct xWork_ *w = loop->work_freelist;
  while (w) {
    struct xWork_ *next = w->next_free;
    free(w);
    w = next;
  }
  loop->work_freelist = NULL;
}

/* ───────────────────── Poll event (backend → run-loop bridge) ───────────────────── */

#define X_POLL_FD     0
#define X_POLL_SIGNAL 1

struct xPollEvent_ {
  int        type;
  int        fd;
  xEventMask mask;
  void      *user_data;
};

/* poll and WSAPoll emulate edges by suspending interests until the
 * callback drains the fd or explicitly changes the registration. A
 * persistent hangup has no further edge and would keep resetting idle
 * timers if we restored it on every turn. */
static inline void poll_record_fd(struct xPollEvent_ *event, struct xEventSource_ *src,
                                  xEventMask mask, bool terminal) {
  if (!src->level_triggered) {
    src->rearm_mask = terminal ? 0 : src->mask;
    src->mask       = 0;
  }
  event->type      = X_POLL_FD;
  event->fd        = src->fd;
  event->mask      = mask;
  event->user_data = src;
}

/* ───────────────────── Backend vtable ───────────────────── */

struct xEventBackend_ {
  size_t size;
  xErrno (*init)(struct xEventLoop_ *loop);
  void (*destroy)(struct xEventLoop_ *loop);
  int (*poll)(struct xEventLoop_ *loop, struct xPollEvent_ *events, int max_events, int timeout_ms);
  int (*read_drained)(int fd); /* poll/WSAPoll edge emulation only */
  void (*wake)(struct xEventLoop_ *loop);
  int (*fd)(struct xEventLoop_ *loop);
  xErrno (*add)(struct xEventLoop_ *loop, struct xEventSource_ *src);
  xErrno (*mod)(struct xEventLoop_ *loop, struct xEventSource_ *src, xEventMask mask);
  xErrno (*del)(struct xEventLoop_ *loop, struct xEventSource_ *src);
  xErrno (*signal)(struct xEventLoop_ *loop, int signo, xSignalFunc fn);
};

/* Declared by each backend (event_kqueue.c, event_epoll.c, etc.).
 * XCAPI_LOCAL drops the explicit `extern` because the macro expands to
 * `extern ...` itself. */
XCAPI(const struct xEventBackend_) g_kqueue_backend;
XCAPI(const struct xEventBackend_) g_epoll_backend;
XCAPI(const struct xEventBackend_) g_poll_backend;
XCAPI(const struct xEventBackend_) g_wsapoll_backend;

#endif /* XBASE_EVENT_PRIVATE_H */
