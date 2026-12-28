/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_timer.c - Builtin event loop timer API
 */

#include "event_private.h"

/* ── Handle registry ──
 *
 * Timer slots are pooled and reused, so the slot address cannot be the
 * public handle: a delayed cross-thread stop would otherwise mutate a
 * different timer that occupies the same slot. Handles are process-unique
 * numeric ids instead. The registry maps a live id to its slot while the
 * timer is armed; removal before recycling makes stale stops harmless.
 * Ids are never reused, so even callers holding an old handle only read
 * the registry and never dereference freed slot memory.
 */

#define TIMER_REGISTRY_BUCKETS 256u
#define TIMER_REGISTRY_MASK    (TIMER_REGISTRY_BUCKETS - 1u)

/* Each bucket issues its own generation numbers. The low bits of an id
 * select exactly one lock, so independent loops never need a global lock.
 * Expiry unlinks a known node in O(1), even for very large timer batches. */
struct TimerBucket {
  xList     timers;
  uintptr_t generation;
  int       lock;
};

static struct TimerBucket g_timer_buckets[TIMER_REGISTRY_BUCKETS];

static inline struct TimerBucket *timer_registry_lock(uintptr_t id) {
  struct TimerBucket *bucket = &g_timer_buckets[id & TIMER_REGISTRY_MASK];
  for (;;) {
    int expected = 0;
    if (xAtomicCasWeak(&bucket->lock, &expected, 1, xAtomicAcquire)) return bucket;
  }
}

static inline void timer_registry_unlock(struct TimerBucket *bucket) {
  xAtomicStore(&bucket->lock, 0, xAtomicRelease);
}

static struct xTimer_ *timer_registry_find(struct TimerBucket *bucket, uintptr_t id) {
  if (!bucket->generation) return NULL;
  xList *node;
  xListForEach(node, &bucket->timers) {
    struct xTimer_ *timer = xContainerOf(node, struct xTimer_, registry_node);
    if (timer->handle_id == id) return timer;
  }
  return NULL;
}

void timer_unregister(struct xTimer_ *timer) {
  if (!timer->handle_id) return;
  struct TimerBucket *bucket = timer_registry_lock(timer->handle_id);
  xListDel(&timer->registry_node);
  timer->handle_id = 0;
  timer_registry_unlock(bucket);
}

static uintptr_t timer_register(struct xEventLoop_ *loop, struct xTimer_ *timer) {
  unsigned            index  = loop->timer_bucket++ & TIMER_REGISTRY_MASK;
  struct TimerBucket *bucket = timer_registry_lock(index);
  if (!bucket->generation) xListInit(&bucket->timers);
  if (bucket->generation < UINTPTR_MAX / TIMER_REGISTRY_BUCKETS) {
    timer->handle_id = ++bucket->generation * TIMER_REGISTRY_BUCKETS + index;
    xListAddHead(&bucket->timers, &timer->registry_node);
  }
  timer_registry_unlock(bucket);
  return timer->handle_id;
}

static uint64_t timer_interval_ns(uint64_t ms) {
  return ms > UINT64_MAX / TIMER_NS_PER_MS ? UINT64_MAX : ms * TIMER_NS_PER_MS;
}

static xTimer submit_timer(struct xEventLoop_ *loop, xTimerFunc fn, void *arg, xTimerFunc on_cancel,
                           uint64_t deadline_ns, uint64_t repeat_ms, int cancel_on_stop) {
  if (!loop || !fn || loop_closing(loop)) return NULL;
  struct xTimer_ *t = timer_alloc(loop);
  if (!t) return NULL;
  t->deadline_ns    = deadline_ns;
  t->repeat_ns      = timer_interval_ns(repeat_ms);
  t->fn             = fn;
  t->arg            = arg;
  t->on_cancel      = on_cancel;
  t->cancel_on_stop = cancel_on_stop;
  t->heap_idx       = TIMER_INVALID_IDX;
  t->ready          = 0;
  t->loop           = loop;
#if X_SIMULATION
  if (loop->simulation) t->ordinal = ++loop->timer_sequence;
#endif
  /* Initial setup may precede handing the loop to its driver. */
  if (!loop->run_depth) xAtomicStore(&loop->timer_owner, loop_thread_id(), xAtomicRelease);

  loop->active_handles++;
  if (xHeapPush(loop->timer_heap, t) != xErrno_Ok) {
    timer_free(loop, t);
    return NULL;
  }
  uintptr_t id = timer_register(loop, t);
  if (!id) {
    xHeapRemove(loop->timer_heap, t->heap_idx);
    t->heap_idx = TIMER_INVALID_IDX;
    timer_free(loop, t);
    return NULL;
  }
  /* Managed timers are scheduled by the owner, which computes the next
   * deadline before polling. Preserve the legacy start wake and notify
   * embedders that may already be polling the backend descriptor. */
  if (!cancel_on_stop || loop->scheduler.external_poll) xEventLoopWake(loop);
  return (xTimer)id;
}

static xTimer start_timer(xTimerFunc fn, void *arg, xTimerFunc on_cancel, uint64_t timeout_ms,
                          uint64_t repeat_ms, int cancel_on_stop) {
  struct xEventLoop_ *loop = xEventLoopCurrent();
  if (!loop) return NULL;
  uint64_t deadline = timer_add_ns(loop_now_ns(loop), timer_interval_ns(timeout_ms));
  return submit_timer(loop, fn, arg, on_cancel, deadline, repeat_ms, cancel_on_stop);
}

xTimer xTimerStart(xTimerFunc fn, void *arg, xTimerFunc on_cancel, uint64_t timeout_ms,
                   uint64_t repeat_ms) {
  return start_timer(fn, arg, on_cancel, timeout_ms, repeat_ms, 0);
}

xTimer xTimerStartManaged(xTimerFunc fn, void *arg, xTimerFunc on_cancel, uint64_t timeout_ms,
                          uint64_t repeat_ms) {
  return start_timer(fn, arg, on_cancel, timeout_ms, repeat_ms, 1);
}

xTimer xTimerStartManagedAt(xTimerFunc fn, void *arg, xTimerFunc on_cancel, uint64_t deadline_ns) {
  return submit_timer(xEventLoopCurrent(), fn, arg, on_cancel, deadline_ns, 0, 1);
}

/* ── Stop ── */

static xErrno timer_stop_slot(struct xTimer_ *timer) {
  struct xEventLoop_ *loop;
  if (!timer) return xErrno_InvalidArg;
  loop = (struct xEventLoop_ *)timer->loop;
  if (timer->ready) {
    xListDel(&timer->ready_node);
    timer->ready = 0;
  } else {
    if (timer->heap_idx == TIMER_INVALID_IDX) return xErrno_InvalidState;
    xHeapRemove(loop->timer_heap, timer->heap_idx);
    timer->heap_idx = TIMER_INVALID_IDX;
  }
  if (timer->cancel_on_stop)
    timer_cancel(loop, timer);
  else
    timer_free(loop, timer);
  return xErrno_Ok;
}

static void timer_stop_post(void *arg) {
  uintptr_t           id     = (uintptr_t)arg;
  struct TimerBucket *bucket = timer_registry_lock(id);
  struct xTimer_     *timer  = timer_registry_find(bucket, id);
  timer_registry_unlock(bucket);
  if (timer) timer_stop_slot(timer);
}

xErrno xTimerStop(xTimer timer_) {
  uintptr_t id = (uintptr_t)timer_;
  if (!id) return xErrno_InvalidArg;

  struct TimerBucket *bucket = timer_registry_lock(id);
  struct xTimer_     *timer  = timer_registry_find(bucket, id);
  if (!timer) {
    timer_registry_unlock(bucket);
    return xErrno_InvalidState;
  }
  xEventLoop          loop  = timer->loop;
  struct xEventLoop_ *owner = (struct xEventLoop_ *)loop;
  bool                remote = xAtomicLoad(&owner->timer_owner, xAtomicAcquire) != loop_thread_id();
#if X_SIMULATION
  if (owner->simulation && owner != xEventLoopCurrent()) remote = true;
#endif
  if (remote) {
    /* Destroy unregisters every timer before closing the backend. Pin
     * the loop across the post, including its final wake syscall. */
    xAtomicFetchAdd(&owner->work_wakers, 1, xAtomicRelaxed);
    timer_registry_unlock(bucket);
    xErrno result = xEventLoopPost(loop, timer_stop_post, (void *)id);
    xAtomicFetchSub(&owner->work_wakers, 1, xAtomicRelease);
    return result;
  }
  timer_registry_unlock(bucket);
  return timer_stop_slot(timer);
}
