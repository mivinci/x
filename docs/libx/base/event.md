# event.h — Cross-Platform Event Loop

## Introduction

`event.h` provides one event loop API for **kqueue** (macOS/BSD), **epoll** (Linux), **poll** (POSIX fallback) and **WSAPoll** (Windows). A loop owner dispatches I/O, timers, posted callbacks, scheduler tasks and completed worker jobs. Unix backends also support POSIX signal watches.

## Design Philosophy

1. **Trigger modes** — Edge-triggered registrations use `EV_CLEAR` on kqueue and `EPOLLET` on epoll. The poll backends emulate edges by saving interests until the callback returns and checking whether the callback drained the input. Use `xEvent_LevelTriggered` at registration for level-triggered delivery.

2. **Backend selection** — The build selects a backend with `X_HAS_KQUEUE`, `X_HAS_EPOLL` or `_WIN32`, falling back to POSIX poll. The common driver calls the selected backend through its function table.

3. **Integrated timer heap** — The earliest monotonic deadline in a min-heap bounds the poll timeout in milliseconds. Callback execution and OS scheduling can delay delivery.

4. **Thread-Pool Offload** — `xWorkSubmit()` bridges the event loop and the task system: CPU-bound work runs on a worker thread, and the completion callback is dispatched on the event loop thread via a lock-free MPSC queue + cross-thread wake, ensuring single-threaded callback semantics. The returned `xWork` handle is borrowed and valid only until dispatch; `xWorkCancel()` attempts to skip queued work and suppresses `done_fn`, but a running worker keeps its argument until `on_cancel` runs on the loop thread.

5. **Direct Cross-Thread Posting** — `xEventLoopPost()` allows any thread to queue a callback for execution on the event loop thread without involving a thread pool. This is the lightest cross-thread communication primitive — ideal for notifying the loop of external events (e.g., ICE/TURN callbacks, inter-module signals) with zero thread-pool overhead.

6. **POSIX signals** — A process-wide `sigaction` handler writes to a nonblocking pipe for each subscription. The owning loop dispatches the callback as ordinary I/O on kqueue, epoll and poll.

7. **Explicit Per-Thread Binding and Naming** — `xEventLoopEnter()` binds the loop to the calling thread's TLS stack and sets its OS name (via `pthread_setname_np`), making loops visible in `ps`, `htop`, and debuggers. `xEventLoopLeave()` restores the previous binding and name. `xEventLoopRun()` does not enter or leave the loop: call `xEventLoopEnter(loop)` on the loop thread before registration APIs or callbacks that use `xEventLoopCurrent()`, and leave before destroying the loop. Bindings are per-thread, so different threads may enter the same loop independently. The default name is `"xEventLoop"` — override via `xEventLoopConf.name`.

## Architecture

```mermaid
graph TD
    subgraph "Public API"
        ADD["xEventAdd(fd, mask, fn, arg)"]
        TIMER["xTimerStart(fn, arg, on_cancel, timeout, repeat)"]
        WORK["xWorkSubmit(group, work_fn, done_fn, on_cancel, arg)"]
        GETS["xEventLoopGetScheduler(loop)"]
        POST["xEventLoopPost(loop, fn, arg)"]
        SIGNAL["xSignal / xSignalSubscribe"]
    end

    subgraph "Event Loop Thread"
        RUN["xEventLoopRun(loop, mode)"]
        FAST["X_RUN_WAIT<br/>scheduler.run(1)"]
        RETURN["Return to waiter"]

        subgraph "Per-Iteration Pipeline"
            DONE1["loop_run_done<br/>drain done queue (batch 16)"]
            READY["scheduler.ready + scheduler.run<br/>adaptive budget of 1–16 steps"]
            POLL["loop_poll_and_dispatch<br/>backend.poll() + I/O dispatch"]
            DONE2["loop_run_done<br/>drain done queue (batch 16)"]
            TIME["loop_check_timers<br/>sample the monotonic clock if needed"]
            FIRE["loop_run_timers<br/>pop & fire expired timers"]
            SWEEP["loop_sweep<br/>free deleted sources (outermost only)"]
        end

        TL_LOOP["tl_loop (thread-local)"]
    end

    subgraph "Data Structures"
        SOURCES["Source Array<br/>(deferred-deletion)"]
        HEAP["Timer Min-Heap<br/>(O(log n) push/pop)"]
        DONE_Q["Done Queue<br/>(lock-free MPSC)"]
        SIGNALS["Signal subscriptions<br/>one pipe per watch"]
        SCHED["Scheduler Slot<br/>(ready / run / destroy)"]
    end

    subgraph "Backend (compile-time vtable)"
        KQ["kqueue<br/>EV_CLEAR, EVFILT_USER"]
        EP["epoll<br/>EPOLLET, eventfd"]
        PO["poll<br/>emulated edge, pipe"]
        WS["WSAPoll<br/>emulated edge, loopback sockets"]
    end

    subgraph "Cross-Thread"
        WAKE["xEventLoopWake<br/>atomic coalescing"]
        POOL["Task Pool<br/>(worker threads)"]
    end

    ADD --> SOURCES
    TIMER --> HEAP
    WORK --> POOL
    POST --> DONE_Q
    SIGNAL --> SIGNALS --> SOURCES
    GETS --> SCHED
    SCHED --> READY

    RUN -->|"ordinary run or idle wait"| DONE1
    RUN -->|"wait with a ready task"| FAST
    FAST -->|"within step and time limits"| RETURN
    FAST -->|"16 steps or elapsed time target"| DONE1
    DONE1 -->|"wait"| POLL
    DONE1 -->|"other modes"| READY
    READY --> POLL
    POLL --> DONE2
    DONE2 --> TIME
    TIME --> FIRE
    FIRE --> SWEEP
    SWEEP -->|"default run continues"| DONE1
    SWEEP -->|"wait"| RETURN

    POLL --> KQ
    POLL --> EP
    POLL --> PO
    POLL --> WS

    POOL -->|"push result"| DONE_Q
    WAKE -->|"trigger"| POLL

    style RUN fill:#4a90d9,color:#fff
    style POLL fill:#4a90d9,color:#fff
    style FAST fill:#4a90d9,color:#fff
    style HEAP fill:#f5a623,color:#fff
    style DONE_Q fill:#50b86c,color:#fff
    style SCHED fill:#50b86c,color:#fff
```

### Event Loop Lifecycle

```mermaid
sequenceDiagram
    participant App
    participant EL as xEventLoop
    participant Backend as kqueue / epoll / poll / WSAPoll
    participant Timer as Timer Heap
    participant DoneQ as MPSC Done Queue
    participant Pool as Worker Pool

    App->>EL: xEventLoopCreate()
    App->>EL: xEventLoopEnter(loop)
    App->>EL: xEventAdd(fd, mask, callback, arg)
    App->>EL: xTimerStart(on_timer, arg, NULL, 1000, 0)
    App->>EL: xWorkSubmit(group, work, done, on_cancel, arg)
    Pool-->>DoneQ: push result (async)
    App->>EL: xEventLoopRun(X_RUN_DEFAULT)

    loop Main Loop
        EL->>DoneQ: loop_run_done(batch 16)
        EL->>EL: scheduler.run if ready (up to 16)
        EL->>Timer: Compute poll timeout
        Timer-->>EL: 0 if work ready, else deadline or -1
        EL->>Backend: backend.poll(timeout)
        Backend-->>EL: I/O events + signals
        EL->>App: callback(fd, mask)
        EL->>DoneQ: loop_run_done(batch 16)
        EL->>EL: Sample monotonic clock if timers are pending
        EL->>Timer: Pop & fire expired timers
        EL->>EL: Sweep deleted sources (outermost only)
    end

    App->>EL: xEventLoopStop()
    App->>EL: xEventLoopLeave()
    App->>EL: xEventLoopDestroy()
```

## API Reference

### Types

| Type | Description |
| --- | --- |
| `xEventMask` | Event bits `xEvent_Read` (1), `xEvent_Write` (2), `xEvent_Timeout` (4) and registration flag `xEvent_LevelTriggered` (8) |
| `xEventFunc` | `void (*)(int fd, xEventMask mask, void *arg)` — I/O callback |
| `xTimerFunc` | `void (*)(void *arg)` — Timer callback |
| `xSignalFunc` | `void (*)(int signo, void *arg)` — Signal callback |
| `xWorkDoneFunc` | `void (*)(void *arg, void *result)` — Offload completion callback |
| `xWorkCancelFunc` | `void (*)(void *arg, void *result)` — Offload cancellation cleanup callback |
| `xEventLoopPostFunc` | `void (*)(void *arg)` — Posted callback (via `xEventLoopPost`) |
| `xEventLoopScheduler` | Optional per-loop task scheduler hook (`context`, `ready`, `run`, `destroy`, `external_poll`) |
| `xEventLoop` | Opaque handle to an event loop |
| `xTestClock` | Monotonic timer clock of a [paused loop](#pumping-the-loop-in-tests) |
| `xEventSource` | Opaque handle to a registered event source |
| `xTimer` | Opaque handle to a builtin timer |
| `xWork` | Borrowed handle to an offload item; valid until the loop dispatches it |

### Functions

#### Lifecycle

| Function | Signature | Thread Safety |
| --- | --- | --- |
| `xEventLoopCreate` | `xEventLoop xEventLoopCreate(void)` | Not thread-safe |
| `xEventLoopCreatePaused` | `xEventLoop xEventLoopCreatePaused(void)` | Creates an independent loop on the calling thread |
| `xEventLoopCreateWithConf` | `xEventLoop xEventLoopCreateWithConf(const xEventLoopConf *conf)` | Not thread-safe |
| `xEventLoopCreateWithGroup` | `xEventLoop xEventLoopCreateWithGroup(xTaskGroup group)` | Not thread-safe |
| `xEventLoopDestroy` | `void xEventLoopDestroy(xEventLoop loop)` | Not thread-safe |
| `xEventLoopRun` | `int xEventLoopRun(xEventLoop loop, int mode)` | Not thread-safe (call on one thread at a time) |
| `xEventLoopStepUntil` | `bool xEventLoopStepUntil(xEventLoop loop, uint64_t target_ns)` | Owner thread only |
| `xEventLoopRunDepth` | `unsigned xEventLoopRunDepth(void)` | Per-thread dispatch depth during runs and cleanup |
| `xEventLoopStop` | `void xEventLoopStop(xEventLoop loop)` | **Thread-safe** |
| `xEventLoopEnter` | `void xEventLoopEnter(xEventLoop loop)` | Per-thread TLS; bindings nest |
| `xEventLoopLeave` | `void xEventLoopLeave(void)` | Per-thread TLS; restores previous binding |
| `xEventLoopCurrent` | `xEventLoop xEventLoopCurrent(void)` | **Thread-safe** |
| `xEventLoopGlobal` | `xEventLoop xEventLoopGlobal(void)` | Not thread-safe |
| `xEventLoopFd` | `int xEventLoopFd(xEventLoop loop)` | Not thread-safe |
| `xEventLoopNextTimeout` | `int xEventLoopNextTimeout(xEventLoop loop)` | Not thread-safe |
| `xEventLoopGetScheduler` | `xEventLoopScheduler *xEventLoopGetScheduler(xEventLoop loop)` | Loop-thread only |

`xEventLoopRun()` does not call `xEventLoopEnter()` or `xEventLoopLeave()`. Call `xEventLoopEnter(loop)` on each thread that will register sources or timers, submit or cancel work, or run callbacks that use `xEventLoopCurrent()`, and call the matching `xEventLoopLeave()` before `xEventLoopDestroy()`. Bindings are per-thread, so multiple threads may enter the same loop independently (for example, to submit offload work); loop-thread-only mutation and run calls must still be serialized on one thread. Threads that only call `xEventLoopPost()`, `xEventLoopWake()`, or `xEventLoopStop()` do not need to enter the loop. Reentrant `xEventLoopRun()` calls from callbacks on the same entered loop need no extra Enter/Leave.

`xEventLoopRunDepth()` counts active runs and loop cleanup scopes on the calling thread across all loops. It is `0` outside dispatch, at least `1` inside a callback, and increases temporarily during a nested run or cleanup. Changing the thread's binding with `xEventLoopEnter()` or `xEventLoopLeave()` does not change the count. A `NULL` loop runs no iteration and does not increment it. Dispatch-aware code can use this synchronous per-thread count to distinguish a root run from reentrant callback execution, for example to reject a blocking wait that would recurse into the active dispatcher.

#### I/O Sources

| Function | Signature | Thread Safety |
| --- | --- | --- |
| `xEventAdd` | `xEventSource xEventAdd(int fd, xEventMask mask, xEventFunc fn, void *arg)` | Not thread-safe |
| `xEventMod` | `xErrno xEventMod(xEventSource src, xEventMask mask)` | Not thread-safe |
| `xEventDel` | `xErrno xEventDel(xEventSource src)` | Not thread-safe |

#### Timers

| Function | Signature | Thread Safety |
| --- | --- | --- |
| `xTimerStart` | `xTimer xTimerStart(xTimerFunc fn, void *arg, xTimerFunc on_cancel, uint64_t timeout_ms, uint64_t repeat_ms)` | Not thread-safe |
| `xTimerStartManaged` | `xTimer xTimerStartManaged(xTimerFunc fn, void *arg, xTimerFunc on_cancel, uint64_t timeout_ms, uint64_t repeat_ms)` | Not thread-safe |
| `xTimerStartManagedAt` | `xTimer xTimerStartManagedAt(xTimerFunc fn, void *arg, xTimerFunc on_cancel, uint64_t deadline_ns)` | Owner thread only |
| `xTimerStop` | `xErrno xTimerStop(xTimer timer)` | **Thread-safe** (deferred off the owner thread) |
| `xEventLoopTestClock` | `xTestClock xEventLoopTestClock(xEventLoop loop)` | Borrowed from the live loop |
| `xTestClockNowNs` | `uint64_t xTestClockNowNs(xTestClock clock)` | **Thread-safe** |
| `xTestClockAdvanceNs` | `void xTestClockAdvanceNs(xTestClock clock, uint64_t delta_ns)` | Owner thread only, including callbacks |

All three timer registration functions require the owning loop to be current. They return a process-unique registration ID or `NULL` on failure. Keep `arg` alive until the final callback finishes or the owner removes the registration and any running callback returns.

`xTimerStartManagedAt()` takes an absolute deadline in nanoseconds on the loop's clock. It uses the same cleanup rules as a managed one-shot. A deadline that has already passed fires on the next timer pass. Use this form when several operations share one deadline or a grace period has a fraction of a millisecond left.

On the thread driving the loop, `xTimerStop()` removes an active timer immediately and returns `xErrno_Ok`. Before the first run, the thread preparing the timers is the owner. A serialized handoff to another driver updates the owner when the outermost run begins. An inactive ID gives `xErrno_InvalidState`. From another thread, `xErrno_Ok` confirms that the stop was posted. The owner checks the ID again before removing the timer. Expiry or another stop can win this race. A successful post alone gives the caller no ownership of `arg`.

`xTimerStart()` invokes `on_cancel` only when the loop is destroyed with the timer still pending (including entries already moved to the ready list); it does not invoke `on_cancel` on stop or fire. `xTimerStartManaged()` adds explicit-stop cleanup: when `xTimerStop()` actually removes the timer on the owner loop, the owner invokes `on_cancel(arg)` once. A deferred stop runs this cleanup only if it wins the race with expiry or loop destruction. A one-shot that fires transfers `arg` to `fn` instead; a repeating callback that stops itself must finish using `arg` before calling `xTimerStop()`. Destroy-time callbacks must not call back into the loop being destroyed. If submission fails, the caller retains `arg`.

#### Cross-Thread

| Function | Signature | Thread Safety |
| --- | --- | --- |
| `xEventLoopWake` | `xErrno xEventLoopWake(xEventLoop loop)` | **Thread-safe** (signal-handler-safe) |
| `xEventLoopPost` | `xErrno xEventLoopPost(xEventLoop loop, xEventLoopPostFunc fn, void *arg)` | **Thread-safe** |
| `xEventLoopPostManaged` | `xErrno xEventLoopPostManaged(xEventLoop loop, xEventLoopPostFunc fn, void *arg, xEventLoopPostFunc on_cancel)` | **Thread-safe** |
| `xWorkSubmit` | `xWork xWorkSubmit(xTaskGroup group, xTaskFunc work_fn, xWorkDoneFunc done_fn, xWorkCancelFunc on_cancel, void *arg)` | **Thread-safe** (caller must have entered owning loop) |
| `xWorkCancel` | `xErrno xWorkCancel(xWork work)` | **Thread-safe** (owning loop must be current; handle must still be live) |

Use `xEventLoopPostManaged` when a queued callback owns a resource. A successful
post transfers `arg` to exactly one callback on the loop thread. Dispatch calls
`fn(arg)`. If destruction finds the post still queued, it calls `on_cancel(arg)`.
Supply both functions and keep the loop alive until the post returns. Dispatch
can begin before the submitting thread returns. On error the caller retains
`arg`.

`xWorkSubmit()` requires the owning loop to be current. A `NULL` `group` uses the loop's configured default group, falling back to `xTaskGroupGlobal()`. It returns a borrowed `xWork` handle valid only until the loop dispatches completion or cancellation, even when the selected callback is `NULL`; the loop may immediately reuse the slot for another item. Use `xWorkCancel()` only before dispatch begins. `NULL` returns `xErrno_InvalidArg`, an unbound or different current loop returns `xErrno_InvalidContext`, and an item already claimed by dispatch returns `xErrno_InvalidState`. Accepted cancellation suppresses `done_fn` and attempts to skip queued work, but a running `work_fn` continues with `arg` until it returns. Keep `arg` alive through `work_fn` and the selected callback: after an accepted `xWorkCancel()` before dispatch, `on_cancel` runs later on the loop thread with `result` (the worker's return value if it ran, or `NULL` if it was skipped), even when cancellation follows worker completion. Keep `arg` and any result it owns alive until `on_cancel` returns. Loop destruction waits for in-flight workers, invokes `on_cancel` for undispatched work, and discards queued plain posts. Destroy-time cleanup must not call back into the loop being destroyed. If `xWorkSubmit()` fails, `arg` remains with the caller and no callback runs.

#### Signal

| Function | Signature | Thread Safety |
| --- | --- | --- |
| `xSignal` | `xErrno xSignal(int signo, xSignalFunc fn, void *arg)` | Current loop |
| `xSignalSubscribe` | `xErrno xSignalSubscribe(int signo, xSignalFunc fn, void *arg, xSignalSubscription *out)` | Current loop |
| `xSignalUnsubscribe` | `xErrno xSignalUnsubscribe(xSignalSubscription subscription)` | Owning loop |

#### Run Modes

| Constant | Value | Description |
| --- | --- | --- |
| `X_RUN_DEFAULT` | -1 | Run until `xEventLoopStop()` or no live work remains |
| `X_RUN_ONCE` | -2 | Single iteration; blocks up to the next timer deadline (or earlier event), and polls non-blocking when no timer is pending |
| `X_RUN_NOWAIT` | -3 | Single non-blocking iteration |
| `X_RUN_WAIT` | -4 | Dispatch at most one ready step. Check for I/O and timers after 16 consecutive steps or 200 µs, reduced to 50 µs while watching a file descriptor or signal. An idle step waits for I/O, a timer or a wake. |

`xEventLoopRun()` returns `1` while live work remains (handles, ready/active timers, pending offloads, queued posts, or ready scheduler tasks) and `0` when no work remains; `xEventLoopRun(NULL, mode)` returns `0`.

`X_RUN_WAIT` makes one step even when the loop has no active handles or a stop is pending. It charges each ready step before dispatch. After the step returns, reaching either limit triggers a drain of posted work, a nonblocking I/O poll and a pass over completions and timers. The poll stays nonblocking even if the step finished the operation the caller is waiting for and emptied the queue.

When there is no ready task, the step services posted work, I/O and timers. An idle loop can sleep indefinitely until another thread wakes it. A pending stop remains for the enclosing or next non-`X_RUN_WAIT` run.

A C or C++ callback can call `xEventLoopRun()` again on the same entered loop. Each active call raises `xEventLoopRunDepth()` for its duration. Nested runs share the active I/O batch, ready timers and ready-step counter. The loop counts a task before calling it so a nested wait shares the same limit. Only the outermost run sweeps deleted sources. A nested non-`X_RUN_WAIT` run observes `xEventLoopStop()` and leaves the stop pending. A nested wait occupies another stack frame, so avoid waiting for progress that requires the enclosing callback to return.

### Callback Exceptions

Every loop callback (`xEventFunc`, `xTimerFunc`, `xSignalFunc`, `xEventLoopPostFunc`, `xWorkDoneFunc`, `xWorkCancelFunc`, and the scheduler hooks) is invoked through a C dispatcher. A C++ exception must not escape such a callback. Wrap C++ callback bodies in `try`/`catch (...)`, handle the failure in place (record it, reject a promise, or report it through caller-owned state), and return normally. The dispatcher has no exception boundary: letting an exception escape crosses the C ABI, skips remaining cleanup and callbacks in the current dispatch batch, and can leave run-depth and queued-work state inconsistent. An outer C++ caller cannot reliably catch the failure after the callback unwinds through the dispatcher.

### Scheduler Hook

`xEventLoopGetScheduler(loop)` returns the loop's reserved, initially zero-initialized `xEventLoopScheduler` slot, which lives until loop destruction. Install it on the loop thread before publishing work:

| Field | Meaning |
| --- | --- |
| `context` | Opaque state passed to all three callbacks |
| `ready(context)` | Reports whether runnable tasks exist; ready tasks count as live work and make `xEventLoopNextTimeout()` return `0` |
| `run(context, budget)` | Dispatches up to `budget` steps and returns the number consumed, including immediate re-polls |
| `destroy(context)` | Releases queued and suspended tasks during `xEventLoopDestroy()`, before timers and I/O sources are torn down |
| `external_poll` | Set to `true` when `xEventLoopFd()` exposes a backend fd |

Scheduler callbacks execute on the loop thread. When `ready()` reports runnable work, `run()` receives a budget of 1 in `X_RUN_WAIT`. Other modes start with 16 steps. The loop measures the elapsed time per step consumed and adjusts subsequent batches between 1 and 16 steps. It targets 200 µs per batch, or 50 µs while watching a file descriptor or signal. A nested run invalidates the enclosing sample.

A compute-only loop can skip the zero-timeout system call when its wake flag is clear. With a shared worker, this fast path applies only after a full 16-step batch. A pending wake, registered file descriptor, signal watch or external poller keeps the backend involved.

Two consecutive samples must show room for more steps before the batch starts growing. Each increase can at most double the batch. This keeps a short I/O callback between two expensive computations from lengthening the next wait for I/O. A single callback runs to completion and can exceed the target.

On a loop with an attached shared worker, a ready timer or a deadline within one millisecond caps that batch at four steps. When a peer can run shared work, the cap falls to two steps. If any of the last eight batches took at least 50 µs, the loop checks the timer after one step instead. A smaller adaptive budget always wins.

`destroy()` runs with the loop temporarily bound as current, so task destructors may cancel timers and work on that loop. `xEventLoopGetScheduler()` returns `NULL` throughout destruction. The loop closes admission before invoking any cleanup. New timer, work and I/O registrations return `NULL`, new posts return `xErrno_InvalidState` and a run on that loop returns `0`. Finish all external uses of the loop handle before destruction. Each `Enter` still requires a matching `Leave`. A binding to a destroyed loop on the owner thread reads as `NULL` until that `Leave` restores the outer scope. Consumers that watch the backend fd in an external poller must wake the loop (`xEventLoopWake()`) even for locally submitted work when `external_poll` is set, otherwise the external poller may not observe the new work until some unrelated event.

Minimal scheduler installation example:

```c
#include <stdbool.h>

#include <x/base/event.h>

struct SchedulerState {
    int remaining;
};

static bool scheduler_ready(void *context) {
    return ((struct SchedulerState *)context)->remaining > 0;
}

static int scheduler_run(void *context, int budget) {
    struct SchedulerState *state = (struct SchedulerState *)context;
    int ran = 0;
    while (ran < budget && state->remaining > 0) {
        --state->remaining;
        ++ran;
    }
    return ran;
}

static void scheduler_destroy(void *context) {
    (void)context;
}

static void init_scheduler(xEventLoop loop, struct SchedulerState *state) {
    xEventLoopScheduler *scheduler = xEventLoopGetScheduler(loop);
    scheduler->context = state;
    scheduler->ready = scheduler_ready;
    scheduler->run = scheduler_run;
    scheduler->destroy = scheduler_destroy;
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    struct SchedulerState state = {1};
    init_scheduler(loop, &state);
    while (state.remaining > 0) {
        xEventLoopRun(loop, X_RUN_WAIT);
    }

    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 0;
}
```

Call `init_scheduler()` on the loop thread after `xEventLoopEnter(loop)`, before submitting scheduler work. A non-empty ready state keeps `xEventLoopRun()` alive.

### Sharing Tasks Across Event Loops

`<x/base/scheduler.h>` lets several loops poll tasks from the same `xScheduler`. The application supplies the threads. On each loop's driving thread, enter the loop and call `xSchedulerAttach()` once. Use the resulting `xSchedulerWorker` only on that thread with that loop current.

One worker at a time polls a given task. Later polls and the `finish` callback may run on a different worker. Posts, timers, I/O and `xWorkSubmit()` completions still run on their original loop.

Each loop has one [scheduler hook](#scheduler-hook). Attaching a worker preserves any existing hook.

- **With an empty slot**, call `xSchedulerInstall(worker)` to let `xEventLoopRun()` drive shared work. Installation preserves `external_poll` and returns `xErrno_Busy` for an occupied slot. Detaching removes the standard hook.
- **For loop-bound work**, call `xSchedulerInstallPinned(loop, context, destroy)` on the current loop. It installs a FIFO that survives worker detach. While attached, the worker alternates between ready pinned and shared work. With peers available, pinned callbacks that submit shared work can run up to eight times before the next shared turn. Use `xSchedulerPinnedContext(loop, destroy)` to retrieve the matching context on the owner thread.
- **With a custom hook**, include `xSchedulerReady(worker)` in `ready()`. In `run()`, subtract the return value of `xSchedulerRunOne(worker, remaining)` from the remaining budget. Each poll costs one unit, as does an abort before polling. A peer may claim the task first, so handle a return of zero. Call `xSchedulerRelay(worker)` before dispatching loop-local work. Clear the custom hook's worker pointer when detaching.

Embed an `xPinnedTask` in an operation and set its `dispatch` callback. Keep the loop alive through cross-thread posts. A successful `xSchedulerPostPinned()` hands the node to its loop. On rejection the caller keeps it. Each node can have one outstanding post. The loop removes it before calling `dispatch(task, false)`, so the callback can immediately reuse the node.

To dedicate the owner thread to this queue, call `xSchedulerRunPinned(loop)` with the loop current, outside dispatch. It drives pinned and shared tasks, timers and I/O, waiting for new work even when the loop has no active handles. A callback or another thread can call `xSchedulerClosePinned(loop)` to end the run. The owner must keep the loop alive until the run and any cross-thread calls return. A nested call on the same loop returns `xErrno_Busy`.

`xSchedulerClosePinned()` stops pinned dispatch and rejects further posts. An attached worker continues to poll shared tasks. At loop destruction, `destroy(context)` runs first and each queued node receives `dispatch(task, true)` for cleanup. Keep the queued nodes alive through their cleanup callbacks.

In this C99 example, the main thread polls once directly, wakes the suspended task and lets a second loop run one nonblocking turn through the standard hook. The main thread joins the peer before reading the result. If the peer fails to start, the main worker can still finish the aborted task. Link the program against `xbase`.

```c
#include <stdbool.h>
#include <stddef.h>

#include <x/base/scheduler.h>
#include <x/base/thread.h>

struct Job {
    int polls;
    bool completed;
};

static xPoll step(void *body, xRunnable self) {
    struct Job *job = body;
    (void)self;
    return ++job->polls == 1 ? xPoll_Pending : xPoll_Ready;
}

static void finish(void *body, bool aborted) {
    struct Job *job = body;
    job->completed = !aborted;
}

static void *run_peer(void *arg) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return NULL;
    xEventLoopEnter(loop);
    xSchedulerWorker worker;
    if (xSchedulerAttach(arg, loop, &worker) == xErrno_Ok &&
        xSchedulerInstall(worker) == xErrno_Ok) {
        xEventLoopRun(loop, X_RUN_NOWAIT);
    }
    xEventLoopLeave();
    xEventLoopDestroy(loop);  // Also detaches the peer if attached.
    return NULL;
}

int main(void) {
    xScheduler scheduler = xSchedulerCreate();
    if (!scheduler) return 1;
    xEventLoop loop = xEventLoopCreate();
    if (!loop) {
        xSchedulerRelease(scheduler);
        return 1;
    }

    struct Job job = {0};
    xSchedulerWorker worker;
    xRunnable task;
    xEventLoopEnter(loop);
    xErrno status = xSchedulerAttach(scheduler, loop, &worker);
    if (status == xErrno_Ok) {
        if (xSchedulerSubmit(scheduler, step, finish, &job, &task) == xErrno_Ok) {
            xSchedulerRunOne(worker, 1);  // First poll returns Pending.
            xRunnableWake(task);
            xRunnableRelease(task);
            xThread peer;
            if (xThreadCreate(&peer, run_peer, scheduler) == 0) xThreadJoin(peer);
        }
        xSchedulerStop(scheduler);
        xSchedulerRunOne(worker, 1);  // Finish the sole task if peer setup failed.
        status = xSchedulerDetach(worker);
    }
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    xErrno drained = xSchedulerDrain(scheduler);
    xSchedulerRelease(scheduler);
    return status != xErrno_Ok || drained != xErrno_Ok || !job.completed || job.polls != 2;
}
```

The program exits with status 0 after two polls and one successful finish. The stack-allocated `job` lives through shutdown. Submission requires an attached worker. On failure the caller keeps the body. On success the scheduler owns it through exactly one `finish` call, which may run before `xSchedulerSubmit()` returns.

Release the returned `xRunnable` reference after its last use. A poll borrows `self`. If a wake source saves it, call `xRunnableRetain(self)` first and `xRunnableRelease()` when the source is done. `xPoll_Pending` waits for a wake, including one received during the poll. Use `xPoll_Yield` to requeue without a wake. Returning `xPoll_Ready` completes the task successfully even if `xRunnableAbort()` raced with that poll.

To supply the scheduler node yourself, add an `xRunnableStorage storage` field to `struct Job` and call `xSchedulerSubmitInPlace(scheduler, &job.storage, step, finish, &job, reclaim)`. On success, use `&job.storage` as the task handle and call `xRunnableRelease(&job.storage)` after its last use. Keep the address stable until `void reclaim(xRunnable storage)` runs. The scheduler calls it once on the thread that drops the last reference, after `finish` returns. The callback can reuse or free the storage. On rejection you retain both the storage and the body, and the scheduler skips all callbacks.

`xSchedulerClose(scheduler, drained, arg)` closes admission and leaves accepted tasks free to finish. Continue driving the workers and keep `arg` alive. The callback runs once outside the scheduler locks after the last `finish` returns. It can run inside `xSchedulerClose()` if the scheduler is already empty. A second registration returns `xErrno_Busy`.

`xSchedulerStop()` rejects new submissions, requests aborts and wakes the workers. It can escalate a graceful close. Keep driving the workers through cleanup. `xSchedulerDrain()` waits for all `finish` callbacks to return. It returns `xErrno_Busy` on a thread still attached to this scheduler, as does `xSchedulerDetach()` on the last worker while tasks remain.

`X_RUN_DEFAULT` can return when only suspended tasks remain. For long-lived workers, check a synchronized exit flag between `X_RUN_WAIT` steps. Once cleanup finishes, set the flag and call `xEventLoopWake()` on each waiting loop. `xEventLoopStop()` ends a default run, while a wait step leaves that stop pending.

## Usage Examples

### Basic Event Loop with Timer

```c
#include <stdio.h>
#include <x/base/event.h>

static void on_timer(void *arg) {
    printf("Timer fired!\n");
    xEventLoopStop((xEventLoop)arg);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    // Fire after 500ms, one-shot (repeat_ms = 0)
    xTimerStart(on_timer, loop, NULL, 500, 0);

    xEventLoopRun(loop, X_RUN_DEFAULT);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 0;
}
```

### Monitoring a File Descriptor with a Self-Contained Pipe

`xEventAdd()` puts the watched descriptor into non-blocking mode. This POSIX example uses a pipe instead of stdin so it needs no terminal input and does not alter standard input's flags. The callback drains until `EAGAIN`, treats `read() == 0` as EOF, and stops the loop on EOF; the timeout timer bounds failure. When monitoring stdin, apply the same EOF and `EAGAIN` handling rather than waiting for a terminal that may never close.

```c
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

#include <x/base/event.h>

static void on_readable(int fd, xEventMask mask, void *arg) {
    xEventLoop loop = (xEventLoop)arg;
    char buf[1024];
    (void)mask;

    // Edge-triggered: drain until EAGAIN or EOF.
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            fwrite(buf, 1, (size_t)n, stdout);
        } else if (n == 0) {
            // EOF: the peer closed the write end after all data was read.
            xEventLoopStop(loop);
            return;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        } else {
            xEventLoopStop(loop);
            return;
        }
    }
}

static void stop_timer(void *arg) {
    xEventLoopStop((xEventLoop)arg);
}

int main(void) {
    int fds[2];
    if (pipe(fds) != 0) return 1;

    xEventLoop loop = xEventLoopCreate();
    if (!loop) {
        close(fds[0]);
        close(fds[1]);
        return 1;
    }
    xEventLoopEnter(loop);

    xEventSource source = xEventAdd(fds[0], xEvent_Read, on_readable, loop);
    xTimer stop_guard = xTimerStart(stop_timer, loop, NULL, 1000, 0);
    if (!source || !stop_guard) {
        xEventLoopLeave();
        xEventLoopDestroy(loop);
        close(fds[0]);
        close(fds[1]);
        return 1;
    }

    static const char message[] = "hello from the pipe\n";
    ssize_t written = write(fds[1], message, sizeof(message) - 1);
    close(fds[1]);  // EOF follows the readable data

    if (written != (ssize_t)(sizeof(message) - 1)) {
        xEventLoopLeave();
        xEventLoopDestroy(loop);
        close(fds[0]);
        return 1;
    }

    xEventLoopRun(loop, X_RUN_DEFAULT);

    xEventLoopLeave();
    xEventLoopDestroy(loop);
    close(fds[0]);
    return 0;
}
```

### Bounded Wait with Timeout

```c
#include <stdio.h>
#include <x/base/event.h>

static void on_timer(void *arg) {
    printf("Work complete!\n");
    xEventLoopStop((xEventLoop)arg);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    xTimerStart(on_timer, loop, NULL, 500, 0);

    // Run loop with timer-driven stop after 500ms
    xEventLoopRun(loop, X_RUN_DEFAULT);

    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 0;
}
```

### Posting a Callback to the Loop Thread

`X_RUN_DEFAULT` may return before another thread posts a callback when the loop has no live work. Recheck an explicit completion condition after each `X_RUN_WAIT` step. A deadline bounds the wait if the worker fails to post. Only callbacks on the loop thread update `notified`.

```c
#include <pthread.h>
#include <stdio.h>

#include <x/base/event.h>

struct PostContext {
    xEventLoop loop;
    int notified;
};

static void on_notify(void *arg) {
    // Runs on the event loop thread — safe to access loop state
    struct PostContext *ctx = (struct PostContext *)arg;
    printf("Notified from another thread!\n");
    ctx->notified = 1;
}

static void on_timeout(void *arg) {
    struct PostContext *ctx = (struct PostContext *)arg;
    if (!ctx->notified) ctx->notified = -1;
}

static void *background_thread(void *arg) {
    struct PostContext *ctx = (struct PostContext *)arg;
    // Do some work...
    if (xEventLoopPost(ctx->loop, on_notify, ctx) != xErrno_Ok)
        fputs("Post failed\n", stderr);
    return NULL;
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    struct PostContext ctx = {loop, 0};
    pthread_t th;
    if (!xTimerStart(on_timeout, &ctx, NULL, 1000, 0) ||
        pthread_create(&th, NULL, background_thread, &ctx) != 0) {
        xEventLoopLeave();
        xEventLoopDestroy(loop);
        return 1;
    }

    while (!ctx.notified) {
        xEventLoopRun(loop, X_RUN_WAIT);
    }

    pthread_join(th, NULL);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return ctx.notified != 1;
}
```

### Offloading Work to a Thread Pool

```c
#include <stdio.h>
#include <x/base/event.h>

static void *heavy_work(void *arg) {
    // Runs on a worker thread
    int *val = (int *)arg;
    *val *= 2;
    return val;
}

static void on_done(void *arg, void *result) {
    // Runs on the event loop thread
    int *val = (int *)result;
    printf("Result: %d\n", *val);
    (void)arg;
}

static void stop_timer(void *arg) {
    xEventLoopStop((xEventLoop)arg);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);
    int value = 21;

    if (!xWorkSubmit(NULL, heavy_work, on_done, NULL, &value)) {
        xEventLoopLeave();
        xEventLoopDestroy(loop);
        return 1;
    }

    // Run briefly to process the completion
    xTimerStart(stop_timer, loop, NULL, 1000, 0);
    xEventLoopRun(loop, X_RUN_DEFAULT);

    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 0;
}
```

### Cancelling Offloaded Work

```c
#include <stdio.h>
#include <x/base/event.h>

static void *slow_work(void *arg) {
    // Runs on a worker thread; arg stays alive until on_cancel returns
    return arg;
}

static void on_done(void *arg, void *result) {
    (void)arg;
    printf("Work completed: %p\n", result);
}

static void on_cancel(void *arg, void *result) {
    int *state = (int *)arg;
    printf("Work cancelled: state=%d result=%p\n", *state, result);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    int state = 42;

    // The handle is borrowed and valid only until the loop dispatches it
    xWork work = xWorkSubmit(NULL, slow_work, on_done, on_cancel, &state);
    if (!work) {
        xEventLoopLeave();
        xEventLoopDestroy(loop);
        return 1;
    }

    // Use the handle before dispatch begins; done_fn will not run
    xErrno rc = xWorkCancel(work);
    if (rc == xErrno_Ok) {
        printf("Cancelled successfully\n");
    }

    // Pump the loop so on_cancel can run; state stays alive until afterward
    xEventLoopRun(loop, X_RUN_DEFAULT);

    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 0;
}
```

### Watching POSIX Signals

`xSignalSubscribe` registers immediately and keeps the current loop alive. Several
loops or callers can subscribe to the same signal. Deliveries may coalesce
before dispatch. A callback may unsubscribe itself or a peer. Keep its argument
alive until removal or loop destruction. The last removal for a signal restores
the process disposition saved by the first registration.

`xSignal` manages one replaceable callback per signal on the current loop.
Passing `NULL` removes that callback. This form needs other live work to
keep `X_RUN_DEFAULT` running.

```c
#include <signal.h>
#include <stdio.h>

#include <x/base/event.h>

static int received = 0;

static void on_signal(int signo, void *arg) {
    printf("Received signal %d\n", signo);
    received = 1;
    xEventLoopStop((xEventLoop)arg);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    xSignalSubscription watch = NULL;
    int failed = xSignalSubscribe(SIGUSR1, on_signal, loop, &watch) != xErrno_Ok;
    if (!failed) failed = raise(SIGUSR1) != 0;
    if (!failed) xEventLoopRun(loop, X_RUN_DEFAULT);
    if (watch && xSignalUnsubscribe(watch) != xErrno_Ok) failed = 1;

    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return failed || !received;
}
```

### Nested Run from a C Callback

A C callback can explicitly call `xEventLoopRun()` on its entered loop. The nested run shares the active batch, raises `xEventLoopRunDepth()`, and needs no extra `xEventLoopEnter()`/`xEventLoopLeave()`.

```c
#include <stdio.h>

#include <x/base/event.h>

static void on_inner(void *arg) {
    (void)arg;
    printf("inner callback depth: %u\n", xEventLoopRunDepth());
}

static void on_outer(void *arg) {
    xEventLoop loop = (xEventLoop)arg;
    printf("outer callback depth: %u\n", xEventLoopRunDepth());

    if (!xTimerStart(on_inner, NULL, NULL, 0, 0)) {
        xEventLoopStop(loop);
        return;
    }

    // Explicit nested run from the C callback; no extra Enter/Leave needed.
    xEventLoopRun(loop, X_RUN_WAIT);
    printf("after nested run: %u\n", xEventLoopRunDepth());
    xEventLoopStop(loop);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);
    printf("before outer run: %u\n", xEventLoopRunDepth());

    xTimerStart(on_outer, loop, NULL, 0, 0);
    xEventLoopRun(loop, X_RUN_DEFAULT);
    printf("after outer run: %u\n", xEventLoopRunDepth());

    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 0;
}
```

### Repeating Timer

```c
#include <stdio.h>
#include <x/base/event.h>

static int count = 0;

static void on_tick(void *arg) {
    xEventLoop loop = (xEventLoop)arg;
    printf("Tick %d\n", ++count);
    if (count >= 5) {
        xEventLoopStop(loop);
    }
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    // Fire every 200ms (repeat_ms > 0 for repeating)
    xTimerStart(on_tick, loop, NULL, 200, 200);

    xEventLoopRun(loop, X_RUN_DEFAULT);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 0;
}
```

### Pumping the Loop in Tests

`xEventLoopCreatePaused()` starts the timer clock at zero. `xEventLoopTestClock(loop)` borrows that clock and returns `NULL` for a normal loop. `xTestClockNowNs(NULL)` reads the system monotonic clock. To read a test clock after loop destruction, retain it with `xRetain()` and release it with `xRelease()` when done.

`xTestClockAdvanceNs(clock, delta_ns)` moves the clock without dispatching callbacks and saturates at `UINT64_MAX`. At that limit, each due repeating timer fires once more and stops. Here the 2 ms timer fires at 3 ms when dispatch resumes.

`xEventLoopStepUntil(loop, target_ns)` runs one non-blocking turn. When idle, it advances to the next timer or the **absolute** target in nanoseconds, whichever comes first. Repeat while it returns `true` to drain work through the target. Call it on the owner thread outside dispatch. It returns `false` immediately for a null, running or real-time loop.

```c
#include <assert.h>
#include <stdint.h>

#include <x/base/event.h>

static uint64_t fired_at;

static void on_timer(void *arg) {
    fired_at = xTestClockNowNs((xTestClock)arg);
}

int main(void) {
    xEventLoop loop = xEventLoopCreatePaused();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    xTestClock clock = xEventLoopTestClock(loop);
    xTimerStart(on_timer, clock, NULL, 2, 0);
    xTestClockAdvanceNs(clock, 3000000);
    assert(fired_at == 0);

    const uint64_t target_ns = 5000000;
    int budget = 50;
    while (budget > 0 && xEventLoopStepUntil(loop, target_ns)) --budget;
    assert(budget > 0 && fired_at == 3000000);
    assert(xTestClockNowNs(clock) == target_ns);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 0;
}
```

On a paused loop, `X_RUN_NOWAIT` keeps time fixed. A blocking run checks for immediate I/O before skipping an idle wait to the next timer. With no timers, the usual I/O and wake rules apply.

### Embedding in an External Run Loop

```c
#include <stdio.h>
#include <x/base/event.h>

static void on_tick(void *arg) {
    (void)arg;
    printf("%s\n", (const char *)arg);
    xEventLoopStop(xEventLoopCurrent());
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    // Register a one-shot timer
    xTimerStart(on_tick, "tick", NULL, 100, 0);

    // Get the backend fd for embedding (kqueue fd, epoll fd, etc.)
    int fd = xEventLoopFd(loop);

    // Manual pump loop — useful for integrating into CFRunLoop,
    // Android Looper, or any external event system
    for (int i = 0; i < 5; i++) {
        int timeout = xEventLoopNextTimeout(loop);
        printf("Next timer in %d ms (fd=%d)\n", timeout, fd);

        // In a real integration, wait on fd with the computed timeout,
        // then pump one iteration:
        xEventLoopRun(loop, X_RUN_ONCE);
    }

    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 0;
}
```

## Use Cases

1. **Network Servers** — Register listening sockets and accepted connections with the event loop. Use edge-triggered callbacks to read/write data without blocking. Combine with `xSocket` for idle-timeout support.

2. **Timer-Driven State Machines** — Use `xTimerStart()` to schedule state transitions, retries, or heartbeat checks. The timer is integrated into the event loop, so no separate timer thread is needed.

3. **Hybrid I/O + CPU Workloads** — Use `xWorkSubmit()` to offload CPU-intensive parsing or compression to a thread pool, then process results on the event loop thread where I/O state is safely accessible. A borrowed `xWork` handle can request cancellation before dispatch; keep `arg` and any worker result alive until `done_fn` or `on_cancel` completes.

4. **Cross-Thread Notifications** — Use `xEventLoopPost()` to notify the event loop from external callbacks (e.g., ICE/TURN completions, OS notifications) without the overhead of a thread pool round-trip. The callback runs on the loop thread, so no additional synchronisation is needed.

## Best Practices

- **Always drain fds in edge-triggered mode.** Read/write until `EAGAIN` in every callback. Missing data means you won't be notified again until new data arrives.
- **Never block in callbacks.** The event loop is single-threaded; a blocking call stalls all I/O and timer processing. Offload heavy work via `xWorkSubmit()`.
- **Bind the loop on every thread that needs it.** Call `xEventLoopEnter(loop)` before source/timer registration, offload submission/cancellation, or callbacks that call `xEventLoopCurrent()`, and pair it with `xEventLoopLeave()` before loop destruction. `xEventLoopRun()` does not enter or leave the loop.
- **Prefer `xEventLoopPost()` over `xWorkSubmit()` when no worker thread is needed.** If you just need to run a callback on the loop thread from another thread, `xEventLoopPost()` avoids the thread-pool overhead entirely.
- **Choose the run mode deliberately.** Pass `X_RUN_DEFAULT` for the main loop, `X_RUN_ONCE` for one poll bounded by the next timer (non-blocking when none is pending), or `X_RUN_NOWAIT` for a non-blocking turn. Use `X_RUN_WAIT` for a waiter that must block for an event or wake even when idle, including an external-thread wake source. For tests, pump with `X_RUN_ONCE` or `X_RUN_WAIT` and a timeout guard. C callbacks may explicitly nest `xEventLoopRun()` on the same entered loop; reentrant runs share that loop's batch and timer state, do not add Enter/Leave around each run, and raise `xEventLoopRunDepth()`.
- **Handle C++ exceptions in place inside C callbacks.** Every callback dispatched by the event loop must catch its own exceptions and return normally. Do not let an exception escape through the C dispatcher or rely on an outer caller to catch it after dispatch.
- **Keep offloaded arguments alive through callbacks.** Treat `xWork` as a borrowed handle valid only until the loop dispatches completion or cancellation. Call `xWorkCancel()` before dispatch when you want to skip queued work or suppress `done_fn`; even on `xErrno_Ok`, a running worker keeps `arg` until it returns, and `on_cancel` runs later on the loop thread with `result`. Free `arg` or a worker-owned result only after `done_fn`/`on_cancel` returns, or on submission failure.
- **Respect asynchronous timer stops.** `xTimerStop()` is immediate only on the timer's owner thread. From another thread, `xErrno_Ok` only confirms that a stop request was posted; the loop revalidates the handle, so the timer may fire or already be stopped before that post runs. Keep `arg` alive until `fn` returns, until the applicable `on_cancel` completes, or until an owner-thread stop succeeds. Plain `xTimerStart()` has destroy-only `on_cancel`; `xTimerStartManaged()` also calls `on_cancel` when an explicit stop actually removes the timer, but a posted stop does not transfer ownership by itself.
- **Drain edge-triggered reads.** The poll and WSAPoll backends check for unread data after the callback. If data remains, read interest stays disabled until you rearm it with `xEventMod()`. An explicit modification inside the callback takes priority over automatic restoration.

## Comparison with Other Libraries

| Feature | xbase event.h | libevent | libev | libuv |
| --- | --- | --- | --- | --- |
| **Trigger Mode** | Edge by default, level optional | Level (default), edge optional | Level + edge | Level-triggered |
| **Backends** | kqueue, epoll, poll, WSAPoll | kqueue, epoll, poll, select, devpoll, IOCP | kqueue, epoll, poll, select, port | kqueue, epoll, poll, IOCP |
| **Timer Integration** | Built-in min-heap | Separate timer API | Built-in | Built-in |
| **Thread Pool** | Built-in (`xWorkSubmit`) | None (external) | None (external) | Built-in (`uv_queue_work`) |
| **Signal Handling** | Self-pipe | evsignal | ev_signal | uv_signal |
| **API Style** | Opaque handles, C99 | Struct-based, C89 | Struct-based, C89 | Handle-based, C99 |
| **Binary Size** | ~15 KB | ~200 KB | ~50 KB | ~500 KB |
| **Dependencies** | None | None | None | None |
| **Windows Support** | Yes (WSAPoll) | Yes (IOCP) | Yes (select) | Yes (IOCP) |
| **Design Goal** | Minimal building block | Full-featured framework | Minimal + performant | Cross-platform framework |

**Key Differentiator:** xbase's event loop is intentionally minimal — it provides the essential primitives (I/O, timers, signals, thread-pool offload) without buffered I/O, DNS resolution, or HTTP parsing. This makes it ideal as a foundation layer for higher-level libraries (like xhttp) rather than a standalone application framework.

## Benchmark

These historical measurements predate the per-loop scheduler and managed timer changes. The timer and offload results describe the implementation measured on the system below.

> Environment: Apple M3 Pro, 36 GB RAM, macOS 26.4, Release build (`-O2`), kqueue backend.
> Source: [`xbase/event_bench.cpp`](https://github.com/mivinci/libx/blob/main/libx/x/base/event_bench.cpp)

### Core Operations

| Benchmark | Time (ns) | CPU (ns) | Iterations |
| --- | ---: | ---: | ---: |
| `BM_EventLoop_CreateDestroy` | 700 | 700 | 974,157 |
| `BM_EventLoop_WakeLatency` | 413 | 413 | 1,717,088 |
| `BM_EventLoop_PipeAddDel` | 1,144 | 1,144 | 612,118 |

- **Create/Destroy** takes ~700ns — reduced from ~2.8µs after eliminating the wake pipe (no more `pipe()` + two extra fds).
- **Wake latency** is ~413ns per wake+wait cycle via `EVFILT_USER`, down from ~879ns with the old pipe mechanism — a **2.1× improvement**.

### libuv Baseline Comparison

| Dimension | libx | libuv | Ratio |
| --- | ---: | ---: | ---: |
| **Wake Latency** | 413 ns | 417 ns | **Tied** (libx 1.01× faster) |
| **Timer (single)** | 461 ns | 1,517 ns | **libx 3.3× faster** |
| **Timer (×1000)** | 43,545 ns | 68,659 ns | **libx 1.6× faster** |
| **Offload (single)** | 3,785 ns | 3,449 ns | libuv 1.1× faster (tied) |
| **Offload (×1000)** | 456,426 ns | 218,513 ns | libuv 2.1× faster |

**Key Observations:**

- **Wake latency** — Now effectively tied with libuv (413ns vs 417ns) after switching to `EVFILT_USER` (kqueue) / `eventfd` (epoll) + atomic wake coalescing. Previously 2.1× slower.
- **Timer** — libx now **wins across all batch sizes** thanks to batch-pop with single lock acquisition and timer struct freelist pooling. Previously libuv was 4–5× faster at batch sizes.
- **Offload round-trip** — libuv remains ~2× faster at scale. The gap has narrowed at small batch sizes thanks to wake coalescing and work item pooling.

## Implementation Details

### Backend Architecture

The common driver selects one backend for polling and registration.

| File | Backend | Trigger Mode | Selection |
| --- | --- | --- | --- |
| `event_kqueue.c` | kqueue | `EV_CLEAR` (native edge) | `#ifdef X_HAS_KQUEUE` |
| `event_epoll.c` | epoll | `EPOLLET` (native edge) | `#ifdef X_HAS_EPOLL` |
| `event_poll.c` | poll(2) | Emulated edge with a post-callback drain check | POSIX fallback |
| `event_wsapoll.c` | WSAPoll | Emulated edge for sockets | `_WIN32` |

For edge-triggered registration, poll and WSAPoll suspend interest while dispatching a callback. An explicit modification inside the callback takes precedence. Otherwise the backend checks whether the callback drained the readable data. On POSIX, a positive `FIONREAD` count suppresses another read notification. If the query is unavailable, as on a Linux listening socket, the loop restores read interest so it can accept later connections.

A persistent `POLLHUP` or `POLLNVAL` signals a terminal condition. The emulated edge fires once and stays disarmed until the caller changes the registration. This prevents idle callbacks from repeatedly resetting timeouts. Use `xEvent_LevelTriggered` when a callback consumes only part of a stream or must keep observing data that arrives between the last read and the drain check. The HTTP server uses this mode for accepted connections.

All backends share a common base structure (`struct xEventLoop_`) defined in `event_private.h`, which contains:

- A dynamic source array with deferred deletion (sweep after dispatch)
- A cross-thread wake mechanism with atomic coalescing
- A min-heap for builtin timers, a pool of slots and a registry with 256 independently locked buckets. Each ID encodes a generation and a bucket index
- A lock-free MPSC done-queue for offload completion and posted callbacks
- A reserved scheduler slot for `ready` / `run` / `destroy` hooks and `external_poll` tracking
- A list of subscriptions owned by this loop

### Deferred Source Deletion

When `xEventDel()` is called during a callback dispatch, the source is marked `deleted = 1` rather than freed immediately. After the dispatch batch completes, only that loop's outermost run (`loop->run_depth == 1`) calls `source_array_sweep()` to free deleted sources. This prevents use-after-free when multiple events reference the same source in a single dispatch cycle, including when a nested run consumes part of the active poll batch. This per-loop counter is distinct from `xEventLoopRunDepth()`, which counts active runs and cleanup scopes on the calling thread across loops.

### Cross-Thread Wake

Each backend uses the lightest available mechanism for cross-thread wakeup:

| Backend | Mechanism | Fds Used |
| --- | --- | --- |
| kqueue | `EVFILT_USER` with `NOTE_TRIGGER` | 0 (kernel event, no fd) |
| epoll | `eventfd` (`EFD_NONBLOCK \| EFD_CLOEXEC`) | 1 (`wake_rfd`) |
| poll | Nonblocking pipe with close-on-exec on both ends (`wake_rfd` / `wake_wfd`) | 2 (POSIX fallback) |
| WSAPoll | Nonblocking loopback TCP connection | 2 sockets |

`xEventLoopWake()` triggers the backend-specific notification; the backend poll records the wake and the event loop prioritizes done-queue callbacks ahead of I/O. Multiple wakes before the loop records a wake are coalesced via an atomic `wake_pending` flag: only the first caller after the flag is cleared performs the actual syscall, while subsequent callers skip it. A producer that coalesced its wake onto a concurrently drained one is acquired by the loop's atomic handoff before the queue is read; later producers see the cleared flag and issue another wake.

### Timer Integration

Both timer APIs add the requested delay to a monotonic nanosecond timestamp at registration. A zero delay is eligible immediately. Repeats advance from the preceding scheduled deadline, even after a late callback. Deadlines saturate at `UINT64_MAX` nanoseconds. The backend poll and `xEventLoopNextTimeout()` round the remaining interval up to whole milliseconds, capped at `INT_MAX`.

Builtin timers are stored in a min-heap inside the event loop. Before each polling call, the effective timeout is the earliest timer deadline (or `0` when a done-queue item, scheduler task, or expired ready timer is pending). Expired timers are moved to a shared ready list, then popped and fired. Timer handles are process-unique ids resolved through a lock-protected registry; `xTimerStop()` from a non-owner thread posts the id to the loop so the owner can revalidate it, while owner-thread starts and stops manipulate the heap and slot pool directly.

`xTimerStart(fn, arg, on_cancel, timeout_ms, repeat_ms)` and `xTimerStartManaged(...)` combine the old one-shot and absolute-time timer APIs. Pass `repeat_ms = 0` for one-shot behavior or a positive value for repeating timers. `xTimerStart()` uses `on_cancel` only on loop destruction; `xTimerStartManaged()` also uses it when a stop actually removes the timer on the owner loop.

### Signal Handling

On POSIX, `event_signal.c` publishes a notification only after the process
has entered its handler. This ordering matters on kqueue, where
`EVFILT_SIGNAL` can report an occurrence while delivery is still pending.
Each subscription coalesces writes until its loop consumes the notification.
Removal waits for in-flight handlers to leave before closing the pipe.
The application callback always runs on the subscribing loop.

Windows and virtual simulation loops return `xErrno_NotSupported` from
`xSignalSubscribe`. The legacy `xSignal` registration on Windows returns
`xErrno_InvalidArg`. See [Watching POSIX signals](#watching-posix-signals)
for ownership and a complete example.
