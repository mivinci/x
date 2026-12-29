# Executors and tasks

[← Promise](./)

Include `<xpp/runtime.h>` for `xpp::Runtime` and `xpp::Executor`, or `<xpp/runtime/executor.h>` for the executor alone. `<xpp/task.h>` also provides task handles and [scopes](structured.md). The same factories work in C++11 and C++20, with fibers enabled or disabled.

## Start a runtime

Use `xpp::Runtime::builder()` in place of the default and positional constructors. `build()` starts the runtime and returns `xpp::Result<xpp::Runtime, xpp::RuntimeError>` in both exception modes, including C++11 with `-fno-exceptions`. Check the result before submitting work.

```cpp
#include <cstdio>

#include <xpp/panic.h>
#include <xpp/runtime.h>
#include <xpp/task.h>

int main() {
    auto runtime = xpp::Runtime::builder().build();
    if (!runtime) {
        std::fprintf(stderr, "%s\n", xpp::runtime_error_message(runtime.unwrap_err()));
        return 1;
    }
    auto answer = runtime->block_on([](int n) {
        auto job = xpp::spawn([](int n) { return n * 2; }, n);
        return job.join().into_result();
    }, 21);
    if (answer.is_err()) return 1;
    XPP_ASSERT(answer.unwrap() == 42, "expected the child task's result");
}
```

All settings are optional. If you repeat a setter, the last value wins. Each call to `build()` resolves the defaults from the final settings and starts a fresh runtime.

| Setting | Effect | Default |
| --- | --- | --- |
| `.workers(n)` | Start `n` separate threads, each with its own event loop | The calling thread drives one loop |
| `.blocking_threads(n)` | Limit the additional threads in the [lazy blocking pool](#run-blocking-tasks) | Worker count, or 1 for a caller-driven loop |
| `.blocking_queue_capacity(n)` | Limit how many jobs can wait for a blocking thread | 64 |
| `.subscriber(subscriber)` | Set the runtime's [tracing subscriber](../tracing.md#spans-runtime-and-promises) | The global default at build time, also used for an empty subscriber |

Omit `workers` to run the root on the calling thread. Independent tasks pause between calls to `block_on` and resume on the next call or during shutdown. With a worker pool, the caller waits while one worker runs the root. Independent tasks can keep running after the root returns. Even `.workers(1)` starts a separate thread.

Thread counts and queue capacity must be positive. A zero limit, including `.workers(0)`, yields `RuntimeError::InvalidArgument`. A limit too large for storage yields `CapacityOverflow`. Startup can also fail with `OutOfMemory`, `ThreadStartFailed` or `EventLoopFailed`. On failure, `build()` releases any workers it started before returning the error. `xpp::runtime_error_message(error)` returns a `const char *` for diagnostics.

The successful result owns a move-only runtime. Call methods through `runtime->` and pass `*runtime` to functions taking a reference, such as [`jobs.spawn_on(*runtime, fn)`](tasks.md#limit-concurrency-with-a-semaphore). Move the runtime only with exclusive access. The new owner takes responsibility for [shutdown](#stop-and-destroy), which starts immediately on destruction. A caller-driven loop still belongs to the thread that built it. Drive and destroy it there.

`runtime->block_on(fn, args...)` runs a root task and returns its value after its scopes and required cleanup finish. The factory can return a value, `void` or a promise. In the example, `job.join().into_result()` lets the caller handle task failure as `Result<T, AsyncError>`. An unhandled root rejection is fatal by default. With [xpp exceptions enabled](error.md#choose-an-exception-mode) (`XPP_ENABLE_EXCEPTIONS=1`), `block_on` rethrows the stored exception, including an exception from user code.

Call `block_on` at a synchronous boundary. A nested call inside a task, callback or active wait fails before moving the arguments or submitting work. This is fatal by default and throws `BlockingAwaitError` with xpp exceptions enabled.

## Run tasks on the current thread

Create a `WaitScope` on the thread that owns the loop. `Executor::current()` captures that loop. Submission queues the first poll, so the callable runs when the owner drives the loop.

```cpp
#include <xpp/panic.h>
#include <xpp/runtime/executor.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto executor = xpp::Executor::current();
    auto task = executor.spawn([executor] {
        XPP_ASSERT(executor.is_current(), "task started on the wrong loop");
        return xpp::after(1).then([] { return 42; });
    });
    int answer = task.join().await();
    XPP_ASSERT(answer == 42, "timer continuation returned the wrong value");
}
```

`join()` creates a wait for the task's result. At a synchronous entry point, `.await()` drives the bound loop. A pending task on this thread requires its owning `WaitScope`. Waiting without that scope or with another loop bound is [fatal by default](await.md#wait-on-the-owning-loop). With xpp exceptions enabled, catch `xpp::BlockingAwaitError` and retry the named result promise with the owner bound. A transferable result can also be taken without a local loop once ready or when another worker drives the task.

`loop.run()` in default mode returns when stopped or when there are no ready tasks, posts, timers, active handles or in-flight work. A task suspended on a channel alone can outlive that call. To wait for a particular result, await its join. For a service that must accept future submissions while idle, use `Runtime` or drive `RunMode::Wait` with an explicit exit condition.

## Submit across threads

A shared task has one worker at a time. After a suspension, another worker may poll the task, run its continuation or clean it up on cancellation. Keep thread-bound state such as a thread mutex guard out of suspended tasks. A [task-local value](structured.md#task-local-values) follows the task across workers.

`runtime->executor()` selects a loop round-robin. A copy of the returned executor keeps targeting that loop, even when another thread submits the work. Use `runtime->executor().spawn(fn)` for fixed placement and `runtime->spawn(fn)` to allow migration.

`runtime->executors()` returns a copy of the `xpp::Vec<xpp::Executor>` in worker startup order and leaves the round-robin cursor in place. Use it to initialize one resource per loop or select workers for a [single-port HTTP service](../http/server.md#one-port-on-several-workers). All copies observe runtime shutdown.

When a worker submits a new shared task, an idle worker can take its first poll. If all workers are busy, the task joins the local queue where peers can steal it. A pinned handler that submits a shared child can give another pinned handler a turn to submit work. With multiple workers the loop checks shared work after at most eight such pinned turns. A single worker alternates between ready pinned and shared tasks.

```cpp
#include <xpp/panic.h>
#include <xpp/runtime.h>

int main() {
    auto runtime = xpp::Runtime::builder().workers(2).build();
    if (!runtime) return 1;
    auto first = runtime->executor();
    auto second = runtime->executor();
    auto a = first.spawn([first, second] {
        XPP_ASSERT(first.is_current() && !second.is_current(), "expected the first loop");
        return xpp::after(1).then([first] {
            XPP_ASSERT(first.is_current(), "the continuation left its owner loop");
        });
    });
    auto b = second.spawn([second] {
        XPP_ASSERT(second.is_current(), "expected the second loop");
    });
    a.join().await();
    b.join().await();
    runtime->shutdown();
    XPP_ASSERT(first.is_closed(), "shutdown must close retained executors");
}
```

Pass owned inputs as `runtime->spawn(fn, arg, ...)`. Submission stores decayed copies of lvalues and moves rvalues. The worker moves each argument into `fn`. Return an owned value, `void` or a promise of either. The result may be moved and destroyed by the joining thread. Raw pointers and references still require an independent lifetime and synchronization guarantee.

Create loop-bound operations on their target executor. A [TCP stream or UDP socket](../net/#ownership-and-migration) can transfer ownership to a shared task. Each registration stays on its original loop. Keep that loop running until the connection closes.

Enable `XPP_BUILD_CHECK` and use `xpp_check_target(app)` for an opt-in Clang check of supported submissions. It checks task arguments, results, captures and values held across suspension. Unsupported callbacks and types produce diagnostics. The check covers a conservative subset of C++ and cannot prove arbitrary code race-free. The `xpp_runtime` example uses this check when enabled.

Use [`xpp::work(fn)`](adapter.md#thread-pool-work) for occasional blocking calls or synchronous computations. This keeps the event loop free to serve other tasks and I/O. By default, these jobs share a pool with asynchronous file operations and system DNS lookups.

## Run blocking tasks

`runtime->spawn_blocking(fn, args...)` submits a synchronous call immediately and returns
a `task::JoinHandle<T>`. Each runtime creates its own bounded pool on first use.
Its threads start on demand up to the [configured limit](#start-a-runtime).

For a four-thread server, give three workers to the event loops and one to synchronous
calls. Here a scoped job owns its input and the caller can handle a full queue.

```cpp
#include <utility>

#include <xpp/runtime.h>
#include <xpp/task.h>
#include <xpp/vec.h>

int main() {
  auto runtime = xpp::Runtime::builder()
      .workers(3)
      .blocking_threads(1)
      .blocking_queue_capacity(64)
      .build();
  if (!runtime) return 1;
  auto result = runtime->block_on([] {
    return xpp::task::scope([](xpp::task::Scope group) {
      xpp::Vec<int> samples;
      samples.push(17);
      samples.push(25);
      auto job = group.spawn_blocking([](xpp::Vec<int> input) {
        int sum = 0;
        for (int value : input) sum += value;
        return sum;
      }, std::move(samples));
      return job.join().into_result();
    });
  });
  if (result.is_err()) return 1;
  return result.unwrap() == 42 ? 0 : 1;
}
```

Use `xpp::spawn_blocking(fn, args...)` inside a runtime for an independent job.
Use the runtime method when submitting from another thread. A standalone event loop
can use `work` or a dedicated [WorkPool](#isolate-synchronous-work). The blocking
call returns a transferable value or `void`. Keep asynchronous operations on the
consumer side. Calling `.await()` or `Runtime::block_on` inside the function violates
the [blocking wait contract](await.md).

- In C++20, `co_await job` waits for the value. Use `co_await job.join().into_result()`
  to handle `AsyncError::WorkPoolFull` when all threads and waiting slots are occupied,
  or `AsyncError::ExecutorClosed` when the runtime has closed admission.
- Dropping the handle detaches the job. While queued, `cancel()` and `abort()` remove
  the job and release its slot. A running function can check `xpp::task::is_cancelled()`
  between chunks. A cooperative stop lets it return a result. An abort discards the
  result after the function returns.
- A [scoped child](structured.md) inherits its parent's cancellation and deadline.
  A deadline can expire while a function runs. The scope waits for that call and
  its captures to finish before publishing the timeout.

## Isolate synchronous work

If you control the compute loop, put [checkpoints](structured.md#cooperative-scheduling) between short chunks. For calls such as `std::sort`, consider how many can run at once. The default global pool adds workers on demand without a configured limit. In a shared pool with a thread limit, a burst of sorts can occupy every worker and delay a file read.

Use `xpp::WorkPool(threads, queue_capacity)` to give a group of synchronous calls, such as sorts or blocking SDK requests, its own workers and a bounded queue. Both limits must be positive. The pool below starts up to two workers on demand and allows eight more jobs to wait. Include `<xpp/task.h>` for the task APIs or `<xpp/task/work_pool.h>` for the pool alone.

```cpp
#include <algorithm>

#include <xpp/panic.h>
#include <xpp/task/work_pool.h>
#include <xpp/vec.h>

int main() {
    xpp::WorkPool pool(2, 8);
    auto median = pool.submit([] {
        const int input[] = {8, 3, 5};
        xpp::Vec<int> samples;
        samples.extend_from_slice(input);
        std::sort(samples.begin(), samples.end());
        return samples[samples.len() / 2];
    }).into_result().await();
    if (median.is_err()) return 1;
    XPP_ASSERT(median.unwrap() == 5, "unexpected median");
}
```

`pool.submit(fn)` is thread-safe and needs no current loop. It submits immediately and returns a `Promise<T>` for the result of `fn()`, including `void`. When all worker slots and queue entries are occupied, the promise is already rejected. Use [`.into_result()`](error.md#handle-a-runtime-failure) to handle `AsyncError::WorkPoolFull` in either mode. A direct `.await()` on a rejection is fatal by default. With xpp exceptions enabled, it throws `xpp::WorkPoolFull` for a full queue and rethrows exceptions from user code.

Capture owned inputs that are safe to use and destroy across threads. The compiler rejects known [thread-bound results](#thread-bound-results). Calling `.await()` or `Runtime::block_on` inside `fn` is fatal by default and throws `xpp::BlockingAwaitError` with xpp exceptions enabled. In a task, use `.then()` or `co_await` on the returned promise. The continuation runs on the thread that polls it.

Dropping the promise while the job is queued releases its captures and queue slot immediately. Once `fn` starts, it can run to completion after the promise is dropped.

After `pool.request_stop()`, `.into_result()` reports `AsyncError::Cancelled` for queued jobs and `AsyncError::ExecutorClosed` for new submissions. Running jobs finish normally. Destruction requests stop and joins the workers. If a worker or a stop callback destroys its own pool, cleanup finishes when both the workers and the callbacks have returned.

## Choose a submission API

Each submission takes a callable and optional owned arguments. It queues work immediately and returns a move-only `xpp::task::JoinHandle<T>`. A worker may finish before the caller receives the handle. The free submission functions in `xpp::task` are also available directly in `xpp`.

| Call | Execution | Lifetime |
| --- | --- | --- |
| `xpp::spawn(fn, args...)` | Current runtime, eligible for migration | Independent |
| `xpp::spawn_local(fn, args...)` | Current loop | Independent |
| `executor.spawn(fn, args...)` | Selected loop | Independent |
| `runtime->spawn(fn, args...)` | Selected runtime, eligible for migration | Independent |
| `runtime->spawn_blocking(fn, args...)` | Selected runtime's blocking pool | Independent |
| `xpp::spawn_blocking(fn, args...)` | Current runtime's blocking pool | Independent |
| `group.spawn(fn, args...)` | Current runtime, eligible for migration | Child of the submitting [scope member](structured.md) |
| `group.spawn_local(fn, args...)` | Current loop | Child of the submitting scope member |
| `group.spawn_blocking(fn, args...)` | Current runtime's blocking pool | Child of the submitting scope member |

A standalone event loop runs `spawn` and `spawn_local` on that loop. Use a [JoinSet](tasks.md) to collect jobs in completion order. Its submission functions return `void`. A fiber starts immediately on its own stack and returns a promise.

For an existing promise, move it into a local factory argument on the owning loop. For example, `auto job = xpp::spawn_local([](xpp::Promise<int> p) { return p; }, std::move(pending));`. Prefer creating the operation inside the factory when possible.

## Thread-bound results

Use `spawn_local` for a result such as `Rc<T>`, `Weak<T>`, `io::AsyncFd` or a thread mutex guard. The runtime stores the value on its owning loop. A pinned consumer on that loop can take it. Access from another loop or a migratable task on the same worker is fatal by default. With xpp exceptions enabled, it throws `std::logic_error` and leaves the result available to its owner. The pool form of `block_on` applies the same check to a known thread-bound result before starting the factory.

Dropping an unread handle elsewhere requests disposal on the owner. Loop teardown destroys unread values there. After teardown, `handle.join().into_result()` waits for outstanding cleanup and reports `AsyncError::Cancelled`. A task that uses local state internally can return a transferable value such as a count.

The C++ headers recognize known local types nested in typed wrappers, including `Option`, `Result` and `xpp::task::JoinSet`. Checking the fields of application-defined records, lambda captures and coroutine locals requires the optional `xpp-check` tool.

## Move-only callbacks

`.then()`, `xpp::lazy`, `xpp::work`, `WorkPool::submit`, `xpp::fiber` (when enabled), the callable forms of `spawn`, `xpp::task::JoinSet::spawn_on` and `Semaphore::with_permit` store callbacks by value. They copy lvalues and move rvalues. Pass a temporary or use `std::move` on a named move-only callback. The stored object is invoked as an lvalue, so it can define `operator() &`.

In C++11 a functor can own its input with [`xpp::Own`](../smart-pointers/own.md). Here the task keeps the functor alive while its returned promise waits on the timer. The continuation can read the input through `this` after suspension.

```cpp
#include <utility>

#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/runtime/executor.h>

struct ReadLater {
    xpp::Own<int> input;

    xpp::Promise<int> operator()() & {
        return xpp::after(1).then([this] { return *input; });
    }
};

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    ReadLater read{xpp::Own<int>(new int(42))};
    auto task = xpp::Executor::current().spawn(std::move(read));
    int answer = task.join().await();
    XPP_ASSERT(answer == 42, "the task must retain its input until the timer fires");
}
```

The same lifetime rule applies when `.then()` or `xpp::lazy` flattens a returned promise. Move ownership into any separately spawned work that can outlive the chain.

For C++20 coroutine lambdas, pass the callable itself to `spawn`. The task then keeps the closure alive across suspensions. A factory that returns an already-created coroutine promise can still borrow the original closure. Keep that closure alive until completion or use a named coroutine taking its parameters by value.

## Join, detach and abort

An executor root initially registers its wake handle with the runtime. It creates the task tree on demand when it spawns a child, starts a fiber or waits for cancellation. A cancellation requested before that transition also reaches the new tree. The join waits for registered cleanup even when the last acknowledgement comes from another thread.

- `handle.join()` creates a promise. Its first poll acquires the exclusive wait. In C++20, `co_await handle` uses the same wait. Polling a second waiter while the first is pending or after the result has been consumed is fatal by default and throws `std::logic_error` with xpp exceptions enabled.
- Dropping a pending wait, including on a timeout or a lost selection, releases the wait. Retain the handle to try again. The value or rejection can be consumed once.
- `handle.detach()` releases the handle immediately. Destruction has the same effect. A previously issued wait stays usable. A scoped child still belongs to its group, which waits for it and observes its failures.
- `is_finished()` reports whether completion has been published. A moved-from or detached handle reports finished. Calling `join()` on it fails immediately under the same rules as a second wait.
- `cancel()` signals [cooperative cancellation](structured.md#cancellation). `abort()` requests termination at a poll boundary. Both propagate to descendants. An active poll can finish first. The join waits for the subtree and its registered cleanup.
- `handle.join().into_result()` reports `AsyncError::Cancelled` if the scheduler stops the task before completion and `AsyncError::ExecutorClosed` if the executor refuses admission. With xpp exceptions enabled, a direct `.await()` on the join throws `xpp::TaskCancelled` or `xpp::ExecutorClosed` respectively.
- Returning an empty promise from a factory is fatal by default when the task polls it. With xpp exceptions enabled, the join propagates `std::logic_error`.

A fiber started within a task stays on its original loop. On abort the runtime resumes a parked fiber for [cancellation and cleanup](await.md#suspend-a-fiber) before releasing the task factory. Locals in the factory can still go out of scope when it returns. Move any data needed later into the fiber. A running `xpp::work` function can outlive its result promise and needs independent ownership.

Here a zero-duration [timeout](timers.md#apply-a-timeout) polls the join once. The task is queued on the same loop, so the caller can retry the wait before the task runs.

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/task/spawn.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto job = xpp::spawn_local([] { return 42; });
    auto first = xpp::timeout(0, job.join()).await();
    XPP_ASSERT(!first, "the queued task has not run yet");
    int answer = job.join().await();
    XPP_ASSERT(answer == 42, "the second join must receive the result");
}
```

## Stop and destroy

`EventLoop::stop()` asks a run to return. You can run that loop again. Destruction closes the executor, cancels unfinished work and resumes parked fibers on their owner thread. Retained executors and wakers can outlive the loop. During teardown, trying to acquire the current executor or start new loop-bound work with `spawn()` or `after()` on the closing loop fails at the call site. This is fatal by default and throws `ExecutorClosed` with xpp exceptions enabled. A retained executor can still receive a submission. `is_closed()` gives a snapshot. Use `executor.spawn(fn).join().into_result()` to handle `AsyncError::ExecutorClosed` if shutdown wins the race.

`runtime->request_stop()` closes admission through every executor and requests immediate termination of accepted tasks. `runtime->shutdown()` also joins the pool when called externally. A worker requests stop and returns so it can complete its current poll. With a caller-driven runtime the owner drives shutdown.

`runtime->shutdown(grace_ms)` closes admission, signals cooperative cancellation, then requests termination of remaining work at the deadline. Concurrent requests select the earliest deadline. Running polls and required cleanup can take longer. The runtime withdraws queued blocking jobs and waits for running calls to return. Calling shutdown from a blocking job on that runtime requests stop and lets the caller finish.

A task can close a socket registered on a separate event loop. The task's join and its parent's join wait for that loop to release the registration. The worker threads can exit before this happens, so the caller can finish `shutdown()` and then drive or destroy the separate loop. Await the join before reusing the port.

## Waiting inside tasks

Return a promise or a `.then()` chain from an ordinary task. In a C++20 coroutine, suspend with `co_await`. For sequential waits on a separate stack, return `xpp::fiber(fn)`. Calling `.await()` directly inside a task fails before polling, even for a ready result. This is fatal by default. With xpp exceptions enabled, the task's join propagates an uncaught `xpp::BlockingAwaitError`. See [Waiting for a promise](await.md) and [Scheduler internals](internals.md).
