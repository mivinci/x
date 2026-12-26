# Promise\<T\> — Composable Deferred Values

[← libxpp](../)

## Introduction

Write the asynchronous API once, returning `xpp::Promise<T>`. A C++11 caller chains the next operation with `.then()`. A C++20 caller can use `co_await` on the same return type. Either implementation can call the other and return a promise to its caller.

Include `<xpp/promise.h>` for `Promise<T>`, `Operation<T>`, [combinators](combinators.md) such as `all` and `race`, and utilities such as `try_next()`. You can also include `<xpp/select.h>` for `select`.

Both versions of `compute` take ownership of a `Promise<int>`, wait for it and double its value. The examples use a ready input. You can also pass a pending promise from an asynchronous operation.

### C++11 with `.then()`

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>

xpp::Promise<int> compute(xpp::Promise<int> input) {
    return input.then([](int x) { return x * 2; });
}

int main() {
    int answer = compute(xpp::resolve(21)).await();
    XPP_ASSERT(answer == 42, "expected double the input");
}
```

### C++20 with `co_await`

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>

xpp::Promise<int> compute(xpp::Promise<int> input) {
    int x = co_await std::move(input);
    co_return x * 2;
}

int main() {
    int answer = compute(xpp::resolve(21)).await();
    XPP_ASSERT(answer == 42, "expected double the input");
}
```

The chain and the coroutine both use the caller's task and waker. A continuation runs once its input is ready. The coroutine starts on its first poll. Passing the input by value makes its lifetime explicit. Moving a call such as `fetch_value()` into a coroutine body also moves the call itself to the first poll, which matters for operations that start on construction.

### Driving the result

An immediately ready input needs no event loop. For a local timer or I/O operation, bind the loop with `WaitScope` before starting the operation and drive it with `.await()` at the synchronous entry point. An independent [fiber](await.md#suspend-a-fiber) can also use `.await()` on its own stack.

## Execution and ownership

A `Promise<T>` is a move-only, single-consumer chain. `.then()` consumes its source, creates a lazy transformation and flattens a returned `Promise<U>`. `.discard()` preserves completion and failures while discarding any value, including on an existing `Promise<void>`. Drive a chain with `.await()` or `co_await`, or return it from a task factory.

Dropping a chain releases the nodes and coroutine frames it owns. Independent tasks and fibers can outlive their result promises. Dropping a pending `handle.join()` lets you retry it. Dropping the handle releases your control of the task. A [scope](structured.md) still waits for every child it admitted. Keep the `JoinHandle` to request cooperative cancellation with `cancel()` or termination with `abort()`. Pass [move-only callbacks](executor.md#move-only-callbacks) to transfer ownership of data that independent work needs.

With `Promise<Result<T, E>>`, use [`and_then`, `map_ok` and `map_err`](then.md) to propagate expected errors through a chain. In a coroutine, `co_await` gives you the same `Result<T, E>` to inspect. Use [`.into_result()`](error.md#handle-a-runtime-failure) to handle runtime failures such as cancellation in either exception mode.

A [`JoinSet<T>`](tasks.md) collects tasks in completion order and requests cancellation of unfinished tasks on destruction. Share a [`sync::Semaphore`](tasks.md#limit-concurrency-with-a-semaphore) across tasks to bound the number of operations in progress.

For a large input range, [`for_each_concurrent`](combinators.md#bounded-traversal) creates a child promise only when a slot opens. A fallible step can stop the batch by returning `Err`.

`Runtime::block_on` drives a root task on the caller's loop or on one pool worker. `xpp::spawn` and `Runtime::spawn` allow later polls on another worker. `Executor::spawn`, `xpp::spawn_local` and fibers keep their original loop. See [Executors and tasks](executor.md).

Use `.await()` at the synchronous entry point or in a fiber function. It drives the bound loop, suspends the fiber or waits for a remote producer on a condition variable. Inside ordinary tasks, `xpp::work` callbacks, continuations, event callbacks and coroutines, `.await()` fails before polling. This is fatal by default and raises `xpp::BlockingAwaitError` with [xpp exceptions enabled](error.md#choose-an-exception-mode). Return a promise from a task or use `co_await` in a coroutine. See [Waiting for a promise](await.md).

## Architecture

```mermaid
flowchart TD
    source["One operation returns Promise&lt;T&gt;"]
    source --> chain["C++11 · .then(fn)"]
    source --> coro["C++20 · co_await"]
    chain --> node["Continuation or coroutine frame owns its input"]
    coro --> node
    node --> task["Local or shared task"]
    node --> sync["Synchronous .await()"]
    node --> fiber["Fiber .await()"]
    task --> poll["One worker polls the task"]
    sync --> poll
    fiber --> poll
    poll -->|Some| done["Return a value to the caller"]
    poll -->|failure| failed["Propagate the failure"]
    poll -->|None| pending["Suspend with the waker registered"]
    pending --> ready["Producer publishes a result and wakes the waiter"]
    ready -->|task or fiber| queue["Shared scheduler or owner loop"]
    queue --> poll
    ready -->|synchronous| wait["Wake the loop or condition variable"]
    wait --> poll
```

## Topics

- [Chaining with `.then()`](then.md) — transform a value or return another promise
- [C++20 coroutines](coroutine.md) — `co_await` and `co_return` with `Promise<T>`
- [`.await()` & Fiber](await.md) — waiting on a loop, in a fiber or on a separate thread
- [Executors and tasks](executor.md) — `spawn`, `JoinHandle`, `Executor`, `Runtime` and move-only callbacks
- [Task scopes and cancellation](structured.md) — child lifetimes, deadlines, task-local values and cooperative scheduling
- [JoinSet and Semaphore](tasks.md) — collect tasks in completion order and limit concurrency with permits
- [Error handling](error.md) — `Result`, exceptions, cancellation and recovery
- [Deferred Resolution](deferred.md) — `async()`, `PromiseResolver`, cross-thread resolve
- [Timers & Timeouts](timers.md) — `after(ms)` and `timeout(ms, operation)`
- [Combinators](combinators.md) — poll order, branch cleanup and bounded traversal
- [Utilities](utils.md) — `try_next()`, sequential fall-through
- [Custom Adapters](adapter.md) — `adapt`, `work`, Adapter contract, `TimerAdapter`, `WorkAdapter`
- [Internals](internals.md) — `PromiseNode` hierarchy, waker system, `ResolveState`
- [Scheduler benchmarks](benchmarks.md) — task throughput, checkpoint costs, I/O latency and timer delays under load

## API Reference

### Promise\<T\>

| Member | Description |
| -------- | ------------- |
| `auto then(Func&& fn)` | Store a callback by value and flatten a returned `Promise<U>` |
| `and_then(fn)` | On `Ok`, chain a `Result<U, E>` or `Promise<Result<U, E>>` with the same error type |
| `map_ok(fn)` | Transform the success value synchronously, preserving errors |
| `map_err(fn)` | Transform the error synchronously, preserving successes |
| `into_result() &&` | Consume the promise and return `Promise<Result<T, AsyncError>>`. A borrowed `T &` becomes `T *`. |
| `Promise<void> discard()` | Drop value, return `Promise<void>` |
| `ValueType await()` | Consume the promise and return its value (`xpp::Void` for `void`). A rejection is fatal by default and rethrown with xpp exceptions enabled |
| `operator bool()` | True if non-empty (holds a node) |

### PromiseResolver\<T\>

| Member | Description |
| -------- | ------------- |
| `void resolve(T v)` | Fulfill with value. Thread-safe. Silently drops if Promise destroyed |
| `void resolve()` | (void specialization) Fulfill with no value |
| `void reject(AsyncError)` | Publish a runtime failure to the consumer |
| `void reject(std::exception_ptr)` | Publish an exception with xpp exceptions enabled |
| `bool is_pending()` | Snapshot of whether the promise is alive and waiting for publication |

### Free Functions

| Function | Description |
| ---------- | ------------- |
| `operator co_await(Promise<T>&&)` | C++20 finds this overload through argument-dependent lookup. Use a temporary or `std::move(p)` |
| `resolve(v)` / `resolve()` | Immediately fulfilled value or completion |
| `spawn(fn, args...)` | Submit an independent task to the current runtime and return a `JoinHandle<T>` |
| `spawn_local(fn, args...)` | Submit an independent task to the current loop and return a `JoinHandle<T>` |
| `yield()` | Immediately-resolved `Promise<void>` |
| `fiber(fn)` | With `XPP_FIBER` enabled, run the stored callable on a separate stack (64 KiB by default) and return a promise for its result |
| `after(ms)` | Resolve after `ms` milliseconds. Returns `Promise<void>` |
| `timeout(ms, operation)` | Return a promise of `Some(value)` on completion, `Some(xpp::Void{})` for `void`, or `None` on expiry |
| `repeat_while(fn)` | Run one `Promise<bool>` step at a time until a step returns `false` |
| `for_each_concurrent(items, limit, fn)` | Poll at most `limit` child promises while traversing the range |
| `lazy(fn)` | Call `fn` on the first poll and flatten a returned promise |
| `work(fn)` | Run the stored callable on the thread pool and return a promise for its synchronous result |
| `adapt<T, Adapter>(args...)` | Custom adapter-backed promise |
| `async<T>()` | → `pair<Promise<T>, PromiseResolver<T>>` |
| `all(Promise<Ts>...)` | Wait for all → `tuple` or `void` |
| `race(Promise<T>, Promise<T>...)` | First ready input in poll order wins |
| `try_next(items, fn)` | Try each item sequentially, return first `ok` |
