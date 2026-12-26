/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * task.h - N:M concurrent task model
 *
 * Provides a lightweight task abstraction where N tasks are multiplexed
 * onto M OS threads managed by a task group (thread pool).
 */

#ifndef XBASE_TASK_H
#define XBASE_TASK_H

#include <stddef.h>

#include <x/base/base.h>
#include <x/base/error.h>

/**
 * @brief Task function signature.
 * @param arg User-provided argument.
 * @return A user-defined result pointer, retrievable via xTaskWait.
 */
typedef void *(*xTaskFunc)(void *arg);

/** Reclaim a queued detached job when its group stops. */
typedef void (*xTaskStopFunc)(void *arg);

/**
 * @brief Opaque handle to a submitted task.
 *
 * Borrowed until group wait or destruction. Finish individual waits
 * and cancellation calls before allowing the group to reclaim handles.
 */
XDEF_HANDLE(xTask);

/**
 * @brief Configuration for creating a task group.
 * @ingroup xTask
 */
XDEF_STRUCT(xTaskGroupConf) {
  size_t nthreads;  /**< Maximum number of worker threads. 0 = unlimited. */
  size_t queue_cap; /**< Waiting jobs beyond worker slots. 0 = unbounded. */
};

/**
 * @brief Opaque handle to a task group (thread pool).
 */
XDEF_HANDLE(xTaskGroup);

/**
 * @brief Create a task group with the given configuration.
 * @ingroup xTask
 * @param conf Configuration. NULL for defaults.
 * @return A new task group, or NULL on failure.
 */
XCAPI(xTaskGroup) xTaskGroupCreate(const xTaskGroupConf *conf);

/**
 * Close admission. Queued detached jobs with an on_stop callback are
 * withdrawn and their callbacks run on the caller outside the queue lock.
 * Other jobs drain normally. Safe to request from a worker.
 */
XCAPI(void) xTaskGroupStop(xTaskGroup g);

/**
 * @brief Destroy a task group.
 *
 * Stops the group and joins its workers. When a worker or stop callback
 * releases the last owner, cleanup follows the last worker and callback.
 * Call once, after all other users have finished accessing the group.
 *
 * @ingroup xTask
 * @param g The task group to destroy.
 */
XCAPI(void) xTaskGroupDestroy(xTaskGroup g);

/**
 * @brief Submit a task to the group for execution.
 * @ingroup xTask
 * @param g The task group.
 * @param fn The function to execute.
 * @param arg The argument passed to fn.
 * @return A task handle, or NULL on failure.
 */
XCAPI(xTask) xTaskSubmit(xTaskGroup g, xTaskFunc fn, void *arg);

/**
 * Submit a job whose slot is recycled automatically. Returns xErrno_Busy
 * on saturation and xErrno_InvalidState after stop. On failure the caller
 * retains arg. On success exactly one of fn, on_stop (if supplied) or a
 * successful xTaskCancel takes ownership of arg.
 *
 * The optional out handle may only be used for cancellation. Synchronize
 * its use with both callbacks, which can run before submission returns.
 * The handle expires on successful cancellation or callback return.
 */
XCAPI(xErrno) xTaskSubmitDetached(xTaskGroup g, xTaskFunc fn, xTaskStopFunc on_stop, void *arg,
                                  xTask *out);

/** True while the calling thread is a task group worker, including xWorkSubmit jobs. */
XCAPI(bool) xTaskIsWorker(void);

/**
 * @brief Wait for a specific task to complete.
 * @ingroup xTask
 * @param t The task handle.
 * @param result If non-NULL, receives the return value of the task function.
 * @return xErrno_Ok on success, xErrno_Cancelled if the task was cancelled.
 */
XCAPI(xErrno) xTaskWait(xTask t, void **result);

/**
 * @brief Attempt to cancel a queued task.
 *
 * If the task is still waiting, it is removed and the queue slot becomes
 * available immediately. The caller may safely release the task's
 * argument after a successful cancel.
 *
 * If the task is already running or has completed, the cancel fails
 * and xErrno_InProgress is returned.  In that case the caller must call
 * xTaskWait() before releasing the argument of a regular task. A detached
 * job's callback owns its argument in this case.
 *
 * @ingroup xTask
 * @param t The task handle.
 * @return xErrno_Ok if cancelled successfully, xErrno_InProgress if
 *         the task is already running or finished.
 */
XCAPI(xErrno) xTaskCancel(xTask t);

/**
 * @brief Wait for all pending tasks in the group to complete.
 *
 * Multiple threads can wait on the same group. The barrier reclaims
 * completed task handles. Use xTaskWait first for individual results.
 * @ingroup xTask
 * @param g The task group.
 * @return xErrno_Ok on success.
 */
XCAPI(xErrno) xTaskGroupWait(xTaskGroup g);

/**
 * @brief Get the number of worker threads in the group.
 * @ingroup xTask
 * @param g The task group.
 * @return Number of worker threads.
 */
XCAPI(size_t) xTaskGroupThreads(xTaskGroup g);

/**
 * @brief Get the number of pending tasks in the group.
 * @ingroup xTask
 * @param g The task group.
 * @return Number of tasks waiting or running.
 */
XCAPI(size_t) xTaskGroupPending(xTaskGroup g);

/**
 * @brief Get the global shared task group.
 *
 * Returns a lazily-initialized shared task group with default
 * configuration (unlimited threads, no queue cap). The returned
 * group is managed internally and must NOT be passed to
 * xTaskGroupDestroy().
 *
 * @ingroup xTask
 * @return The global task group, or NULL on initialization failure.
 */
XCAPI(xTaskGroup) xTaskGroupGlobal(void);

#endif // XBASE_TASK_H
