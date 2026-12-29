/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "flight_recorder.h"

#if X_TRACING

#include "flight_file_private.h"
#include "flight_history_private.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <x/base/atomic.h>
#include <x/base/spinlock_private.h>
#include <x/base/thread.h>
#include <x/base/time.h>
#include <x/base/trace_private.h>

#define NS_PER_MS UINT64_C(1000000)
#define NS_PER_US UINT64_C(1000)

/* Match overlapping polls and multiplexed HTTP requests without growing
 * a table on a producer thread. Only timed triggers need this storage. */
enum {
  CLOCK_BUCKETS = 256,
  CLOCK_WAYS    = 4
};
enum {
  RECORDING,
  FORWARD_ONLY,
  STOPPED
};

struct Start {
  uint64_t   id, at;
  xTraceKind kind;
};

struct Clocks {
  xSpinLock    gate;
  struct Start entries[CLOCK_WAYS];
  uint64_t     misses;
};

struct Waiter {
  struct Waiter *next;
  xTraceDoneFunc done;
  void          *arg;
};

struct Capture {
  xFlightSnapshotInfo info;
  xFlightChar        *path;
  xFlightDoneFunc     done;
  void               *arg;
  bool                collecting;
};

struct Recorder {
  struct xTraceSink_ sink;
  int                refs;
  int                mode;
  xTraceContext      downstream;
  xFlightHistory     history;
  xFlightFiles       files;
  xFlightOptions     config;
  struct Clocks     *clocks;

  /* Only triggers and control calls use this mutex. Neither encoding nor
   * user callbacks run under it. One detached exporter holds its own ref. */
  xMutex         mutex;
  xCond          cond;
  bool           started;
  uint64_t       next_trigger;
  int            last_error;
  xFlightStats   stats;
  struct Capture job;
  struct Waiter *first, *last;
  /* The export thread retains the recorder throughout each encode. */
  char service[];
};

static void retain(xTraceSink sink) {
  struct Recorder *recorder = (struct Recorder *)sink;
  xAtomicAdd(&recorder->refs, 1, xAtomicRelaxed);
}

static void release(xTraceSink sink) {
  struct Recorder *recorder = (struct Recorder *)sink;
  if (xAtomicSub(&recorder->refs, 1, xAtomicAcqRel) != 0) return;
  xTraceRelease(recorder->downstream);
  free(recorder->clocks);
  xFlightHistoryDestroy(recorder->history);
  xFlightFilesDestroy(recorder->files);
  xCondDestroy(&recorder->cond);
  xMutexDestroy(&recorder->mutex);
  free(recorder);
}

static uint64_t after_ms(uint64_t now, uint64_t ms) {
  return ms > (UINT64_MAX - now) / NS_PER_MS ? UINT64_MAX : now + ms * NS_PER_MS;
}

/* The cutoff belongs to the caller, even if the exporter runs much later. */
static void capture(struct Recorder *recorder, struct Capture job) {
  job.info.sample_rate = recorder->config.sample_rate;
  if (job.info.trigger != xFlightTrigger_Manual) {
    job.info.end_ns = after_ms(job.info.trigger_ns, recorder->config.post_trigger_ms);
    job.collecting  = recorder->config.post_trigger_ms != 0;
  }
  if (job.collecting) {
    xFlightHistoryPin(recorder->history);
  } else {
    xFlightHistoryFreeze(recorder->history, &job.info);
  }
  recorder->job        = job;
  recorder->stats.busy = true;
  xCondSignal(&recorder->cond);
}

static void trigger(struct Recorder *recorder, const xTraceRecord *r, xFlightTrigger kind,
                    uint64_t duration) {
  xMutexLock(&recorder->mutex);
  if (recorder->stats.busy || r->timestamp_ns < recorder->next_trigger ||
      xAtomicLoad(&recorder->mode, xAtomicAcquire) != RECORDING) {
    ++recorder->stats.suppressed;
  } else {
    struct Capture job     = {0};
    job.info.trigger       = kind;
    job.info.trigger_ns    = r->timestamp_ns;
    job.info.subject       = r->subject;
    job.info.duration_ns   = duration;
    recorder->next_trigger = after_ms(r->timestamp_ns, recorder->config.cooldown_ms);
    capture(recorder, job);
  }
  xMutexUnlock(&recorder->mutex);
}

static void timed_event(struct Recorder *recorder, const xTraceRecord *r, xTraceKind begin,
                        xFlightTrigger kind, uint64_t threshold) {
  if (!threshold) return;
  uint64_t id = r->subject ? r->subject : r->task_id;
  if (!id) id = r->thread_id;
  struct Clocks *clocks   = &recorder->clocks[id % CLOCK_BUCKETS];
  uint64_t       duration = 0;
  xSpinLockAcquire(&clocks->gate);
  struct Start *slot = clocks->entries;
  for (size_t i = 0; i < CLOCK_WAYS; ++i) {
    struct Start *entry = &clocks->entries[i];
    if (entry->kind == begin && entry->id == id) {
      slot = entry;
      break;
    }
    if (entry->at < slot->at) slot = entry;
  }
  if (r->kind == begin) {
    *slot = (struct Start){id, r->timestamp_ns, begin};
  } else if (slot->kind == begin && slot->id == id) {
    if (r->timestamp_ns >= slot->at) duration = r->timestamp_ns - slot->at;
    *slot = (struct Start){0};
  } else {
    ++clocks->misses;
  }
  xSpinLockRelease(&clocks->gate);
  if (duration >= threshold) trigger(recorder, r, kind, duration);
}

static void record_with_operation(xTraceSink sink, const xTraceRecord *r, const char *operation,
                                  size_t size) {
  struct Recorder *recorder = (struct Recorder *)sink;
  int              mode     = xAtomicLoad(&recorder->mode, xAtomicAcquire);
  if (mode == STOPPED) return;
  xTraceSink downstream = recorder->downstream.sink;
  if (xTraceSinkAccepts(downstream, r->kind)) downstream->record(downstream, r);
  if (mode == FORWARD_ONLY) return;

  const xFlightOptions *config = &recorder->config;
  if (config->sample_rate < 1.0) {
    uint64_t id = r->trace_id ? r->trace_id : (r->task_id ? r->task_id : r->subject);
    if (!xTraceSample(id, config->sample_rate)) return;
  }
  if (!xFlightHistoryWriteOperation(recorder->history, r, operation, size)) return;
  if (!recorder->clocks && !config->timer_late_us) return;
  switch (r->kind) {
  case xTraceKind_TaskPollBegin:
  case xTraceKind_TaskPollEnd:
    timed_event(recorder, r, xTraceKind_TaskPollBegin, xFlightTrigger_SlowPoll,
                config->slow_poll_us * NS_PER_US);
    break;
  case xTraceKind_HttpRequestBegin:
  case xTraceKind_HttpRequestEnd:
    timed_event(recorder, r, xTraceKind_HttpRequestBegin, xFlightTrigger_SlowRequest,
                config->slow_request_ms * NS_PER_MS);
    break;
  case xTraceKind_HttpResponseBegin:
  case xTraceKind_HttpResponseEnd:
    timed_event(recorder, r, xTraceKind_HttpResponseBegin, xFlightTrigger_SlowRequest,
                config->slow_request_ms * NS_PER_MS);
    break;
  case xTraceKind_ServiceBegin:
  case xTraceKind_ServiceEnd:
    timed_event(recorder, r, xTraceKind_ServiceBegin, xFlightTrigger_SlowRequest,
                config->slow_request_ms * NS_PER_MS);
    break;
  case xTraceKind_TimerFire:
    if (config->timer_late_us && r->value >= config->timer_late_us * NS_PER_US)
      trigger(recorder, r, xFlightTrigger_LateTimer, r->value);
    break;
  default:
    break;
  }
}

static void record(xTraceSink sink, const xTraceRecord *r) {
  record_with_operation(sink, r, NULL, 0);
}

static void finish_window(struct Recorder *recorder, xFlightSnapshotInfo *info) {
  while (xAtomicLoad(&recorder->mode, xAtomicAcquire) == RECORDING) {
    uint64_t now = xMonoNs();
    if (now >= info->end_ns) break;
    uint64_t ms = (info->end_ns - now - 1) / NS_PER_MS + 1;
    if (xCondTimedWait(&recorder->cond, &recorder->mutex, ms > INT_MAX ? INT_MAX : (unsigned)ms) <
        0)
      break;
  }
  xFlightHistoryFreeze(recorder->history, info);
}

static void export_capture(struct Recorder *recorder, struct Capture job) {
  xFlightSnapshot snapshot = NULL;
  int             error =
    xFlightHistoryRead(recorder->history, recorder->config.history_ms * NS_PER_MS, &job.info,
                       recorder->service[0] ? recorder->service : NULL, &snapshot);
  if (!error)
    error = xFlightFilesWrite(recorder->files, job.path, recorder->config.encode, snapshot);
  free(job.path);
  xFlightHistoryThaw(recorder->history, snapshot);

  xMutexLock(&recorder->mutex);
  struct Waiter *waiter = recorder->first;
  recorder->first = recorder->last = NULL;
  recorder->last_error             = error;
  if (error)
    ++recorder->stats.errors;
  else
    ++recorder->stats.snapshots;
  recorder->stats.busy = false;
  xMutexUnlock(&recorder->mutex);

  /* A completion can synchronously start the next snapshot or close the
   * recorder. Its waiters belong to the next job, never to this list. */
  if (job.done) job.done(job.arg, error, &job.info);
  while (waiter) {
    struct Waiter *next = waiter->next;
    waiter->done(waiter->arg, error);
    free(waiter);
    waiter = next;
  }
}

static void *export_main(void *arg) {
  struct Recorder *recorder = arg;
  xMutexLock(&recorder->mutex);
  for (;;) {
    while (!recorder->stats.busy && xAtomicLoad(&recorder->mode, xAtomicAcquire) == RECORDING)
      xCondWait(&recorder->cond, &recorder->mutex);
    if (!recorder->stats.busy) break;

    struct Capture job = recorder->job;
    if (job.collecting) finish_window(recorder, &job.info);
    xMutexUnlock(&recorder->mutex);
    export_capture(recorder, job);
    xMutexLock(&recorder->mutex);
  }
  xMutexUnlock(&recorder->mutex);
  release(&recorder->sink);
  return NULL;
}

/* Start ahead of time for automatic triggers: the sink can be called under
 * scheduler locks. Manual-only recording needs no background thread until
 * the first snapshot. */
static int start_exporter(struct Recorder *recorder) {
  if (recorder->started) return 0;
  xThread thread;
  retain(&recorder->sink);
  int error = xThreadCreate(&thread, export_main, recorder);
  if (error) {
    release(&recorder->sink);
    return error > 0 ? error : EIO;
  }
  recorder->started = true;
  xThreadDetach(thread);
  return 0;
}

int xFlightRecorderOpen(const xFlightOptions *options, xTraceContext downstream,
                        xFlightRecorder *out) {
  return xFlightRecorderOpenNamed(options, downstream, NULL, out);
}

int xFlightRecorderOpenNamed(const xFlightOptions *options, xTraceContext downstream,
                             const char *service, xFlightRecorder *out) {
  if (!out) return EINVAL;
  *out = NULL;
  if (!options || !options->encode || !(options->sample_rate >= 0.0 && options->sample_rate <= 1.0))
    return EINVAL;
  const uint64_t max_delay_ms = (UINT64_MAX - xMonoNs()) / NS_PER_MS;
  if (options->history_ms > UINT64_MAX / NS_PER_MS || options->post_trigger_ms > max_delay_ms ||
      options->cooldown_ms > max_delay_ms || options->slow_poll_us > UINT64_MAX / NS_PER_US ||
      options->slow_request_ms > UINT64_MAX / NS_PER_MS ||
      options->timer_late_us > UINT64_MAX / NS_PER_US)
    return EOVERFLOW;
  bool timed     = options->slow_poll_us || options->slow_request_ms;
  bool automatic = timed || options->timer_late_us;
  if (automatic && (!options->directory || !*options->directory || !options->max_files))
    return EINVAL;

  size_t length = service ? strlen(service) : 0;
  if (length >= SIZE_MAX - sizeof(struct Recorder)) return EOVERFLOW;
  struct Recorder *recorder = calloc(1, sizeof(*recorder) + length + 1);
  if (!recorder) return ENOMEM;
  if (length) memcpy(recorder->service, service, length);
  recorder->config           = *options;
  recorder->config.directory = NULL;
  recorder->sink       = (struct xTraceSink_){retain, release, record, options->sample_rate > 0.0,
                                              record_with_operation};
  recorder->refs       = 1;
  recorder->mode       = RECORDING;
  recorder->downstream = downstream;
  xTraceRetain(downstream);
  xMutexInit(&recorder->mutex);
  xCondInit(&recorder->cond);
  int error = xFlightHistoryOpen(options->capacity_bytes, options->shards, &recorder->history);
  if (error) goto fail;
  if (timed) {
    recorder->clocks = calloc(CLOCK_BUCKETS, sizeof(struct Clocks));
    if (!recorder->clocks) {
      error = ENOMEM;
      goto fail;
    }
  }
  if (automatic) {
    error = xFlightFilesOpen(options->directory, options->max_files, &recorder->files);
    if (error) goto fail;
    error = start_exporter(recorder);
    if (error) goto fail;
  }
  *out = recorder;
  return 0;
fail:
  release(&recorder->sink);
  return error;
}

xTraceContext xFlightRecorderContext(xFlightRecorder handle) {
  struct Recorder *recorder = handle;
  xTraceContext    context  = {0};
  if (recorder) context.sink = &recorder->sink;
  return context;
}

xFlightStats xFlightRecorderGetStats(xFlightRecorder handle) {
  struct Recorder *recorder = handle;
  xFlightStats     stats    = {0};
  if (!recorder) return stats;
  xMutexLock(&recorder->mutex);
  stats = recorder->stats;
  xMutexUnlock(&recorder->mutex);
  xFlightHistoryStats(recorder->history, &stats);
  if (recorder->clocks) {
    for (size_t i = 0; i < CLOCK_BUCKETS; ++i) {
      xSpinLockAcquire(&recorder->clocks[i].gate);
      stats.trigger_misses += recorder->clocks[i].misses;
      xSpinLockRelease(&recorder->clocks[i].gate);
    }
  }
  return stats;
}

int xFlightRecorderSnapshot(xFlightRecorder handle, const xFlightChar *path, xFlightDoneFunc done,
                            void *arg) {
  struct Recorder *recorder = handle;
  if (!recorder || !path || !*path || !done) return EINVAL;
  struct Capture job = {0};
  job.path           = xFlightCopyPath(path);
  if (!job.path) return ENOMEM;
  job.done = done;
  job.arg  = arg;

  int error;
  xMutexLock(&recorder->mutex);
  if (xAtomicLoad(&recorder->mode, xAtomicAcquire) != RECORDING)
    error = EINVAL;
  else if (recorder->stats.busy)
    error = EBUSY;
  else {
    error = start_exporter(recorder);
    if (!error) capture(recorder, job);
  }
  xMutexUnlock(&recorder->mutex);
  if (error) free(job.path);
  return error;
}

void xFlightRecorderFlush(xFlightRecorder handle, bool close, xTraceDoneFunc done, void *arg) {
  struct Recorder *recorder = handle;
  if (!recorder) {
    if (done) done(arg, EINVAL);
    return;
  }
  xMutexLock(&recorder->mutex);
  if (close && xAtomicLoad(&recorder->mode, xAtomicAcquire) == RECORDING) {
    // Closing a recorder handle must leave sibling live layers usable.
    xAtomicStore(&recorder->mode, FORWARD_ONLY, xAtomicRelease);
    xFlightHistoryStop(recorder->history);
    xCondSignal(&recorder->cond);
  }
  int error = recorder->last_error;
  if (done && recorder->stats.busy) {
    struct Waiter *waiter = malloc(sizeof(*waiter));
    if (waiter) {
      *waiter = (struct Waiter){NULL, done, arg};
      if (recorder->last)
        recorder->last->next = waiter;
      else
        recorder->first = waiter;
      recorder->last = waiter;
      done           = NULL;
    } else {
      error = ENOMEM;
    }
  }
  xMutexUnlock(&recorder->mutex);
  if (done) done(arg, error);
}

void xFlightRecorderDestroy(xFlightRecorder handle) {
  struct Recorder *recorder = handle;
  if (!recorder) return;
  xMutexLock(&recorder->mutex);
  if (xAtomicXchg(&recorder->mode, STOPPED, xAtomicAcqRel) == RECORDING)
    xFlightHistoryStop(recorder->history);
  xCondSignal(&recorder->cond);
  xMutexUnlock(&recorder->mutex);
  release(&recorder->sink);
}

#endif // X_TRACING
