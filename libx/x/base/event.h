/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event.h - Cross-platform event loop (edge-triggered)
 *
 * Provides a thin abstraction over OS-specific I/O multiplexing:
 *
 *   kqueue   (macOS / BSD)   — selected when X_HAS_KQUEUE is defined
 *   epoll    (Linux)         — selected when X_HAS_EPOLL  is defined
 *   poll     (POSIX fallback)— used when neither of the above is available
 *   WSAPoll  (Windows)       — Winsock backend
 *
 * All backends default to edge-triggered mode. Callers must drain the fd
 * completely on each notification or re-arm explicitly.
 */

#ifndef XBASE_EVENT_H
#define XBASE_EVENT_H

#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>
#include <x/base/task.h>
#include <x/base/time.h>

/**
 * @brief Bitmask of I/O events.
 */
XDEF_ENUM(xEventMask){
  xEvent_Read = 1 << 0, xEvent_Write = 1 << 1,
  xEvent_Timeout        = 1 << 2, /* Used by higher-level modules (e.g., xSocket) */
  xEvent_LevelTriggered = 1 << 3, /* Registration flag: use level-triggered
                                     instead of edge-triggered.  Pass this in
                                     the mask to xEventAdd() to get repeated
                                     notifications while the fd remains ready.
                                     Has no effect in the callback mask. */
};

/**
 * @brief Callback invoked when an fd becomes ready.
 * @param fd    The file descriptor that triggered.
 * @param mask  Bitmask of ready events (xEvent_Read / xEvent_Write).
 * @param arg   User-provided argument.
 */
typedef void (*xEventFunc)(int fd, xEventMask mask, void *arg);

/**
 * @brief Opaque handle to an event loop.
 */
XDEF_HANDLE(xEventLoop);

/** A paused loop's monotonic clock, shared with its deadline owners. */
XDEF_HANDLE(xTestClock);

/**
 * @brief Opaque handle to a registered event source.
 *
 * Valid until the source is removed via xEventDel().
 */
XDEF_HANDLE(xEventSource);

/**
 * @brief Opaque handle to a builtin event timer.
 *
 * Valid until a one-shot fires, the timer is stopped, or its loop is destroyed.
 */
XDEF_HANDLE(xTimer);

/**
 * @brief Opaque handle to a submitted offload work item.
 *
 * Borrowed from the current loop. Valid until the loop dispatches the
 * completion or cancellation, even when the corresponding callback is
 * NULL. The loop may immediately reuse the slot for another item.
 */
XDEF_HANDLE(xWork);

/**
 * @brief Callback invoked when a builtin event timer fires.
 * @param arg User-provided argument.
 */
typedef void (*xTimerFunc)(void *arg);

/**
 * @brief Callback invoked when a watched signal is delivered.
 * @param signo The signal number that was caught.
 * @param arg   User-provided argument.
 */
typedef void (*xSignalFunc)(int signo, void *arg);

/** Owned by the subscribing loop until unsubscribe or loop destruction. */
XDEF_HANDLE(xSignalSubscription);

/**
 * @brief Configuration for creating an event loop.
 *
 * Zero-initialize for defaults: no task group, no thread name.
 */
XDEF_STRUCT(xEventLoopConf) {
  xTaskGroup  group; /**< Default task group for offload, or NULL            */
  const char *name;  /**< Thread name (max 15 chars, truncated), NULL = no-op */
};

/**
 * @brief Create an event loop with configuration.
 *
 * @param conf  Configuration, or NULL for defaults.
 * @return      A new event loop, or NULL on failure.
 */
XCAPI(xEventLoop) xEventLoopCreateWithConf(const xEventLoopConf *conf);

/**
 * @brief Create an event loop (convenience wrapper).
 *
 * Equivalent to @c xEventLoopCreateWithConf(NULL).
 *
 * @return A new event loop, or NULL on failure.
 */
XCAPI(xEventLoop) xEventLoopCreate(void);

/**
 * Create an independent test loop with its timer clock paused at zero.
 * NOWAIT never advances time. A blocking run polls for immediate I/O
 * before skipping an idle wait to the next timer. With no timers the
 * usual rules for waiting on I/O or a remote wake still apply.
 */
XCAPI(xEventLoop) xEventLoopCreatePaused(void);

/**
 * Borrow the paused clock, or NULL for a normal loop. Use xRetain and
 * xRelease to keep a clock readable beyond the lifetime of its loop.
 */
XCAPI(xTestClock) xEventLoopTestClock(xEventLoop loop);

/** Read a test clock from any thread. NULL reads the system monotonic clock. */
XCAPI(uint64_t) xTestClockNowNs(xTestClock clock);

/**
 * Advance a paused clock without dispatching callbacks. Owner thread
 * only, including inside a callback. The result saturates at UINT64_MAX.
 * At that instant a repeating timer fires once more and stops.
 */
XCAPI(void) xTestClockAdvanceNs(xTestClock clock, uint64_t delta_ns);

/**
 * Drive one non-blocking turn of a paused loop. Once idle, move up to
 * the next timer or the absolute target, whichever comes first. Repeat
 * while true to dispatch all work through the target. A false return
 * also indicates an invalid, already running or non-paused loop.
 * Call from the owner thread outside dispatch.
 */
XCAPI(bool) xEventLoopStepUntil(xEventLoop loop, uint64_t target_ns);

/**
 * @brief Create an event loop with a default task group (convenience wrapper).
 *
 * Equivalent to @c xEventLoopCreateWithConf(&(xEventLoopConf){.group = group}).
 *
 * When xWorkSubmit() is called with a NULL group, the loop will
 * use @p group instead of falling back to xTaskGroupGlobal().
 *
 * @param group  Default task group, or NULL (same as xEventLoopCreate).
 * @return A new event loop, or NULL on failure.
 */
XCAPI(xEventLoop) xEventLoopCreateWithGroup(xTaskGroup group);

/**
 * @brief Destroy an event loop.
 *
 * Call on the owner after the last run returns and external callers have
 * stopped using the handle. Cleanup callbacks run with this loop current.
 * New submissions are rejected before the scheduler and backend shut down.
 * Registered sources are removed. The caller owns the underlying fds.
 * Pair every Enter with a Leave, even if the bound loop is destroyed first.
 *
 * @param loop The event loop to destroy.
 */
XCAPI(void) xEventLoopDestroy(xEventLoop loop);

/**
 * @brief Register a file descriptor with the current event loop.
 *
 * @param fd    File descriptor to monitor.
 * @param mask  Events to watch for (xEvent_Read, xEvent_Write, or both).
 * @param fn    Callback invoked when the fd is ready (must not be NULL).
 * @param arg   Argument forwarded to @p fn.
 * @return      An event source handle, or NULL on failure.
 */
XCAPI(xEventSource) xEventAdd(int fd, xEventMask mask, xEventFunc fn, void *arg);

/**
 * @brief Modify the watched events for an existing source.
 *
 * @param src   Source handle returned by xEventAdd().
 * @param mask  New event mask.
 * @return      xErrno_Ok on success.
 */
XCAPI(xErrno) xEventMod(xEventSource src, xEventMask mask);

/**
 * @brief Remove a registered event source.
 *
 * After this call the source handle is invalid. The underlying fd is NOT
 * closed.
 *
 * @param src   Source handle to remove.
 * @return      xErrno_Ok on success.
 */
XCAPI(xErrno) xEventDel(xEventSource src);

/**
 * @brief Wake up a blocked event loop from another thread.
 *
 * Safe to call from any thread or signal handler. Multiple wakes before
 * the next iteration are coalesced.
 *
 * @param loop The event loop.
 * @return     xErrno_Ok on success.
 */
XCAPI(xErrno) xEventLoopWake(xEventLoop loop);

/**
 * @brief Start a timer on the current event loop.
 *
 * Must be called from the event loop thread.
 *
 * Deadlines use the monotonic clock at registration with nanosecond
 * precision. Repeats advance from the previous scheduled deadline even
 * when a callback runs late. Deadlines saturate at UINT64_MAX nanoseconds.
 *
 * @param fn         Callback to invoke on expiry (must not be NULL).
 * @param arg        Argument forwarded to both @p fn and @p on_cancel.
 * @param on_cancel  Cleanup callback invoked when the host event loop is
 *                   destroyed with this timer still pending, or NULL for
 *                   no cleanup. NOT invoked on xTimerStop() or on the
 *                   fire path (see notes below).
 * @param timeout_ms Minimum delay in milliseconds before the first fire.
 *                   Zero is immediately eligible.
 * @param repeat_ms  Interval between scheduled fires (0 = one-shot).
 * @return           A timer handle, or NULL on failure.
 *
 * @par on_cancel semantics
 * - @b Loop destroy: @p on_cancel is invoked exactly once per pending
 *   timer, from the event loop thread, after the handle is retired.
 *   This is the only path that triggers @p on_cancel.
 * - @b xTimerStop(): @p on_cancel is NOT invoked. After a successful
 *   synchronous stop the caller may reuse @p arg once any running
 *   callback has returned. A posted stop alone does not release @p arg.
 * - @b Fire: @p on_cancel is NOT invoked. @p fn is the only callback
 *   on the fire path.
 *
 * For a one-shot timer, fire and destroy are mutually exclusive. A
 * repeating timer may fire multiple times before its final cancellation.
 *
 * @warning Use @p on_cancel to release the registration's resources.
 * During destruction the loop rejects new registrations, posts and work.
 *
 * @par Divergence from xWorkSubmit
 * Unlike xWorkSubmit's @c on_cancel, which fires on user-initiated
 * xWorkCancel, xTimer's @p on_cancel does NOT fire on user-initiated
 * xTimerStop. This divergence supports the common timer pattern of
 * "stop, mutate arg state, restart with the same arg pointer" —
 * something work items do not need.
 */
XCAPI(xTimer) xTimerStart(xTimerFunc fn, void *arg, xTimerFunc on_cancel, uint64_t timeout_ms,
                          uint64_t repeat_ms);

/**
 * @brief Start a timer whose cancellation callback also runs on explicit stop.
 *
 * Follows xTimerStart() with one additional cleanup path. When xTimerStop()
 * removes the timer, the owner invokes @p on_cancel once with @p arg. A
 * deferred stop runs this cleanup only if it wins the race with expiry or
 * loop destruction. A one-shot that fires transfers @p arg to @p fn instead.
 * A repeating callback that stops itself must finish using @p arg before
 * calling xTimerStop(). If submission fails, the caller retains @p arg.
 */
XCAPI(xTimer) xTimerStartManaged(xTimerFunc fn, void *arg, xTimerFunc on_cancel,
                                 uint64_t timeout_ms, uint64_t repeat_ms);

/**
 * Start a managed one-shot at an absolute nanosecond deadline on the
 * current loop's clock. A past deadline fires on the next timer pass.
 * Ownership and cancellation follow xTimerStartManaged().
 */
XCAPI(xTimer) xTimerStartManagedAt(xTimerFunc fn, void *arg, xTimerFunc on_cancel,
                                   uint64_t deadline_ns);

/**
 * @brief Stop a pending timer.
 *
 * Safe to call from any thread. If called from outside the event loop
 * thread, the stop is deferred via xEventLoopPost().
 *
 * @param timer Timer handle to stop.
 * @return      xErrno_Ok on success, xErrno_InvalidArg for NULL,
 *              xErrno_InvalidState if the handle is no longer active,
 *              or the error returned by xEventLoopPost() when deferring.
 *
 * On the owner thread, xErrno_Ok means the timer was removed synchronously.
 * From another thread, xErrno_Ok means the stop request was posted. The
 * loop-thread callback revalidates the handle, so a timer that fires or is
 * stopped before the callback runs makes the deferred stop a silent no-op.
 */
XCAPI(xErrno) xTimerStop(xTimer timer);

/**
 * @brief Callback invoked on the event loop thread when offloaded work
 *        completes.
 * @param arg     User-provided argument passed to xWorkSubmit().
 * @param result  Return value of the work function.
 */
typedef void (*xWorkDoneFunc)(void *arg, void *result);

/**
 * @brief Release the argument and any worker result after cancellation.
 * @param arg     User-provided argument.
 * @param result  Return value of the work function, or NULL if it never ran.
 */
typedef void (*xWorkCancelFunc)(void *arg, void *result);

/**
 * @brief Submit work to a thread pool for the current event loop.
 *
 * A worker runs @p work_fn. The loop dispatches @p done_fn after it returns.
 * Successful xWorkCancel() or loop destruction before dispatch selects
 * @p on_cancel instead. Each accepted item takes exactly one of these paths
 * and calls the selected callback once if provided. Submission failure
 * leaves the argument with the caller and invokes no callbacks.
 *
 * Callbacks run on the loop thread, including during xEventLoopDestroy().
 * A destroy-time cleanup must not call back into the loop being destroyed.
 *
 * @param group      Task group, or NULL for the loop's default group
 *                   (falling back to xTaskGroupGlobal()).
 * @param work_fn    Function executed on a worker thread (must not be NULL).
 * @param done_fn    Completion callback on the loop thread, or NULL for
 *                   fire-and-forget.
 * @param on_cancel  Cleanup callback invoked when work is cancelled, or NULL.
 * @param arg        User-provided argument forwarded to all callbacks.
 * @return           A borrowed xWork handle, or NULL on failure.
 */
XCAPI(xWork) xWorkSubmit(xTaskGroup group, xTaskFunc work_fn, xWorkDoneFunc done_fn,
                         xWorkCancelFunc on_cancel, void *arg);

/**
 * @brief Cancel a previously submitted offload work item.
 *
 * Suppresses the completion callback and attempts to skip queued work.
 * A running worker continues to use its argument until it returns.
 * Keep the argument alive through the cancellation callback, which
 * receives the worker result even if cancellation followed completion.
 *
 * The owning loop must be current. Use the handle before dispatch begins.
 *
 * @param work  Work handle returned by xWorkSubmit(). NULL is safe.
 * @return      xErrno_Ok on success, xErrno_InvalidArg if work is NULL,
 *              xErrno_InvalidContext if the owning loop is not current,
 *              xErrno_InvalidState if dispatch has already claimed the item.
 */
XCAPI(xErrno) xWorkCancel(xWork work);

/**
 * @brief Callback invoked on the event loop thread by xEventLoopPost().
 * @param arg User-provided argument.
 */
typedef void (*xEventLoopPostFunc)(void *arg);

/**
 * @brief Post a callback to be executed on the event loop thread.
 *
 * The callback is queued and will be dispatched during the next
 * iteration, serialised with I/O, timer, and offload callbacks.
 * Unlike xWorkSubmit(), no thread pool is involved — the callback
 * runs directly on the loop thread.
 *
 * Thread-safe: may be called from any thread.
 *
 * @param loop  The event loop (must not be NULL).
 * @param fn    Callback to invoke on the loop thread (must not be NULL).
 * @param arg   Argument forwarded to @p fn.
 * @return      xErrno_Ok on success, or an error code.
 */
XCAPI(xErrno) xEventLoopPost(xEventLoop loop, xEventLoopPostFunc fn, void *arg);

/**
 * @brief Post work that owns its argument, with cleanup on loop teardown.
 *
 * On success the loop calls exactly one of fn(arg) during dispatch or
 * on_cancel(arg) during destruction. Both callbacks are required. As with
 * xEventLoopPost, keep the loop alive through the call. Dispatch may start
 * before this function returns. On error the caller still owns arg.
 */
XCAPI(xErrno) xEventLoopPostManaged(xEventLoop loop, xEventLoopPostFunc fn, void *arg,
                                    xEventLoopPostFunc on_cancel);

/**
 * Optional scheduler owned by the loop. Install on the loop thread before
 * publishing work. ready() reports runnable tasks. run() returns the number
 * of dispatch steps consumed, at most budget. The shared scheduler counts
 * each poll or pre-poll abort as one step. destroy() releases queued and
 * suspended tasks before the loop tears down timers and I/O sources.
 * Readers of the backend fd need a wake even for locally submitted work.
 */
XDEF_STRUCT(xEventLoopScheduler) {
  void *context;                         /**< Opaque state passed to the callbacks. */
  bool (*ready)(void *context);          /**< Reports whether runnable tasks exist. */
  int (*run)(void *context, int budget); /**< Runs up to @p budget dispatch steps. */
  void (*destroy)(void *context);        /**< Releases queued and suspended tasks. */
  bool external_poll;                    /**< Set when xEventLoopFd() exposes a backend fd. */
};

/** Loop-thread only. Returns NULL for a missing loop or during destruction. */
XCAPI(xEventLoopScheduler *) xEventLoopGetScheduler(xEventLoop loop);

/**
 * @brief Run modes for xEventLoopRun().
 */
#define X_RUN_DEFAULT (-1) /**< Block until xEventLoopStop() or no active handles. */
#define X_RUN_ONCE                                                                           \
  (-2)                    /**< Single iteration. Blocks until the next timer deadline (or an \
                               earlier event); does NOT block when no timer is pending. */
#define X_RUN_NOWAIT (-3) /**< Single iteration, non-blocking poll. */
#define X_RUN_WAIT                                                        \
  (-4) /**< Single iteration that blocks until at least one I/O event,    \
            timer deadline, or wake (xEventLoopPost / xEventLoopWake) — \
            even when the loop has no active handles. For waiters whose   \
            wake source may be another thread; see xEventLoopRun(). */

/**
 * @brief Run the event loop.
 *
 * Dispatches I/O, timers, submitted work and ready scheduler tasks. Bind
 * the loop with xEventLoopEnter() before using current-loop APIs. Run
 * and destroy a loop on its owner thread. Reentrant runs on that thread
 * share the pending I/O and timer batches.
 *
 * X_RUN_WAIT performs one wait step. It may dispatch one ready task
 * directly, with regular poll iterations to service other event sources.
 * An idle step can block indefinitely until another thread posts or wakes
 * the loop. It leaves stop requests for the outermost non-wait run.
 *
 * @param loop The event loop.
 * @param mode X_RUN_DEFAULT, X_RUN_ONCE, X_RUN_NOWAIT, or X_RUN_WAIT.
 * @return    1 if alive, 0 if no more work.
 */
XCAPI(int) xEventLoopRun(xEventLoop loop, int mode);

/**
 * @brief Dispatch depth on the calling thread.
 *
 * Counts active runs and destruction callbacks across all loops, including
 * a run entered from another loop's callback.
 * Changing the thread's loop binding does not change the dispatch depth.
 */
XCAPI(unsigned) xEventLoopRunDepth(void);

/**
 * @brief Stop a running event loop.
 *
 * Sets an internal stop flag and wakes the loop so that xEventLoopRun()
 * returns promptly. Safe to call from any thread.
 */
XCAPI(void) xEventLoopStop(xEventLoop loop);

/**
 * @brief Watch for a POSIX signal on the event loop.
 *
 * Registers a callback to be invoked on the event loop thread when the
 * specified signal is delivered. The callback runs outside of signal
 * context, so it may safely call any function (including xEventLoopStop).
 *
 * - Register:  pass a non-NULL @p fn.
 * - Replace:   call again with the same @p signo and a new @p fn / @p arg.
 * - Cancel:    pass NULL for @p fn (and NULL for @p arg).
 *
 * This watch observes an active loop. Use xSignalSubscribe() to keep an
 * otherwise idle loop alive. Removing the last watch or subscription for
 * a signal restores the previous process signal disposition.
 *
 * @param signo Signal number to watch (e.g. SIGUSR1). SIGKILL and SIGSTOP
 *              are rejected.
 * @param fn    Callback, or NULL to cancel.
 * @param arg   Argument forwarded to @p fn.
 * @return      xErrno_Ok on success, xErrno_InvalidArg for bad arguments,
 *              xErrno_SysError if the underlying OS call fails.
 */
XCAPI(xErrno) xSignal(int signo, xSignalFunc fn, void *arg);

/**
 * Subscribe independently of xSignal and other subscribers, including those
 * on other loops. The current loop delivers the callback outside the signal
 * handler. Multiple deliveries may coalesce before the loop runs. Each live
 * subscription keeps its loop active until removal or loop destruction.
 * Windows and simulated loops return xErrno_NotSupported. On failure a
 * non-NULL out receives NULL.
 */
XCAPI(xErrno) xSignalSubscribe(int signo, xSignalFunc fn, void *arg, xSignalSubscription *out);

/**
 * Remove a subscription on its owning loop, including from its own callback.
 * The loop no longer borrows the callback argument when this returns.
 */
XCAPI(xErrno) xSignalUnsubscribe(xSignalSubscription subscription);

/**
 * @brief Register an event loop on the current thread.
 *
 * Associates @p loop with the calling thread via thread-local storage.
 * If a loop was already registered, it is pushed onto an internal stack;
 * the caller must call xEventLoopLeave() to restore it. This enables
 * safe nesting of event loops on the same thread.
 *
 * If the loop has a non-empty name, the calling thread's OS name is
 * set (via @c pthread_setname_np).  On xEventLoopLeave(), the name
 * is restored from the previous loop in the chain (or cleared if
 * there is none).
 *
 * The binding spans registration and dispatch. xEventLoopRun() preserves
 * the caller's binding. Entering a loop on a worker thread gives access to
 * current-loop APIs such as xWorkSubmit(), without transferring ownership.
 *
 * @param loop  The event loop to register. NULL is ignored.
 */
XCAPI(void) xEventLoopEnter(xEventLoop loop);

/**
 * @brief Unregister the current thread's event loop.
 *
 * Restores the loop that was active before the matching
 * xEventLoopEnter() call. Also restores the thread's OS name.
 *
 * This replaces the previous pattern of saving Enter's return value
 * and re-entering with it.
 */
XCAPI(void) xEventLoopLeave(void);

/**
 * @brief Return the event loop registered on the current thread.
 *
 * Returns NULL if no loop has been registered via xEventLoopEnter().
 *
 * Use this inside callbacks (I/O, timer, offload completion) to
 * obtain the loop handle without storing it in user-provided context.
 *
 * @return The thread's event loop, or NULL if none is registered.
 */
XCAPI(xEventLoop) xEventLoopCurrent(void);

/**
 * @brief Get the global process-wide event loop.
 *
 * Returns the same singleton event loop for the entire process, created
 * on first call. Registered for automatic destruction via atexit().
 *
 * NOTE: xEventLoopCreateGlobalWithGroup is NOT thread-safe — it must be
 * called before any thread spawns. The global loop is designed for
 * single-threaded or carefully-coordinated usage (e.g. running
 * xEventLoopRun() on a dedicated thread).
 *
 * Use only when a shared event loop is appropriate. For most cases,
 * xEventLoopCreate() in the caller's thread is preferred.
 *
 * @return The global event loop, or NULL on failure.
 */
XCAPI(xEventLoop) xEventLoopGlobal(void);

/**
 * @brief Return the backend polling fd (kqueue/epoll fd) for embedding.
 *
 * Returns -1 for poll/WSAPoll backends which have no persistent fd.
 *
 * @param loop The event loop.
 * @return     Backend fd, or -1.
 */
XCAPI(int) xEventLoopFd(xEventLoop loop);

/**
 * @brief Return the timeout for the next poll, in milliseconds.
 *
 * Returns zero for pending I/O, ready timers, posts, work completions or
 * scheduler tasks. Otherwise reports the delay to the next timer, or -1
 * if an external poller can wait indefinitely. Call on the loop thread.
 * The remaining time rounds up to whole milliseconds, capped at INT_MAX.
 *
 * @param loop The event loop.
 * @return     Suggested poll timeout in milliseconds, or -1.
 */
XCAPI(int) xEventLoopNextTimeout(xEventLoop loop);

#endif /* XBASE_EVENT_H */
