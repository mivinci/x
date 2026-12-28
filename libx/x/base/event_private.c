/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_private.c - Non-inline implementations for event loop internals
 */

#include "event_private.h"

#include <x/base/trace_private.h>

/* ───────────────────── Source array ───────────────────── */

void source_array_free(struct xEventSourceArray_ *s) {
  for (size_t i = 0; i < s->len; i++)
    free(s->items[i]);
  free(s->items);
  s->items = NULL;
  s->len   = 0;
  s->cap   = 0;
}

struct xEventSource_ *source_array_add(struct xEventSourceArray_ *s, int fd, xEventMask mask,
                                       xEventFunc fn, void *arg) {
  if (s->len == s->cap) {
    size_t                 newcap = s->cap ? s->cap * 2 : 16;
    struct xEventSource_ **tmp =
      (struct xEventSource_ **)realloc(s->items, newcap * sizeof(*s->items));
    if (!tmp) return NULL;
    s->items = tmp;
    s->cap   = newcap;
  }
  struct xEventSource_ *src = (struct xEventSource_ *)calloc(1, sizeof(struct xEventSource_));
  if (!src) return NULL;
  src->fd            = fd;
  src->mask          = mask;
  src->fn            = fn;
  src->arg           = arg;
  s->items[s->len++] = src;
  return src;
}

/**
 * @brief Sweep deleted sources after a dispatch batch completes.
 *
 * Must be called at the end of each event loop iteration to actually free
 * sources that were removed during callback dispatch.
 */
void source_array_sweep(struct xEventSourceArray_ *s) {
  size_t i = 0;
  while (i < s->len) {
    if (s->items[i]->deleted) {
      free(s->items[i]);
      s->items[i] = s->items[--s->len];
    } else {
      i++;
    }
  }
}

/* ───────────────────── Timer firing ───────────────────── */

int loop_run_timers(struct xEventLoop_ *loop, uint64_t now_ns) {
  /* Snapshot this turn's deadlines before callbacks can rearm a timer.
   * Sharing the ready list lets a nested run fire or cancel its siblings. */
  while (xHeapSize(loop->timer_heap) > 0) {
    struct xTimer_ *timer = (struct xTimer_ *)xHeapPeek(loop->timer_heap);
    if (timer->deadline_ns > now_ns) break;
    xHeapPop(loop->timer_heap);
    timer->ready    = 1;
    timer->heap_idx = TIMER_INVALID_IDX;
    xListAddTail(&loop->ready_timers, &timer->ready_node);
  }

  int dispatched = 0;
  while (!xListEmpty(&loop->ready_timers)) {
#if X_SIMULATION
    if (loop->simulation && dispatched) break;
#endif
    struct xTimer_ *timer = xContainerOf(loop->ready_timers.next, struct xTimer_, ready_node);
    xListDel(&timer->ready_node);
#if X_TRACING
    /* A preceding timer can advance the clock. Measure at dispatch, not
     * when the ready list was collected, and use the loop's test clock. */
    xTraceContext trace = xTraceCurrent();
    if (trace.sink && trace.sink->details) {
      uint64_t now = loop_now_ns(loop);
      xTraceRecordAt(trace, xTraceKind_TimerFire, timer->handle_id,
                     now > timer->deadline_ns ? now - timer->deadline_ns : 0);
    }
#endif
    xTimerFunc fn  = timer->fn;
    void      *arg = timer->arg;
    if (timer->repeat_ns && now_ns == UINT64_MAX) {
      /* No later tick is representable. Keep this final tick stoppable
       * but off the shared list, so nested runs cannot dispatch it again.
       * The callback may already have stopped or replaced the registration. */
      xTimer id = (xTimer)timer->handle_id;
      xListInit(&timer->ready_node);
      fn(arg);
      xTimerStop(id);
      dispatched++;
      continue;
    }
    timer->ready = 0;
    /* Save fn and arg before recycling: a full pool frees the timer.
     * Repeating timers are back on the heap in time for self-cancellation. */
    if (timer->repeat_ns > 0) {
      timer->deadline_ns = timer_add_ns(timer->deadline_ns, timer->repeat_ns);
      if (xHeapPush(loop->timer_heap, timer) != xErrno_Ok) {
        /* A managed registration owns its argument until cancellation. */
        if (timer->cancel_on_stop) {
          timer_cancel(loop, timer);
          continue;
        }
        timer_free(loop, timer);
      }
    } else {
      timer_free(loop, timer);
    }
    if (loop->worker) xSchedulerRelay(loop->worker);
    fn(arg);
    dispatched++;
  }

  return dispatched;
}

/* ───────────────────── Done queue dispatch ───────────────────── */

/* The MPSC pop already acquired the worker's result. The task group
 * may have reclaimed the underlying xTask before loop dispatch. */
static void offload_dispatch(struct xEventLoop_ *loop, struct xWork_ *w, int destroying) {
#if X_TRACING
  xTraceContext previous = xTraceSwap(w->trace);
#endif
  event_work_lock(loop);
  xWorkDoneFunc callback = destroying || w->state == WORK_CANCELLED ? w->on_cancel : w->done_fn;
  w->state               = WORK_DISPATCHING;
  event_work_unlock(loop);
  if (callback) callback(w->arg, w->result);
#if X_TRACING
  xTraceSwap(previous);
#endif
}

int loop_run_done(struct xEventLoop_ *loop, int max_batch) {
  int dispatched = 0;
  while (max_batch < 0 || dispatched < max_batch) {
    xMpsc *node = xMpscPop(&loop->done_head, &loop->done_tail);
    if (!node) break;
    struct xWork_ *w = xContainerOf(node, struct xWork_, mpsc);
    if (loop->worker) xSchedulerRelay(loop->worker);
    if (w->work_fn) {
      offload_dispatch(loop, w, 0);
    } else {
      w->post_fn(w->arg);
    }
    event_work_free(loop, w);
    dispatched++;
  }
  return dispatched;
}

/* Both the in-flight drain and the final destroy pass cancel pending
 * offloads and managed posts exactly once. Plain posts have no cleanup. */
void loop_cleanup_done(struct xEventLoop_ *loop) {
  xMpsc *node;
  while ((node = xMpscPop(&loop->done_head, &loop->done_tail)) != NULL) {
    struct xWork_ *w = xContainerOf(node, struct xWork_, mpsc);
    if (w->work_fn) {
      offload_dispatch(loop, w, 1);
    } else if (w->post_cancel) {
      w->post_cancel(w->arg);
    }
#if X_TRACING
    event_work_trace_drop(w);
#endif
    free(w);
  }
}

/* Each publisher increments work_wakers before releasing inflight.
 * Once both are zero, destruction can drain the last items and close
 * the backend without racing a worker's final xEventLoopWake. */
void loop_wait_inflight(struct xEventLoop_ *loop) {
  while (xAtomicLoad(&loop->inflight, xAtomicAcquire) > 0 ||
         xAtomicLoad(&loop->work_wakers, xAtomicAcquire) > 0) {
    loop_cleanup_done(loop);
#ifdef _WIN32
    Sleep(0);
#else
    usleep(100);
#endif
  }
}
