/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tracer.c - Bounded native tracing buffer with asynchronous batch delivery.
 */

#include "tracer.h"

#if X_TRACING

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <x/base/atomic.h>
#include <x/base/thread.h>
#include <x/base/trace.h>
#include <x/base/trace_private.h>

#define X_TRACER_BATCH_MAX 64

struct TraceShard {
  int           held;
  xTraceRecord *ring;
  size_t        capacity;
  size_t        head;
  size_t        count;
  uint64_t      enqueued;
  uint64_t      dispatched;
};

struct TraceRequest {
  struct TraceRequest *next;
  xTraceDoneFunc       done;
  void                *arg;
  uint64_t            *boundaries;
};

struct xTracer_ {
  struct xTraceSink_ sink;

  int refs;
  int accepting;
  int stopping;
  int sleeping;
  int destroyed;
  int completing;

  xMutex mutex;
  xCond  cond;

  xThread consumer_thread;
  bool    thread_started;

  struct TraceShard *shards;
  size_t             shard_count;
  size_t             per_shard;

  xTraceRecord *batch;
  size_t        batch_cap;
  size_t        next_shard;

  xTraceBatchFunc consume;
  xTraceDropFunc  drop;
  void           *arg;
  double          sample_rate;

  struct TraceRequest *req_head;
  struct TraceRequest *req_tail;

  uint64_t dropped;
};

typedef struct xTracer_ xTracerCore;

/* A single filter precedes both history and live delivery. Native work
 * can retain this sink after the subscriber itself has been destroyed. */
struct TraceFilter {
  struct xTraceSink_ sink;
  xTraceContext      target;
  int                refs;
  double             rate;
};

static void filter_retain(xTraceSink sink) {
  struct TraceFilter *filter = (struct TraceFilter *)sink;
  xAtomicAdd(&filter->refs, 1, xAtomicRelaxed);
}

static void filter_release(xTraceSink sink) {
  struct TraceFilter *filter = (struct TraceFilter *)sink;
  if (xAtomicSub(&filter->refs, 1, xAtomicAcqRel)) return;
  xTraceRelease(filter->target);
  free(filter);
}

static void filter_span(xTraceSink sink, const xTraceRecord *record, const char *label,
                        size_t size) {
  struct TraceFilter *filter = (struct TraceFilter *)sink;
  uint64_t            id =
    record->trace_id ? record->trace_id : (record->task_id ? record->task_id : record->subject);
  if (!xTraceSample(id, filter->rate)) return;
  xTraceSink target = filter->target.sink;
  if (label && target->span_begin)
    target->span_begin(target, record, label, size);
  else
    target->record(target, record);
}

static void filter_record(xTraceSink sink, const xTraceRecord *record) {
  filter_span(sink, record, NULL, 0);
}

int xTraceFilterOpen(xTraceContext source, double rate, xTraceContext *out) {
  if (!out) return EINVAL;
  *out = (xTraceContext){0};
  if (!(rate >= 0.0 && rate <= 1.0)) return EINVAL;
  if (!source.sink || rate == 0.0) return 0;
  if (rate == 1.0) {
    xTraceRetain(source);
    *out = source;
    return 0;
  }
  struct TraceFilter *filter = calloc(1, sizeof(*filter));
  if (!filter) return ENOMEM;
  filter->sink.retain     = filter_retain;
  filter->sink.release    = filter_release;
  filter->sink.record     = filter_record;
  filter->sink.span_begin = filter_span;
  filter->sink.details    = source.sink->details;
  filter->target          = source;
  filter->refs            = 1;
  filter->rate            = rate;
  xTraceRetain(source);
  *out      = source;
  out->sink = &filter->sink;
  return 0;
}

#if defined(_MSC_VER)
static __declspec(thread) xTracerCore *tl_consumer_tracer;
#else
static __thread xTracerCore *tl_consumer_tracer;
#endif

/* ───────────────── Atomic and locking helpers ───────────────── */

static void shard_lock(struct TraceShard *shard) {
  for (;;) {
    int expected = 0;
    if (xAtomicCasWeak(&shard->held, &expected, 1, xAtomicAcquire)) return;
    while (xAtomicLoad(&shard->held, xAtomicRelaxed)) {}
  }
}

static void shard_unlock(struct TraceShard *shard) {
  xAtomicStore(&shard->held, 0, xAtomicRelease);
}

static void atomic_saturating_increment_u64(uint64_t *counter) {
  uint64_t old = xAtomicLoad(counter, xAtomicRelaxed);
  for (;;) {
    if (old == UINT64_MAX) return;
    uint64_t next = old + 1;
#if defined(__GNUC__) || defined(__clang__)
    if (__atomic_compare_exchange_n(counter, &old, next, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      return;
#elif defined(_MSC_VER)
    uint64_t previous = (uint64_t)_InterlockedCompareExchange64((volatile __int64 *)counter,
                                                                (__int64)next, (__int64)old);
    if (previous == old) return;
    old = previous;
#else
#error "Unsupported compiler for tracing counters"
#endif
  }
}

/* Wrap-safe comparison for per-shard enqueue/dispatch watermarks. */
static bool sequence_reached(uint64_t dispatched, uint64_t target) {
  return (int64_t)(target - dispatched) <= 0;
}

/* ───────────────── Core lifetime ───────────────── */

static void tracer_free_unstarted(xTracerCore *tracer) {
  size_t i;
  if (tracer->shards) {
    for (i = 0; i < tracer->shard_count; i++)
      free(tracer->shards[i].ring);
    free(tracer->shards);
  }
  free(tracer->batch);
  xCondDestroy(&tracer->cond);
  xMutexDestroy(&tracer->mutex);
  free(tracer);
}

static void tracer_release_ref(xTracerCore *tracer) {
  if (xAtomicSub(&tracer->refs, 1, xAtomicAcqRel) != 0) return;
  tracer_free_unstarted(tracer);
}

static bool tracer_retain_ref(xTracerCore *tracer) {
  int refs = xAtomicLoad(&tracer->refs, xAtomicAcquire);
  for (;;) {
    if (refs <= 0) return false;
    int next = refs + 1;
    if (xAtomicCasStrong(&tracer->refs, &refs, next, xAtomicRelaxed)) return true;
  }
}

/* ───────────────── Sink callbacks ───────────────── */

static void tracer_sink_retain(xTraceSink sink) {
  xTracerCore *tracer = (xTracerCore *)sink;
  (void)tracer_retain_ref(tracer);
}

static void tracer_sink_release(xTraceSink sink) {
  xTracerCore *tracer = (xTracerCore *)sink;
  tracer_release_ref(tracer);
}

static void tracer_wake_waiting(xTracerCore *tracer) {
  if (!xAtomicLoad(&tracer->sleeping, xAtomicAcquire)) return;
  xMutexLock(&tracer->mutex);
  if (xAtomicLoad(&tracer->sleeping, xAtomicRelaxed)) {
    xAtomicStore(&tracer->sleeping, 0, xAtomicRelease);
    xCondSignal(&tracer->cond);
  }
  xMutexUnlock(&tracer->mutex);
}

static void tracer_wake_locked(xTracerCore *tracer) {
  if (xAtomicLoad(&tracer->sleeping, xAtomicRelaxed)) {
    xAtomicStore(&tracer->sleeping, 0, xAtomicRelease);
    xCondSignal(&tracer->cond);
  }
}

static void tracer_sink_record(xTraceSink sink, const xTraceRecord *record) {
  xTracerCore *tracer = (xTracerCore *)sink;
  if (!xAtomicLoad(&tracer->accepting, xAtomicAcquire)) return;
  if (tracer->sample_rate < 1.0) {
    const uint64_t sample_id = record->trace_id != 0
                                 ? record->trace_id
                                 : (record->task_id != 0 ? record->task_id : record->subject);
    if (!xTraceSample(sample_id, tracer->sample_rate)) return;
  }

  size_t shard_index;
  if (record->thread_id == 0)
    shard_index = 0;
  else
    shard_index = (size_t)((record->thread_id - 1) % tracer->shard_count);

  struct TraceShard *shard = &tracer->shards[shard_index];
  shard_lock(shard);

  if (!xAtomicLoad(&tracer->accepting, xAtomicAcquire)) {
    shard_unlock(shard);
    return;
  }

  if (shard->count >= shard->capacity) {
    shard_unlock(shard);
    atomic_saturating_increment_u64(&tracer->dropped);
    return;
  }

  size_t position = shard->head + shard->count;
  if (position >= shard->capacity) position -= shard->capacity;
  shard->ring[position] = *record;
  shard->count++;
  shard->enqueued++;
  shard_unlock(shard);

  tracer_wake_waiting(tracer);
}

/* ───────────────── Consumer and flush completion ───────────────── */

static size_t tracer_take(xTracerCore *tracer, size_t index, xTraceRecord *batch, size_t limit) {
  struct TraceShard *shard = &tracer->shards[index];

  xMutexLock(&tracer->mutex);
  shard_lock(shard);
  struct TraceRequest *request = tracer->req_head;
  if (request) {
    uint64_t boundary = request->boundaries[index];
    if (sequence_reached(shard->dispatched, boundary)) {
      shard_unlock(shard);
      xMutexUnlock(&tracer->mutex);
      return 0;
    }
    uint64_t remaining = boundary - shard->dispatched;
    if (remaining < (uint64_t)limit) limit = (size_t)remaining;
  }

  size_t count = shard->count;
  if (count == 0) {
    shard_unlock(shard);
    xMutexUnlock(&tracer->mutex);
    return 0;
  }
  if (count > limit) count = limit;

  size_t head = shard->head;
  size_t i;
  for (i = 0; i < count; i++) {
    batch[i] = shard->ring[head];
    head++;
    if (head == shard->capacity) head = 0;
  }
  shard->head = head;
  shard->count -= count;
  shard_unlock(shard);
  xMutexUnlock(&tracer->mutex);
  return count;
}

static bool tracer_has_pending_records(xTracerCore *tracer) {
  size_t i;
  for (i = 0; i < tracer->shard_count; i++) {
    struct TraceShard *shard = &tracer->shards[i];
    shard_lock(shard);
    bool pending = shard->count != 0;
    shard_unlock(shard);
    if (pending) return true;
  }
  return false;
}

static bool tracer_has_requests(xTracerCore *tracer) {
  xMutexLock(&tracer->mutex);
  bool pending = tracer->req_head != NULL;
  xMutexUnlock(&tracer->mutex);
  return pending;
}

static bool tracer_request_done(xTracerCore *tracer, const struct TraceRequest *request) {
  size_t i;
  for (i = 0; i < tracer->shard_count; i++) {
    struct TraceShard *shard = &tracer->shards[i];
    shard_lock(shard);
    bool reached = sequence_reached(shard->dispatched, request->boundaries[i]);
    shard_unlock(shard);
    if (!reached) return false;
  }
  return true;
}

/*
 * Dispatch completed requests one at a time in FIFO order.  While a callback
 * is running completing is set so a reentrant or concurrent flush queues
 * behind it instead of completing ahead of older callbacks.
 */
static void tracer_complete_requests(xTracerCore *tracer) {
  for (;;) {
    struct TraceRequest *request = NULL;
    xMutexLock(&tracer->mutex);
    if (!tracer->completing && tracer->req_head && tracer_request_done(tracer, tracer->req_head)) {
      request          = tracer->req_head;
      tracer->req_head = request->next;
      if (!tracer->req_head) tracer->req_tail = NULL;
      request->next      = NULL;
      tracer->completing = 1;
    }
    xMutexUnlock(&tracer->mutex);
    if (!request) return;

    xTraceDoneFunc done = request->done;
    void          *arg  = request->arg;
    free(request->boundaries);
    free(request);
    if (done) done(arg, 0);
    xMutexLock(&tracer->mutex);
    tracer->completing = 0;
    xMutexUnlock(&tracer->mutex);
  }
}

static void tracer_consumer_sleep(xTracerCore *tracer) {
  xMutexLock(&tracer->mutex);
  for (;;) {
    if (xAtomicLoad(&tracer->stopping, xAtomicAcquire) || tracer->req_head ||
        tracer_has_pending_records(tracer))
      break;

    xAtomicStore(&tracer->sleeping, 1, xAtomicRelease);
    if (!xAtomicLoad(&tracer->stopping, xAtomicAcquire) && !tracer->req_head &&
        !tracer_has_pending_records(tracer))
      xCondWait(&tracer->cond, &tracer->mutex);
    xAtomicStore(&tracer->sleeping, 0, xAtomicRelease);
  }
  xMutexUnlock(&tracer->mutex);
}

static void *tracer_consumer_main(void *arg) {
  xTracerCore *tracer = (xTracerCore *)arg;
  tl_consumer_tracer  = tracer;

  for (;;) {
    bool   dispatched_any = false;
    size_t scan;

    for (scan = 0; scan < tracer->shard_count; scan++) {
      size_t index       = tracer->next_shard;
      tracer->next_shard = index + 1;
      if (tracer->next_shard == tracer->shard_count) tracer->next_shard = 0;

      struct TraceShard *shard = &tracer->shards[index];
      size_t             count = tracer_take(tracer, index, tracer->batch, tracer->batch_cap);
      if (count == 0) continue;

      tracer->consume(tracer->arg, tracer->batch, count);

      shard_lock(shard);
      shard->dispatched += count;
      shard_unlock(shard);

      dispatched_any = true;
      tracer_complete_requests(tracer);
    }

    tracer_complete_requests(tracer);

    if (xAtomicLoad(&tracer->stopping, xAtomicAcquire) && !tracer_has_requests(tracer) &&
        !tracer_has_pending_records(tracer))
      break;

    if (dispatched_any || tracer_has_requests(tracer)) continue;

    tracer_consumer_sleep(tracer);
  }

  if (tracer->drop) tracer->drop(tracer->arg);
  tracer_release_ref(tracer);
  return NULL;
}

/* ───────────────── Public API ───────────────── */

int xTracerOpen(size_t shards, size_t per_shard, double sample_rate, xTraceBatchFunc consume,
                void *arg, xTraceDropFunc drop, xTracer *out) {
  if (!out) return EINVAL;
  *out = NULL;
  if (!consume || shards == 0 || per_shard == 0) return EINVAL;
  if (!(sample_rate >= 0.0 && sample_rate <= 1.0)) return EINVAL;

  if (shards > SIZE_MAX / sizeof(struct TraceShard)) return EOVERFLOW;
  if (per_shard > SIZE_MAX / sizeof(xTraceRecord)) return EOVERFLOW;
  if (shards > SIZE_MAX / per_shard) return EOVERFLOW;

  xTracerCore *tracer = calloc(1, sizeof(*tracer));
  if (!tracer) return ENOMEM;

  xMutexInit(&tracer->mutex);
  xCondInit(&tracer->cond);

  tracer->consume     = consume;
  tracer->arg         = arg;
  tracer->drop        = drop;
  tracer->sample_rate = sample_rate;
  tracer->shard_count = shards;
  tracer->per_shard   = per_shard;
  tracer->batch_cap   = per_shard < X_TRACER_BATCH_MAX ? per_shard : X_TRACER_BATCH_MAX;
  tracer->refs        = 1;
  tracer->accepting   = 1;

  tracer->shards = calloc(shards, sizeof(*tracer->shards));
  if (!tracer->shards) {
    tracer_free_unstarted(tracer);
    return ENOMEM;
  }

  size_t i;
  for (i = 0; i < shards; i++) {
    tracer->shards[i].ring = calloc(per_shard, sizeof(xTraceRecord));
    if (!tracer->shards[i].ring) {
      tracer_free_unstarted(tracer);
      return ENOMEM;
    }
    tracer->shards[i].capacity = per_shard;
  }

  tracer->batch = calloc(tracer->batch_cap, sizeof(xTraceRecord));
  if (!tracer->batch) {
    tracer_free_unstarted(tracer);
    return ENOMEM;
  }

  tracer->sink.retain  = tracer_sink_retain;
  tracer->sink.release = tracer_sink_release;
  tracer->sink.record  = tracer_sink_record;

  tracer->refs     = 2;
  int thread_error = xThreadCreate(&tracer->consumer_thread, tracer_consumer_main, tracer);
  if (thread_error != 0) {
    tracer->refs = 1;
    int err      = errno;
    tracer_free_unstarted(tracer);
    return err ? err : thread_error > 0 ? thread_error : EIO;
  }
  tracer->thread_started = true;

  *out = (xTracer)tracer;
  return 0;
}

xTraceContext xTracerContext(xTracer tracer) {
  xTraceContext context;
  context.sink     = NULL;
  context.trace_id = 0;
  context.span_id  = 0;
  context.task_id  = 0;
  if (tracer) context.sink = &tracer->sink;
  return context;
}

void xTracerFlush(xTracer tracer, xTraceDoneFunc done, void *arg) {
  if (!tracer) {
    if (done) done(arg, EINVAL);
    return;
  }

  size_t    shard_count = tracer->shard_count;
  uint64_t *boundaries  = malloc(shard_count * sizeof(*boundaries));
  if (!boundaries) {
    if (done) done(arg, ENOMEM);
    return;
  }

  xMutexLock(&tracer->mutex);
  bool   all_done = true;
  size_t i;
  for (i = 0; i < shard_count; i++) {
    struct TraceShard *shard = &tracer->shards[i];
    shard_lock(shard);
    boundaries[i] = shard->enqueued;
    if (!sequence_reached(shard->dispatched, boundaries[i])) all_done = false;
    shard_unlock(shard);
  }

  if (tracer->completing || tracer->req_head || !all_done ||
      xAtomicLoad(&tracer->stopping, xAtomicAcquire)) {
    struct TraceRequest *request = malloc(sizeof(*request));
    if (!request) {
      xMutexUnlock(&tracer->mutex);
      free(boundaries);
      if (done) done(arg, ENOMEM);
      return;
    }
    request->next       = NULL;
    request->done       = done;
    request->arg        = arg;
    request->boundaries = boundaries;
    if (tracer->req_tail)
      tracer->req_tail->next = request;
    else
      tracer->req_head = request;
    tracer->req_tail = request;
    tracer_wake_locked(tracer);
    xMutexUnlock(&tracer->mutex);
    return;
  }
  xMutexUnlock(&tracer->mutex);
  free(boundaries);
  if (done) done(arg, 0);
}

uint64_t xTracerDropped(xTracer tracer) {
  if (!tracer) return 0;
  return xAtomicLoad(&tracer->dropped, xAtomicAcquire);
}

void xTracerDestroy(xTracer tracer) {
  if (!tracer) return;

  int expected = 0;
  if (!xAtomicCasStrong(&tracer->destroyed, &expected, 1, xAtomicAcqRel)) return;

  /* Synchronize with producers per shard: a producer that still observes an
   * active sink must complete its enqueue before this sweep can pass that
   * shard, and every producer arriving after the sweep observes inactive. */
  size_t i;
  xAtomicStore(&tracer->accepting, 0, xAtomicRelease);
  for (i = 0; i < tracer->shard_count; i++) {
    struct TraceShard *shard = &tracer->shards[i];
    shard_lock(shard);
    shard_unlock(shard);
  }

  xMutexLock(&tracer->mutex);
  xAtomicStore(&tracer->stopping, 1, xAtomicRelease);
  xAtomicStore(&tracer->sleeping, 0, xAtomicRelease);
  xCondBroadcast(&tracer->cond);
  xMutexUnlock(&tracer->mutex);

  bool self = (tl_consumer_tracer == tracer);
  if (!self) {
    xThreadJoin(tracer->consumer_thread);
  } else {
#ifdef _WIN32
    if (tracer->consumer_thread) CloseHandle(tracer->consumer_thread);
#else
    if (tracer->thread_started) pthread_detach(tracer->consumer_thread);
#endif
  }

  tracer_release_ref(tracer);
}

#endif // X_TRACING
