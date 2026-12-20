# task.h — N:M Task Model

## Introduction

`task.h` provides a lightweight N:M concurrent task model where N user tasks are multiplexed onto M OS threads managed by a task group (thread pool). It supports lazy thread creation, configurable queue capacity, per-task result retrieval, and a global shared task group for convenience.

## Design Philosophy

1. **Lazy Thread Spawning** — Worker threads are created on-demand when tasks are submitted and no idle thread is available, up to the configured maximum. A new group starts with zero threads, and `xTaskGroupThreads()` reports the number spawned so far rather than the configured cap. This avoids pre-allocating threads that may never be used, reducing resource consumption for bursty workloads.

2. **Simple Submit/Wait Model** — Tasks are submitted with `xTaskSubmit()` and optionally awaited with `xTaskWait()`. `xTaskWait()` waits for completion and reads the result without consuming the handle; task slots are reclaimed by a group barrier or group destruction. This mirrors the future/promise pattern found in higher-level languages, but in pure C with minimal overhead.

3. **Safe Cancellation** — `xTaskCancel()` uses a single CAS (compare-and-swap) to atomically transition a queued task to the cancelled state. If the task is still in the queue, the cancel succeeds and the caller can safely release the task's argument. If the task is already running or done, the cancel fails with `xErrno_InProgress` and the caller must `xTaskWait()` before releasing the argument.

4. **Configurable Capacity** — The task group can be configured with a maximum thread count and queue capacity. When the queue is full, `xTaskSubmit()` returns NULL, giving the caller explicit backpressure.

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
| `xTask` | Opaque borrowed handle to a submitted task; valid until a group wait reclaims it or the group is destroyed |
| `xTaskGroup` | Opaque handle to a task group (thread pool) |
| `xTaskGroupConf` | Configuration struct: `nthreads` (0 = unlimited), `queue_cap` (0 = unbounded) |

### Functions

| Function | Signature | Description | Thread Safety |
| --- | --- | --- | --- |
| `xTaskGroupCreate` | `xTaskGroup xTaskGroupCreate(const xTaskGroupConf *conf)` | Create a task group. NULL conf = defaults. | Not thread-safe |
| `xTaskGroupDestroy` | `void xTaskGroupDestroy(xTaskGroup g)` | Wait for pending tasks, reclaim all task handles, and destroy. | Not thread-safe |
| `xTaskSubmit` | `xTask xTaskSubmit(xTaskGroup g, xTaskFunc fn, void *arg)` | Submit a task. Returns NULL if the group is shutting down, the queue is full, or the first worker cannot be spawned. | **Thread-safe** |
| `xTaskIsWorker` | `bool xTaskIsWorker(void)` | Reports whether the caller is a task group worker, including jobs submitted by `xWorkSubmit`. | **Thread-safe** |
| `xTaskWait` | `xErrno xTaskWait(xTask t, void **result)` | Block until the task completes or is cancelled, optionally read its result, and keep the handle live. Returns `xErrno_Cancelled` if the task was cancelled and `xErrno_InvalidArg` for NULL. | **Thread-safe** (while the handle is live) |
| `xTaskCancel` | `xErrno xTaskCancel(xTask t)` | Cancel a queued task. Returns `xErrno_Ok` on success, `xErrno_InProgress` if already running/done, and `xErrno_InvalidArg` for NULL. | **Thread-safe** (while the handle is live) |
| `xTaskGroupWait` | `xErrno xTaskGroupWait(xTaskGroup g)` | Block until all pending tasks complete, wake every waiter, and reclaim completed task handles. Returns `xErrno_InvalidArg` for NULL. | **Thread-safe** |
| `xTaskGroupThreads` | `size_t xTaskGroupThreads(xTaskGroup g)` | Return the number of worker threads spawned so far under the queue lock; returns 0 for NULL. | **Thread-safe** |
| `xTaskGroupPending` | `size_t xTaskGroupPending(xTaskGroup g)` | Return number of submitted tasks that have not finished or been cancelled (queued plus running); returns 0 for NULL. | **Thread-safe** (atomic read) |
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

2. **Event Loop Offload** — `xWorkSubmit()` (the event-loop offload API) uses `xTaskGroup` internally to run work functions on worker threads, then delivers results back to the loop thread. Its internal `task_submit_detached()` path recycles the `xTask` slot directly in the worker when the task ends; `xWork` does not expose an `xTask` handle and is not reclaimed by `xTaskGroupWait()` or `xTaskGroupDestroy()`. The event loop owns the completion/cancellation dispatch and frees `xWork` independently.

3. **Background I/O** — Offload blocking file I/O (e.g., `fsync`, large reads) to a thread pool to keep the main thread responsive.

## Best Practices

- **Finish all per-task operations before a group barrier.** `xTaskWait()` is not a consumer: it observes completion and reads the result while leaving the slot owned by the task group. Every `xTaskGroupWait()` drains the done queue and reclaims completed `xTask` handles, so finish all `xTaskWait()` and `xTaskCancel()` calls before calling it. The barrier does not stop concurrently running tasks; it waits until the pending count reaches zero, then reclaims the completed handles of that generation. `xTaskGroupDestroy()` similarly reclaims all remaining handles and queues.
- **Do not use a task handle after group reclamation.** A handle is borrowed until `xTaskGroupWait()` or `xTaskGroupDestroy()` frees the slot. The slot may then be reused by a later submission or released with the group.
- **Check `xTaskCancel()` return value before releasing the arg.** `xErrno_Ok` means the queued task was cancelled and will not execute — safe to free, and `xTaskWait()` on that handle returns `xErrno_Cancelled` (call it before the group barrier). `xErrno_InProgress` means it is already running or done — you must `xTaskWait()` first.
- **Set `queue_cap` for backpressure.** Without a cap, unbounded submission can exhaust memory. A bounded queue lets you detect overload via NULL returns from `xTaskSubmit()`.
- **Don't destroy the global group.** `xTaskGroupGlobal()` is managed internally and destroyed at `atexit()`. Passing it to `xTaskGroupDestroy()` is undefined behavior.
- **Use `xTaskGroupWait()` for barriers, not busy-polling.** It uses a dedicated condition variable and blocks efficiently.
- **Multiple callers can use one group barrier.** `xTaskGroupWait()` broadcasts to every waiter when the last pending task finishes, then serializes done-queue reclamation. Waiters return `xErrno_Ok` after the same pending count reaches zero; do not submit into a generation whose task handles you still intend to wait on or cancel.

## Comparison with Other Libraries

| Feature | xbase task.h | pthread | C11 threads | GCD (libdispatch) |
| --- | --- | --- | --- | --- |
| **Abstraction** | Task (submit/wait) | Thread (create/join) | Thread (create/join) | Block (dispatch_async) |
| **Thread Management** | Automatic (lazy spawn) | Manual | Manual | Automatic |
| **Queue** | Built-in FIFO with cap | N/A | N/A | Built-in (serial/concurrent) |
| **Result Retrieval** | `xTaskWait(t, &result)` | `pthread_join(t, &result)` | `thrd_join(t, &result)` | Completion handler |
| **Group Wait** | `xTaskGroupWait()` | Manual barrier | Manual barrier | `dispatch_group_wait()` |
| **Backpressure** | `queue_cap` → NULL on full | N/A | N/A | N/A (unbounded) |
| **Global Pool** | `xTaskGroupGlobal()` | N/A | N/A | `dispatch_get_global_queue()` |
| **Platform** | macOS + Linux | POSIX | C11 | macOS + Linux (via libdispatch) |
| **Dependencies** | pthread | OS | OS | OS / libdispatch |

**Key Differentiator:** xbase's task model provides a simple, portable thread pool with lazy spawning and explicit backpressure — features that require significant boilerplate with raw pthreads. Unlike GCD, it gives you direct control over thread count and queue capacity.

Public `xTask` handles are reclaimed by `xTaskGroupWait()` or `xTaskGroupDestroy()`. Internal event-loop offloads use detached tasks instead: those slots are recycled by the worker immediately after execution or cancellation, so they never accumulate in the group's done queue and can survive group destruction before the loop has dispatched the `xWork` callback.

## Implementation Details

### Internal Structure

```c
struct xTask_ {
    xTaskFunc       fn;       // User function
    void           *arg;      // User argument
    xNote           note;     // 4-byte one-shot completion notification
    void           *result;   // Return value of fn
    struct xTaskGroup_ *group; // Back-pointer to owning group
    struct xTask_  *next;     // Intrusive queue linkage (task queue)
    xMpsc           done_link; // Lock-free done-list linkage (xMpsc)
    long            state;    // QUEUED → RUNNING → DONE, or QUEUED → CANCELLED
    bool            detached; // Internal offloads recycle directly in the worker
};

struct xTaskGroup_ {
    xThread        *workers;      // Dynamic array of worker threads
    size_t          max_threads;  // Configured upper bound, or (size_t)-1 if unlimited
    size_t          nthreads;     // Workers spawned so far (0 until first task)
    xMutex          qlock;        // Protects the task queue and task generation
    xCond           qcond;        // Wakes idle workers
    struct xTask_  *qhead, *qtail; // FIFO task queue
    size_t          qsize, qcap;  // Current size and capacity
    xMpsc          *done_head;    // Lock-free MPSC done queue (head)
    xMpsc          *done_tail;    // Lock-free MPSC done queue (tail)
    size_t          idle;         // Number of idle workers
    long            pending;      // Submitted minus finished or cancelled
    xCond           wcond;        // Dedicated cond for xTaskGroupWait()
    bool            shutdown;     // Shutdown flag
    xSlabMt        *task_pool;    // Lock-free task slot pool
};
```

### Task Slot Pool and Handle Reclamation

Task slots come from a lock-free multi-threaded `xSlabMt` slab (`xSlabMtAlloc()` / `xSlabMtFree()`), not from a per-thread freelist. A submitted task is enqueued, then its worker pushes it onto the lock-free MPSC done queue (or pushes a cancelled task once, so the worker's dequeue has one consumer). `xTaskWait()` simply blocks on the task's `xNote` and reads the state and result; it does not free or detach the slot. `xTaskGroupWait()` and `xTaskGroupDestroy()` drain that done queue and return slots to the slab. Consequently, a `xTask` handle remains valid only until one of those group operations reclaims the completed generation; using it afterward is a use-after-free.

Internally, `task_submit_detached()` is used by the event-loop offload (`xWorkSubmit()` -> `offload_worker()`). A detached task is never put on the done queue: the worker frees its slot directly after observing either execution or cancellation (with an acquire load when the cancellation CAS won). The `xWork` wrapper is therefore independent of public task-handle reclamation and can still be dispatched or cancelled after the group has been destroyed. Public `xTaskSubmit()` always creates a non-detached task.

### Worker Loop

Each worker thread runs `worker_loop()`:

1. **Acquire lock** and increment `idle` count.
2. **Wait** on `qcond` while the queue is empty and not shutting down.
3. **Dequeue** one task, decrement `idle`.
4. **CAS state QUEUED → RUNNING** — if the CAS fails because `xTaskCancel()` won, skip execution; a cancelled public task was already signalled and its `pending` decrement was done by the canceller.
5. **Execute** `task->fn(task->arg)` and store the result (only if step 4 succeeded).
6. **Publish or recycle** — a public task is marked `DONE`, its `xNote` is signalled, and it is pushed onto the done queue via `xMpscPush()`. A detached internal offload is freed directly back to the task slab instead (a cancelled detached slot is also freed directly).
7. **Update counters** — after executing, decrement `pending`; when it reaches zero, broadcast `wcond` so every `xTaskGroupWait()` caller wakes. Cancellation decrements `pending` on the cancelling thread, and broadcasts under the same condition if it reaches zero.

`xTaskGroupWait()` checks the pending count under `qlock`. Waiting on `wcond` releases that lock and reacquires it before returning. The transition to zero wakes every waiter. Each caller drains the done queue under `qlock` once it observes zero, including callers that find zero on entry. This serializes reclamation with other waiters and new submissions.

### Task Submission Flow

```mermaid
flowchart TD
    SUBMIT["xTaskSubmit(group, fn, arg)"]
    CHECK_CAP{"Shutting down or queue full?"}
    ENQUEUE["Enqueue task"]
    CHECK_IDLE{"Idle workers > 0?"}
    SIGNAL["Signal qcond"]
    CHECK_MAX{"nthreads < max?"}
    SPAWN{"Worker started?"}
    EXISTING{"Any existing worker?"}
    ROLLBACK["Remove task and undo pending count"]
    DONE["Return task handle"]
    FAIL["Return NULL"]

    SUBMIT --> CHECK_CAP
    CHECK_CAP -->|Yes| FAIL
    CHECK_CAP -->|No| ENQUEUE
    ENQUEUE --> CHECK_IDLE
    CHECK_IDLE -->|Yes| SIGNAL
    CHECK_IDLE -->|No| CHECK_MAX
    CHECK_MAX -->|Yes| SPAWN
    CHECK_MAX -->|No| DONE
    SPAWN -->|Yes| SIGNAL
    SPAWN -->|No| EXISTING
    EXISTING -->|Yes| DONE
    EXISTING -->|No| ROLLBACK --> FAIL
    SIGNAL --> DONE

    style SUBMIT fill:#4a90d9,color:#fff
    style FAIL fill:#e74c3c,color:#fff
    style DONE fill:#50b86c,color:#fff
```

### Separate Wait Conditions

The implementation uses two separate condition variables:

- `qcond` — Wakes idle workers when a new task arrives.
- `wcond` — Broadcasts to all `xTaskGroupWait()` callers when the pending count reaches zero.

Using a single condition variable caused lost wakeups: `xCondSignal()` could wake an idle worker instead of the `GroupWait` caller, leaving it blocked forever.

### Global Task Group

`xTaskGroupGlobal()` uses `xOnceCall()` for thread-safe lazy initialization. The group is registered with `atexit()` for automatic cleanup. It uses default configuration (unlimited threads, no queue cap).
