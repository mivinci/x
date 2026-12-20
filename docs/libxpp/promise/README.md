# Promise\<T\> — Composable Deferred Values

[← libxpp](../)

## Introduction

Write the asynchronous API once, returning `xpp::Promise<T>`. A C++11 caller chains the next operation with `.then()`. A C++20 caller can use `co_await` on the same return type. Either implementation can call the other and return a promise to its caller.

Suppose `fetch_value()` returns a `Promise<int>`. Both versions of `compute` below take ownership of that promise, wait for it and double its value. The call site is `compute(fetch_value())`.

### C++11 with `.then()`

```cpp
xpp::Promise<int> compute(xpp::Promise<int> input) {
    return input.then([](int x) { return x * 2; });
}
```

### C++20 with `co_await`

```cpp
xpp::Promise<int> compute(xpp::Promise<int> input) {
    int x = co_await std::move(input);
    co_return x * 2;
}
```

The chain and the coroutine both use the caller's task and waker. A continuation runs once its input is ready. The coroutine starts on its first poll. Passing the input by value makes its lifetime explicit. Moving a call such as `fetch_value()` into a coroutine body also moves the call itself to the first poll, which matters for operations that start on construction.

### Driving the result

At a synchronous entry point, bind a loop with `WaitScope` and use `compute(fetch_value()).await()`. An independent fiber can also use `.await()` on its own stack.

```cpp
int result = xpp::fiber([]() {
    return compute(fetch_value()).await();
}).await();
```

## Execution and ownership

A `Promise<T>` is a move-only, single-consumer chain. `.then()` consumes its source, creates a lazy transformation and flattens a returned `Promise<U>`. `.discard()` preserves completion and exceptions while discarding any value, including on an existing `Promise<void>`. Drive a chain with `.await()`, `co_await` or `xpp::spawn`.

Dropping a chain releases the nodes and coroutine frames it owns. An independent task or fiber owns its own execution. Dropping its result stops observing it. To request cancellation of an executor task, keep its `JoinHandle`, call `abort()` and observe completion through `join()`. Pass owned captures to any independent work that can outlive the parent.

Each loop owns its runnable tasks and parked fibers. The owner performs every poll. Cross-thread producers publish results through a resolver and wake that loop. A `Runtime` provides several independent loop threads, with each submitted task pinned to one. See [Executors and tasks](executor.md).

Use `.await()` at the synchronous entry point or in a fiber function. It drives the bound loop, suspends the fiber or waits for a remote producer on a condition variable. Inside ordinary tasks, `xpp::work` callbacks, continuations, event callbacks and coroutines, `.await()` throws `xpp::BlockingAwaitError` before polling. Return a promise from a task or use `co_await` in a coroutine. See [Waiting for a promise](await.md).

## Architecture

```mermaid
flowchart TD
    source["One operation returns Promise&lt;T&gt;"]
    source --> chain["C++11 · .then(fn)"]
    source --> coro["C++20 · co_await"]
    chain --> node["Continuation or coroutine frame owns its input"]
    coro --> node
    node --> task["spawn / Executor task"]
    node --> sync["Synchronous .await()"]
    node --> fiber["Fiber .await()"]
    task --> poll["poll(cx) on the owner"]
    sync --> poll
    fiber --> poll
    poll -->|Some| done["Return a value to the caller"]
    poll -->|throws| failed["Propagate the exception"]
    poll -->|None| pending["Suspend with the waker registered"]
    pending --> ready["Producer publishes a result and wakes the waiter"]
    ready -->|task or fiber| queue["Owner loop ready queue"]
    queue --> poll
    ready -->|synchronous| wait["Wake the loop or condition variable"]
    wait --> poll
```

## Topics

- [Chaining with `.then()`](then.md) — transform a value or return another promise
- [C++20 coroutines](coroutine.md) — `co_await` and `co_return` with `Promise<T>`
- [`.await()` & Fiber](await.md) — waiting on a loop, in a fiber or on a separate thread
- [Executors and tasks](executor.md) — `spawn`, `JoinHandle`, `Executor` and `Runtime`
- [Error handling](error.md) — `Result`, exceptions, cancellation and recovery
- [Deferred Resolution](deferred.md) — `async()`, `PromiseResolver`, cross-thread resolve
- [Timers & Timeouts](timers.md) — `after(ms)`, timeout pattern with `race`
- [Combinators](combinators.md) — `all()`, `race()`, concurrent composition
- [Utilities](utils.md) — `try_next()`, sequential fall-through
- [Custom Adapters](adapter.md) — `adapt`, `work`, Adapter contract, `TimerAdapter`, `WorkAdapter`
- [Internals](internals.md) — `PromiseNode` hierarchy, waker system, `ResolveState`

## API Reference

### Promise\<T\>

| Member | Description |
| -------- | ------------- |
| `auto then(Func fn)` | Chain transform. If `fn` returns `Promise<U>`, auto-flattens to `Promise<U>` |
| `Promise<void> discard()` | Drop value, return `Promise<void>` |
| `ValueType await()` | Consume the promise and return its value (`xpp::Void` for `void`) or rethrow the failure |
| `operator bool()` | True if non-empty (holds a node) |

### PromiseResolver\<T\>

| Member | Description |
| -------- | ------------- |
| `void resolve(T v)` | Fulfill with value. Thread-safe. Silently drops if Promise destroyed |
| `void resolve()` | (void specialization) Fulfill with no value |
| `void reject(std::exception_ptr)` | Publish an exception to the consumer |
| `bool is_pending()` | Snapshot of whether the promise is alive and waiting for publication |

### Free Functions

| Function | Description |
| ---------- | ------------- |
| `operator co_await(Promise<T>&&)` | C++20 finds this overload through argument-dependent lookup. Use a temporary or `std::move(p)` |
| `resolve(v)` / `resolve()` | Immediately fulfilled value or completion |
| `spawn(fn)` / `spawn(promise)` | Queue a task on the current loop and return a result promise |
| `yield()` | Immediately-resolved `Promise<void>` |
| `fiber(fn)` | Run `fn` in a stackful fiber (64KB stack). Returns `Promise<decltype(fn())>` |
| `after(ms)` | Resolve after `ms` milliseconds. Returns `Promise<void>` |
| `lazy(fn)` | Wrap sync function as lazy promise; runs on first poll. T deduced from return type |
| `work(fn)` | Run func on thread pool. T deduced from return type |
| `adapt<T, Adapter>(args...)` | Custom adapter-backed promise |
| `async<T>()` | → `pair<Promise<T>, PromiseResolver<T>>` |
| `all(Promise<Ts>...)` | Wait for all → `tuple` or `void` |
| `race(Promise<T>, Promise<T>...)` | First ready input in poll order wins |
| `try_next(items, fn)` | Try each item sequentially, return first `ok` |
