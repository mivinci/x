/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * scheduler.h - Cooperative tasks shared by a group of event loops.
 */

#ifndef XBASE_SCHEDULER_H
#define XBASE_SCHEDULER_H

#include <x/base/event.h>
#include <x/base/list.h>
#include <x/base/mpsc.h>
#include <x/base/trace.h>

typedef struct xScheduler_       *xScheduler;
typedef struct xSchedulerWorker_ *xSchedulerWorker;
typedef struct xRunnable_        *xRunnable;
struct xSchedulerShard_;

/** Intrusive, single-use while queued. The owner may reuse or free the node
 * in dispatch. A closing dispatch releases the entry without running work. */
XDEF_STRUCT(xPinnedTask) {
  xMpsc link;
  void (*dispatch)(xPinnedTask *task, bool closing);
};

XDEF_ENUM(xPoll){
  xPoll_Pending, /**< Sleep until notified. A wake during poll is retained. */
  xPoll_Yield,   /**< Requeue at the back, even without a wake. */
  xPoll_Ready,   /**< Complete successfully, including a concurrent abort. */
};

/**
 * The worker exclusively owns the body for one poll. Later polls and finish
 * may run on another worker. Retain self before handing it to a wake source.
 * Callbacks must return normally. Finish runs exactly once, after the last poll.
 */
typedef xPoll (*xPollFunc)(void *body, xRunnable self);
typedef void (*xFinishFunc)(void *body, bool aborted);
typedef void (*xRunnableReclaimFunc)(xRunnable storage);

/**
 * Storage for an embedded runnable. All fields are private to the scheduler.
 * Keep the address stable until the reclaim callback. The layout is the
 * same with tracing enabled or disabled.
 */
typedef struct xRunnable_ {
  xList                    live;
  xMpsc                    ready;
  int                      refs;
  int                      phase;
  struct xSchedulerShard_ *shard;
  xPollFunc                poll;
  xFinishFunc              finish;
  void                    *body;
  xRunnableReclaimFunc     reclaim;
  bool                     linked;
  bool                     repoll;
  unsigned char            short_polls;
  xTraceContext            trace;
#if X_SIMULATION
  xTestClock sim_clock;
  uint64_t   first_poll;
#endif
} xRunnableStorage;

/** Create a scheduler with one owned reference. The caller supplies the threads. */
XCAPI(xScheduler) xSchedulerCreate(void);
XCAPI(void)       xSchedulerRetain(xScheduler scheduler);
XCAPI(void)       xSchedulerRelease(xScheduler scheduler);

/**
 * Attach on the thread driving the current loop. Attaching leaves an existing
 * loop hook available for composition. Install the standard hook separately
 * or call Ready and RunOne from the loop's own hook. One worker per loop.
 * Worker handles are confined to the attaching thread and bound loop.
 */
XCAPI(xErrno) xSchedulerAttach(xScheduler scheduler, xEventLoop loop, xSchedulerWorker *out);
/** Install the standard hook in an empty slot. Returns Busy if occupied. */
XCAPI(xErrno) xSchedulerInstall(xSchedulerWorker worker);

/**
 * Install the loop's pinned FIFO in an empty hook. An attached worker also
 * runs shared work. When peers can steal, pinned producers may run up to
 * eight times before a shared turn. The queue survives worker detach.
 * Install on the current loop. The loop calls destroy(context)
 * before returning undispatched entries with closing=true.
 */
XCAPI(xErrno) xSchedulerInstallPinned(xEventLoop loop, void *context, void (*destroy)(void *));
/**
 * Drive an installed pinned queue and its shared worker until another
 * thread or a callback calls xSchedulerClosePinned(). Call on the owner
 * with the loop current, outside dispatch. An idle worker waits for a wake
 * even when no handles are active. Closing leaves shared work attached.
 */
XCAPI(xErrno) xSchedulerRunPinned(xEventLoop loop);
/** Loop thread only. A different destroy callback or a closing loop returns NULL. */
XCAPI(void *) xSchedulerPinnedContext(xEventLoop loop, void (*destroy)(void *));
/** Any thread. Keep the loop alive through the call. Success transfers the
 * entry to its owner thread. On failure the caller keeps the entry. */
XCAPI(xErrno) xSchedulerPostPinned(xEventLoop loop, xPinnedTask *task);
/** Stop pinned dispatch and reject new entries. An attached worker continues
 * to poll shared tasks. The loop returns pending entries during destruction.
 * Synchronize external producers with loop destruction. */
XCAPI(void) xSchedulerClosePinned(xEventLoop loop);
/**
 * Detach outside a task callback. Remaining local tasks transfer to peers.
 * Returns Busy if this is the last worker and unfinished tasks remain.
 * Destroying the loop also detaches it and aborts work on the last worker.
 */
XCAPI(xErrno) xSchedulerDetach(xSchedulerWorker worker);

/** A readiness hint. Another worker may claim the work first. */
XCAPI(bool) xSchedulerReady(xSchedulerWorker worker);
/**
 * Claim at most one task. Return the number of polls charged to budget
 * (one for an abort without a poll), or zero if no task was claimed.
 * A notified task may continue in place when there is no other work.
 */
XCAPI(int) xSchedulerRunOne(xSchedulerWorker worker, int budget);
/** Pass a shared wake on before dispatching loop-local work in a custom hook. */
XCAPI(void) xSchedulerRelay(xSchedulerWorker worker);

/**
 * On success the scheduler takes ownership of body and returns one owned
 * reference in out. A worker may already have finished when this returns.
 * On failure the caller retains body. Submission requires an attached worker.
 */
XCAPI(xErrno) xSchedulerSubmit(xScheduler scheduler, xPollFunc poll, xFinishFunc finish, void *body,
                               xRunnable *out);

/**
 * Submit using caller-provided storage. The same body ownership and early
 * completion rules as xSchedulerSubmit apply. On success storage is also
 * the caller's owned xRunnable reference. Release it with xRunnableRelease.
 * The last release calls reclaim(storage) once, on the releasing thread,
 * after finish returns. Only then may the caller free or reuse storage.
 * On failure the caller retains body and storage and no callback runs.
 */
XCAPI(xErrno) xSchedulerSubmitInPlace(xScheduler scheduler, xRunnableStorage *storage,
                                      xPollFunc poll, xFinishFunc finish, void *body,
                                      xRunnableReclaimFunc reclaim);

#if X_TRACING
/** Like xSchedulerSubmitInPlace, with an explicit child binding. The
 * submitting context supplies the parent task ID and is never replaced. */
XCAPI(xErrno) xSchedulerSubmitInPlaceTraced(xScheduler scheduler, xRunnableStorage *storage,
                                            xPollFunc poll, xFinishFunc finish, void *body,
                                            xRunnableReclaimFunc reclaim, xTraceContext child);
#endif

/** All four operations are thread safe. Late wake and abort are harmless. */
XCAPI(void) xRunnableRetain(xRunnable task);
XCAPI(void) xRunnableRelease(xRunnable task);
XCAPI(void) xRunnableWake(xRunnable task);
XCAPI(void) xRunnableAbort(xRunnable task);
/** Inside poll only. True for an immediate retry within the same claim. */
XCAPI_INLINE(bool) xRunnableIsRepoll(xRunnable task) {
  return task->repoll;
}
/** Inside poll only. A producer sharing a worker with both slow and fast
 * tasks can voluntarily yield between bursts of ready operations. */
XCAPI_INLINE(bool) xRunnablePrefersShortPoll(xRunnable task) {
  return task->short_polls != 0;
}

/**
 * Close admission without interrupting accepted tasks. Call drained(arg)
 * once after their finish callbacks return, on the closing thread if already
 * empty or on a worker otherwise. The callback runs outside scheduler locks.
 * Keep arg alive until delivery. May be used before or after Stop. Returns
 * Busy on a second registration, including after delivery.
 */
XCAPI(xErrno) xSchedulerClose(xScheduler scheduler, void (*drained)(void *), void *arg);
/** Reject future submissions and request abort of all accepted tasks. */
XCAPI(void) xSchedulerStop(xScheduler scheduler);
/** Wait until all finish callbacks return. Returns Busy on a worker thread. */
XCAPI(xErrno) xSchedulerDrain(xScheduler scheduler);

#endif // XBASE_SCHEDULER_H
