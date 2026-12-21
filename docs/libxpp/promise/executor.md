# Executors and tasks

[← Promise](./)

An `Executor` submits work to **one event loop**. The thread driving that loop polls the task, runs its continuations and destroys its pending chain. An `xpp::Runtime` starts a fixed number of those loops, each with a dedicated thread. Both use the same per-loop ready queue. The API in `<xpp/executor.h>` works with C++11 and with fibers enabled or disabled.

## Run tasks on the current thread

Create a `WaitScope` on the thread that owns the loop. `Executor::current()` captures that loop. Submission queues the first poll, so the callable runs when the owner drives the loop.

```cpp
#include <cassert>
#include <xpp/executor.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto executor = xpp::Executor::current();
    auto task = executor.spawn([executor] {
        assert(executor.is_current());
        return xpp::after(1).then([] { return 42; });
    });
    int answer = task.join().await();
    assert(answer == 42);
}
```

`join()` transfers a single result promise. At a synchronous entry point, `.await()` drives the bound loop. A pending task on this thread requires its owning `WaitScope`. If that scope has ended or another loop is bound, `.await()` throws `xpp::BlockingAwaitError`. A named result promise can be retried with the owner bound. A completed join or a join driven by a worker thread also works without a local loop.

`loop.run()` in default mode returns when stopped or when there are no ready tasks, posts, timers, active handles or in-flight work. A task suspended on a channel alone can outlive that call. To wait for a particular result, await its join. For a service that must accept future submissions while idle, use `Runtime` or drive `RunMode::Wait` with an explicit exit condition.

## Submit across threads

An executor is copyable and safe to pass to another thread. `Runtime::executor()` selects the next loop round-robin. Reuse an executor to pin related work to one thread. `Runtime::spawn(fn)` is shorthand for `runtime.executor().spawn(fn)`. Each task stays on the loop that accepted it, including after a wake from another thread.

```cpp
#include <cassert>
#include <thread>
#include <xpp/executor.h>

int main() {
    xpp::Runtime runtime(2);
    auto first = runtime.executor();
    auto second = runtime.executor();
    auto a = first.spawn([] { return std::this_thread::get_id(); });
    auto b = second.spawn([] { return std::this_thread::get_id(); });
    auto owner = a.join().await();
    auto other = b.join().await();
    assert(owner != other);

    auto task = first.spawn([owner] {
        return xpp::after(1).then([owner] {
            return owner == std::this_thread::get_id();
        });
    });
    bool stayed_on_owner = task.join().await();
    assert(stayed_on_owner);
    runtime.shutdown();
    assert(first.is_closed());
}
```

Create timers, sockets and other loop-bound operations **inside** the submitted callable. Capture owned data by value, or arrange a lifetime and synchronization for shared references. Return an owned value, `void` or a promise of either. A returned promise is flattened. The result may be moved and destroyed by the joining thread.

Use `xpp::work(fn)` for a blocking operation. Its function runs on a separate task pool. A blocking system call made directly in an executor task delays all tasks and I/O on that worker.

## Choose a submission API

| Call | Where it runs | Result |
| --- | --- | --- |
| `xpp::spawn(promise)` | Current loop | `Promise<T>` |
| `xpp::spawn(fn)` | Current loop, deferred first poll | `Promise<T>` |
| `executor.spawn(fn)` | Selected loop | `JoinHandle<T>` |
| `runtime.spawn(fn)` | Next worker loop | `JoinHandle<T>` |
| `jobs.spawn(fn)` / `jobs.spawn_on(executor, fn)` | Current or selected loop | `void`. Collect results with [`JoinSet<T>::join_next()`](tasks.md) |
| `xpp::fiber(fn)` | Current loop, starts immediately on a separate stack | `Promise<T>` |

## Move-only callbacks

`.then()`, `xpp::lazy`, `xpp::work`, `xpp::fiber` (when enabled), the callable forms of `spawn`, `JoinSet::spawn_on` and `Semaphore::with_permit` store callbacks by value. They copy lvalues and move rvalues. Pass a temporary or use `std::move` on a named move-only callback. The stored object is invoked as an lvalue, so it can define `operator() &`.

In C++11 a functor can own its input with [`xpp::Own`](../smart-pointers/own.md). Here the task keeps the functor alive while its returned promise waits on the timer. The continuation can read the input through `this` after suspension.

```cpp
#include <cassert>
#include <utility>

#include <xpp/executor.h>
#include <xpp/own.h>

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
    assert(answer == 42);
}
```

The same lifetime rule applies when `.then()` or `xpp::lazy` flattens a returned promise. Move ownership into any separately spawned work that can outlive the chain.

For C++20 coroutine lambdas, pass the callable itself to `spawn`. The task then keeps the closure alive across suspensions. When you pass an already-created coroutine promise, its frame may still borrow the original closure. Keep that closure alive until completion or use a named coroutine taking its parameters by value.

## Join, detach and abort

- A `JoinHandle<T>` is move-only. Call `join()` once. The result supports `.then()`, `.await()`, `co_await` and the promise combinators. The handle can still call `abort()` after `join()`.
- Dropping a handle before calling `join()`, or dropping the transferred join promise, **detaches** the task. A join that loses a `race()` or expires in `timeout()` also detaches. A transferred join promise remains usable if you drop just the handle.
- A [`JoinSet`](tasks.md) requests cancellation of unfinished tasks on destruction. Dropping one `join_next()` wait leaves those tasks in the set.
- `abort()` is idempotent and cooperative. A queued task can be cancelled before it starts. A pending task wakes and releases its chain on the owner. An active poll can finish first. Running worker functions, unrelated spawned tasks and separately started fibers have independent lifetimes.
- A task exception reaches the join with its original type. Cancellation before completion gives `xpp::TaskCancelled`. Submission to a closed executor gives `xpp::ExecutorClosed`.
- Consuming an empty promise with `.await()`, `co_await` or `xpp::spawn(promise)` raises `std::logic_error` at that call. A callable passed to `spawn(fn)` runs later. If it returns an empty promise, the exception reaches the result of `xpp::spawn(fn)` or the join promise of `Executor::spawn(fn)` and `Runtime::spawn(fn)`.

If an executor task returns `xpp::fiber(fn)`, the task waits on the fiber's result. Aborting the task can release the outer callable while the fiber is still parked. Move owned data into `fn` or capture an owning handle by value. A reference to the outer callable's captures can expire before the fiber resumes. The same lifetime rule applies to a worker function already running in `xpp::work`.

This task waits for a producer. When the [timeout](timers.md#apply-a-timeout) expires, the producer still has a consumer. The retained handle lets the caller request cancellation. Driving the loop then releases the pending chain.

```cpp
#include <cassert>
#include <utility>

#include <xpp/executor.h>
#include <xpp/promise_combinators.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto signal = xpp::async<void>();
    auto task = xpp::Executor::current().spawn([&signal] {
        return std::move(signal.first);
    });
    loop.run(xpp::RunMode::NoWait);
    auto done = xpp::timeout(1, task.join()).await();
    assert(!done && signal.second.is_pending());
    if (!done) task.abort();
    loop.run();
    assert(!signal.second.is_pending());
}
```

## Stop and destroy

`EventLoop::stop()` asks a run to return. You can run that loop again. Destruction closes the executor, cancels unfinished work and unwinds parked fiber stacks on their owner thread. Retained executors and wakers can outlive the loop. During teardown, trying to acquire the current executor or start new loop-bound work with `spawn()` or `after()` throws `ExecutorClosed` at the call site. A previously retained executor reports that error through its join. Check `is_closed()` for a snapshot and handle the result of submission if shutdown can race with it.

`Runtime(n)` requires `n > 0`. `request_stop()` closes admission and wakes every worker. `shutdown()` additionally joins the workers when called from outside the runtime. On a worker it requests stop and returns so the worker can finish its current call. The destructor initiates shutdown as well. A worker executing a long synchronous function must return before shutdown can finish.

## Waiting inside tasks

Return a promise or a `.then()` chain from an ordinary task. In a C++20 coroutine, suspend with `co_await`. For sequential waits on a separate stack, return `xpp::fiber(fn)`. Calling `.await()` directly inside a task raises `xpp::BlockingAwaitError` before polling, including for a ready result. The task's join propagates an uncaught error. See [Waiting for a promise](await.md) and [Scheduler internals](internals.md).
