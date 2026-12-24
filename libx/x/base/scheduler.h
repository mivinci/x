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

typedef struct xScheduler_       *xScheduler;
typedef struct xSchedulerWorker_ *xSchedulerWorker;
typedef struct xRunnable_        *xRunnable;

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

/** All four operations are thread safe. Late wake and abort are harmless. */
XCAPI(void) xRunnableRetain(xRunnable task);
XCAPI(void) xRunnableRelease(xRunnable task);
XCAPI(void) xRunnableWake(xRunnable task);
XCAPI(void) xRunnableAbort(xRunnable task);

/** Reject future submissions and request abort of all accepted tasks. */
XCAPI(void) xSchedulerStop(xScheduler scheduler);
/** Wait until all finish callbacks return. Returns Busy on a worker thread. */
XCAPI(xErrno) xSchedulerDrain(xScheduler scheduler);

#endif // XBASE_SCHEDULER_H
