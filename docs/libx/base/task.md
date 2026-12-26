# task.h — N:M Task Model

## Introduction

`task.h` provides a lightweight N:M concurrent task model where N user tasks are multiplexed onto M OS threads managed by a task group (thread pool). It supports lazy thread creation, configurable queue capacity, per-task result retrieval, and a global shared task group for convenience.

## Design Philosophy

1. **Lazy Thread Spawning** — A group starts with zero workers. When a new submission would bring outstanding work above the current worker count, the group tries to start one more worker, up to the configured maximum. This lets a burst run in parallel even while a signalled worker is waking up.

2. **Simple Submit/Wait Model** — Submit a regular task with `xTaskSubmit()` and read its result with `xTaskWait()`. The group reclaims its slot at a barrier or destruction. Use `xTaskSubmitDetached()` for jobs that recycle their slots automatically.

3. **Safe Cancellation** — `xTaskCancel()` unlinks a queued task under the queue lock and frees capacity immediately, even if every worker is busy. On success the caller can release the argument.

4. **Configurable Capacity** — With a finite thread limit, `queue_cap` bounds waiting jobs beyond the configured worker slots. With unlimited threads, it bounds the FIFO length. A zero cap allows unbounded queuing.

5. **Global Shared Group** — `xTaskGroupGlobal()` provides a lazily-initialized, process-wide task group with default settings (unlimited threads, no queue cap). It's automatically destroyed at `atexit()`, making it convenient for fire-and-forget usage.

## Architecture

```mermaid
graph TD
    subgraph "Task Group"
        QUEUE["Task Queue (FIFO)"]
        W1["Worker Thread 1"]
        W2["Worker Thread 2"]
        WN["Worker Thread N"]
    end

    APP["Application"] -->|"xTaskSubmit()"| QUEUE
    QUEUE -->|"dequeue"| W1
    QUEUE -->|"dequeue"| W2
    QUEUE -->|"dequeue"| WN

    W1 -->|"done"| RESULT["xTaskWait() → result"]
    W2 -->|"done"| RESULT
    WN -->|"done"| RESULT

    style APP fill:#4a90d9,color:#fff
    style QUEUE fill:#f5a623,color:#fff
    style RESULT fill:#50b86c,color:#fff
```

## API Reference

### Types

| Type | Description |
| --- | --- |
| `xTaskFunc` | `void *(*)(void *arg)` — Task function signature. Returns a result pointer. |
| `xTaskStopFunc` | `void (*)(void *arg)` — Cleanup for a queued detached job withdrawn at group stop. |
| `xTask` | Borrowed handle for waiting or cancellation on regular tasks, or cancellation only on detached jobs. |
| `xTaskGroup` | Opaque handle to a task group (thread pool) |
| `xTaskGroupConf` | Configuration struct: `nthreads` (0 = unlimited), `queue_cap` (0 = unbounded) |

### Functions

| Function | Signature | Description | Thread Safety |
| --- | --- | --- | --- |
| `xTaskGroupCreate` | `xTaskGroup xTaskGroupCreate(const xTaskGroupConf *conf)` | Create a task group. NULL conf = defaults. | Not thread-safe |
| `xTaskGroupStop` | `void xTaskGroupStop(xTaskGroup g)` | Close admission, invoke `on_stop` for queued jobs that supply it, and let other jobs drain. | **Thread-safe** (including from a worker) |
| `xTaskGroupDestroy` | `void xTaskGroupDestroy(xTaskGroup g)` | Stop the group and join its workers. If called by its own worker, the last worker to exit frees the group. | Not thread-safe |
| `xTaskSubmit` | `xTask xTaskSubmit(xTaskGroup g, xTaskFunc fn, void *arg)` | Submit a regular task. Returns a borrowed handle or NULL on failure. | **Thread-safe** |
| `xTaskSubmitDetached` | `xErrno xTaskSubmitDetached(xTaskGroup g, xTaskFunc fn, xTaskStopFunc on_stop, void *arg, xTask *out)` | Submit a detached job with an optional cancellation handle. Returns `xErrno_Busy` on saturation or `xErrno_InvalidState` after stop. | **Thread-safe** (synchronize handle use with callbacks) |
| `xTaskIsWorker` | `bool xTaskIsWorker(void)` | Reports whether the caller is a task group worker, including jobs submitted by `xWorkSubmit`. | **Thread-safe** |
| `xTaskWait` | `xErrno xTaskWait(xTask t, void **result)` | Wait for a regular task and optionally read its result on success. Returns `xErrno_Cancelled` on cancellation and `xErrno_InvalidArg` for NULL. | **Thread-safe** (while the handle is live) |
| `xTaskCancel` | `xErrno xTaskCancel(xTask t)` | Remove a queued task. Returns `xErrno_Ok` on success, `xErrno_InProgress` if no longer queued, and `xErrno_InvalidArg` for NULL. | **Thread-safe** (while the handle is live) |
| `xTaskGroupWait` | `xErrno xTaskGroupWait(xTaskGroup g)` | Wait for zero pending tasks and reclaim completed and cancelled regular handles. Returns `xErrno_InvalidArg` for NULL. | **Thread-safe** (multiple waiters) |
| `xTaskGroupThreads` | `size_t xTaskGroupThreads(xTaskGroup g)` | Return the number of worker threads spawned so far under the queue lock; returns 0 for NULL. | **Thread-safe** |
| `xTaskGroupPending` | `size_t xTaskGroupPending(xTaskGroup g)` | Count queued jobs, running jobs and withdrawn jobs awaiting `on_stop` completion. Returns 0 for NULL. | **Thread-safe** (atomic read) |
| `xTaskGroupGlobal` | `xTaskGroup xTaskGroupGlobal(void)` | Get the global shared task group (lazy init). | **Thread-safe** |

## Usage Examples

### Basic Task Submission

```c
#include <stdio.h>
#include <x/base/task.h>

static void *compute(void *arg) {
    int *val = (int *)arg;
    *val *= 2;
    return val;
}

int main(void) {
    xTaskGroup group = xTaskGroupCreate(NULL);
    if (!group) return 1;

    int value = 21;
    xTask task = xTaskSubmit(group, compute, &value);

    void *result;
    if (!task || xTaskWait(task, &result) != xErrno_Ok) {
        xTaskGroupDestroy(group);
        return 1;
    }
    printf("Result: %d\n", *(int *)result); // 42

    xTaskGroupDestroy(group);
    return 0;
}
```

### Parallel Map

```c
#include <stdio.h>
#include <stdlib.h>
#include <x/base/task.h>

#define N 8

static void *square(void *arg) {
    int *val = (int *)arg;
    *val = (*val) * (*val);
    return val;
}

int main(void) {
    xTaskGroupConf conf = { .nthreads = 4, .queue_cap = 0 };
    xTaskGroup group = xTaskGroupCreate(&conf);
    if (!group)
        return EXIT_FAILURE;

    int data[N] = {1, 2, 3, 4, 5, 6, 7, 8};
    xTask tasks[N];

    for (int i = 0; i < N; i++) {
        tasks[i] = xTaskSubmit(group, square, &data[i]);
        if (!tasks[i]) {
            xTaskGroupDestroy(group);
            return EXIT_FAILURE;
        }
    }

    // Wait for each task before any group barrier reclaims its handle.
    for (int i = 0; i < N; i++) {
        if (xTaskWait(tasks[i], NULL) != xErrno_Ok) {
            xTaskGroupDestroy(group);
            return EXIT_FAILURE;
        }
    }

    for (int i = 0; i < N; i++)
        printf("data[%d] = %d\n", i, data[i]);

    xTaskGroupDestroy(group);
    return EXIT_SUCCESS;
}
```

### Cancelling a Task

```c
#include <stdio.h>
#include <stdlib.h>
#include <x/base/task.h>

static void *process(void *arg) {
    int *data = (int *)arg;
    printf("Processing: %d\n", *data);
    return NULL;
}

int main(void) {
    xTaskGroup group = xTaskGroupCreate(NULL);

    int *data = (int *)malloc(sizeof(int));
    if (!data) {
        xTaskGroupDestroy(group);
        return 1;
    }
    *data = 42;
    xTask task = xTaskSubmit(group, process, data);
    if (!task) {
        free(data);
        xTaskGroupDestroy(group);
        return 1;
    }

    // Try to cancel — if successful, we can safely free data now.
    if (xTaskCancel(task) == xErrno_Ok) {
        free(data);  // Safe: fn was never called
    } else {
        // Task is already running or done — must wait before freeing
        xTaskWait(task, NULL);
        free(data);
    }

    xTaskGroupDestroy(group);
    return 0;
}
```

### Using the Global Task Group

```c
#include <stdio.h>
#include <x/base/task.h>

static void *work(void *arg) {
    printf("Running on global pool: %s\n", (char *)arg);
    return NULL;
}

int main(void) {
    xTask t = xTaskSubmit(xTaskGroupGlobal(), work, "hello");
    return !t || xTaskWait(t, NULL) != xErrno_Ok;
}
```

## Use Cases

1. **CPU-Bound Parallel Processing** — Distribute computation across multiple cores. Use `xTaskGroupWait()` to synchronize at barriers.

2. **Event Loop Offload** — `xWorkSubmit()` calls `xTaskSubmitDetached()` with a NULL `on_stop`, so queued offloads drain on group stop. The loop owns the `xWork` wrapper and can dispatch its callback even after group destruction.

   A successful `xWorkCancel()` on the owning loop removes queued work and posts it to the loop immediately. Running work finishes normally. Cancellation or loop destruction before dispatch selects `on_cancel` in place of `done_fn`, even if the worker has already finished. Keep the argument alive through the callback, which receives the worker result or NULL if the work never ran.

3. **Background I/O** — Offload blocking file I/O (e.g., `fsync`, large reads) to a thread pool to keep the main thread responsive.

## Best Practices

- **Finish per-task operations before a group barrier.** `xTaskWait()` leaves the regular handle live. Finish all waits and cancellation calls before any caller reclaims those handles with `xTaskGroupWait()` or `xTaskGroupDestroy()`.
- **Check `xTaskCancel()` before releasing the argument.** On `xErrno_Ok` the caller owns the argument. On `xErrno_InProgress`, wait for a regular task with `xTaskWait()` before releasing it. For a detached job, the callback owns the argument.
- **Use detached handles only for cancellation.** Synchronize access to `*out` with both `fn` and `on_stop`. Either callback can run before submission returns. The handle expires on successful cancellation or when the callback returns.
- **Set `queue_cap` for backpressure.** Saturation returns NULL from `xTaskSubmit()` and `xErrno_Busy` from `xTaskSubmitDetached()`.
- **Don't destroy the global group.** `xTaskGroupGlobal()` is managed internally and destroyed at `atexit()`. Passing it to `xTaskGroupDestroy()` is undefined behavior.
- **Coordinate submissions with group waits.** `xTaskGroupWait()` leaves admission open. New submissions can extend the wait or have their handles reclaimed by the barrier. Use `xTaskGroupStop()` to close admission permanently.

## Comparison with Other Libraries

| Feature | xbase task.h | pthread | C11 threads | GCD (libdispatch) |
| --- | --- | --- | --- | --- |
| **Abstraction** | Task (submit/wait) | Thread (create/join) | Thread (create/join) | Block (dispatch_async) |
| **Thread Management** | Automatic (lazy spawn) | Manual | Manual | Automatic |
| **Queue** | Built-in FIFO with cap | N/A | N/A | Built-in (serial/concurrent) |
| **Result Retrieval** | `xTaskWait(t, &result)` | `pthread_join(t, &result)` | `thrd_join(t, &result)` | Completion handler |
| **Group Wait** | `xTaskGroupWait()` | Manual barrier | Manual barrier | `dispatch_group_wait()` |
| **Backpressure** | `queue_cap` → NULL or `xErrno_Busy` | N/A | N/A | N/A (unbounded) |
| **Global Pool** | `xTaskGroupGlobal()` | N/A | N/A | `dispatch_get_global_queue()` |
| **Platform** | macOS + Linux | POSIX | C11 | macOS + Linux (via libdispatch) |
| **Dependencies** | pthread | OS | OS | OS / libdispatch |

**Key Differentiator:** xbase's task model provides a simple, portable thread pool with lazy spawning and explicit backpressure — features that require significant boilerplate with raw pthreads. Unlike GCD, it gives you direct control over thread count and queue capacity.

## Implementation Details

### Internal Structure

```c
struct xTask_ {
    xTaskFunc       fn;       // User function
    void           *arg;      // User argument
    xNote           note;     // 4-byte one-shot completion notification
    void           *result;   // Return value of fn
    struct xTaskGroup_ *group; // Back-pointer to owning group
    xList           link;     // Intrusive FIFO linkage
    xTaskStopFunc   on_stop;  // Optional cleanup for a withdrawn detached job
    xMpsc           done_link; // Lock-free done-list linkage (xMpsc)
    enum { TASK_QUEUED, TASK_CLAIMED, TASK_CANCELLED } state;
    bool            detached; // Recycle directly on retirement
};

struct xTaskGroup_ {
    xThread        *workers;      // Dynamic array of worker threads
    size_t          max_threads;  // Configured upper bound, or (size_t)-1 if unlimited
    size_t          nthreads;     // Workers spawned so far (0 until first task)
    xMutex          qlock;        // Serializes admission, queue removal and barriers
    xCond           qcond;        // Wakes idle workers
    xList           queue;        // FIFO task queue
    size_t          qsize, qcap;  // FIFO length and configured waiting limit
    xMpsc          *done_head;    // Lock-free MPSC done queue (head)
    xMpsc          *done_tail;    // Lock-free MPSC done queue (tail)
    size_t          idle;         // Includes signalled workers awaiting qlock
    long            pending;      // Outstanding jobs, including on_stop cleanup
    xCond           wcond;        // Dedicated cond for xTaskGroupWait()
    bool            shutdown;     // Shutdown flag
    bool            stopping_jobs; // A batch of stop callbacks is active
    bool            destroy_on_exit; // Final worker or callback batch frees the group
    size_t          live_workers; // Workers yet to exit
    xSlabMt        *task_pool;    // Thread-safe task slot pool
};
```

### Task Slot Pool and Handle Reclamation

The group allocates task slots from an `xSlabMt` pool. Worker dequeue, cancellation and group stop all use `qlock`, so exactly one can unlink a given job from the FIFO. A successful `xTaskCancel()` marks it `TASK_CANCELLED`, unlinks it in O(1), decrements `qsize`, retires the task and decrements `pending` before unlocking.

- **Regular tasks** — On completion or cancellation, `task_retire()` signals the task's `xNote` and pushes the slot onto the MPSC done queue. `xTaskWait()` waits on the note, then reads the result or returns `xErrno_Cancelled`. Group wait or destruction drains the done queue and returns the slots to the slab.
- **Detached jobs** — A failed submission leaves `arg` with the caller and clears `*out` if supplied. On success, exactly one of `fn`, `on_stop` or the successful canceller takes ownership of `arg`. The slot goes directly back to the slab when the callback returns or cancellation succeeds.

### Worker Loop

Each worker thread runs `worker_loop()` in four steps.

1. **Wait** — Under `qlock`, increment `idle` and wait on `qcond` while the queue is empty and the group is open. Decrement `idle` on leaving the wait loop.
2. **Dequeue** — If the group has stopped and the queue is empty, exit. Otherwise remove the FIFO head, decrement `qsize` and set `TASK_CLAIMED` before releasing `qlock`.
3. **Execute** — Call `task->fn(task->arg)` outside the lock and store the result.
4. **Retire** — Publish or recycle the slot, then decrement `pending`. A transition to zero wakes all group waiters.

### Task Submission Flow

Both submission APIs check capacity under `qlock` before enqueueing. A nonzero `queue_cap` rejects a submission when the waiting count reaches the cap.

- **Finite thread limit** — `max(0, pending - max_threads)` reserves one job per configured worker, even during startup.
- **Unlimited threads** — `qsize` counts every job still in the FIFO.

Before insertion, the group tries to spawn one worker if `pending >= nthreads` and `nthreads < max_threads`. A signalled worker still counts as idle until it reacquires `qlock`, so `idle` only controls the wakeup.

```mermaid
flowchart TD
    SUBMIT["xTaskSubmit(group, fn, arg)"]
    CHECK_CAP{"Stopped or at waiting limit?"}
    GROW{"pending ≥ nthreads and below thread limit?"}
    SPAWN{"Worker started?"}
    EXISTING{"Existing workers and room to queue?"}
    ENQUEUE["Append to FIFO, increment qsize and pending"]
    SIGNAL["Signal qcond if idle > 0"]
    ACCEPT["Return task handle"]
    FAIL["Return NULL"]

    SUBMIT --> CHECK_CAP
    CHECK_CAP -->|Yes| FAIL
    CHECK_CAP -->|No| GROW
    GROW -->|Yes| SPAWN
    GROW -->|No| ENQUEUE
    SPAWN -->|Yes| ENQUEUE
    SPAWN -->|No| EXISTING
    EXISTING -->|Yes| ENQUEUE
    EXISTING -->|No| FAIL
    ENQUEUE --> SIGNAL --> ACCEPT

    style SUBMIT fill:#4a90d9,color:#fff
    style FAIL fill:#e74c3c,color:#fff
    style ACCEPT fill:#50b86c,color:#fff
```

If spawning fails, the group can still accept the job when at least one worker exists and either the queue is unbounded or `pending - nthreads < queue_cap`. Otherwise `xTaskSubmit()` returns NULL and `xTaskSubmitDetached()` returns `xErrno_SysError`.

### Separate Wait Conditions

Separate condition variables keep idle workers and group waiters from competing for wakeups.

- `qcond` — Wakes one idle worker on submission and all workers on stop.
- `wcond` — Broadcasts to all `xTaskGroupWait()` callers when the pending count reaches zero.

`xTaskGroupWait()` checks `pending` under `qlock` and rechecks after each wakeup. Each waiter that observes zero drains the done queue under the same lock, serializing reclamation with other waiters and new submissions. Calling this barrier from the group's own `fn` or `on_stop` would wait for that callback to return.

### Group Stop and Destruction

`xTaskGroupStop()` closes admission under `qlock`, withdraws queued detached jobs with an `on_stop` callback and wakes all workers. The stopping thread calls each `on_stop(arg)` outside the lock. Each withdrawn job stays pending until its callback returns and its slot is recycled. Workers finish running jobs and drain the remaining FIFO.

`xTaskGroupDestroy()` first stops the group. An outside caller joins the workers, drains the done queue and frees the group. If a worker or a stop callback releases the last owner, the group detaches the workers and delays cleanup until the last worker and stop callback return.

### Global Task Group

`xTaskGroupGlobal()` uses `xOnceCall()` for thread-safe lazy initialization. The group is registered with `atexit()` for automatic cleanup. It uses default configuration (unlimited threads, no queue cap).
