# Promise combinators

[← Promise](./)

Include `<xpp/promise.h>` for `all()` to collect every value, `race()` to take the first ready input, `timeout()` to limit a wait, `repeat_while()` to run steps in sequence and `for_each_concurrent()` to process a range with a fixed number of active operations. For a changing set of independently scheduled tasks, use [`JoinSet`](tasks.md).

## `xpp::all(Promise<Ts>...)`

Waits for every input and collects the results in argument order in an `xpp::Tuple`. References stay references and owned values can be move-only. Use `xpp::get<I>(parts)` to borrow a value or `xpp::get<I>(std::move(parts))` to move it out. C++17 also supports structured bindings such as `auto [status, body] = response.await();`.

If every input has type `Promise<void>`, the result is a single `Promise<void>`. In a mixed tuple, each completion-only input contributes an `xpp::Void` element. Pass at least one promise.

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/tuple.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto response = xpp::all(
        xpp::after(1).then([] { return 200; }),
        xpp::resolve(xpp::String::from_utf8("ok"))
    );
    auto parts = response.await();
    auto& body = xpp::get<1>(parts);
    XPP_ASSERT(xpp::get<0>(parts) == 200 && body.is_ok() && body.unwrap() == "ok",
               "unexpected response status or body");

    xpp::Promise<void> done = xpp::all(xpp::after(1), xpp::after(2));
    done.await();

    auto mixed = xpp::all(xpp::yield(), xpp::resolve(42)).await();
    XPP_ASSERT(xpp::get<1>(mixed) == 42, "expected the value in the second slot");
}
```

## `xpp::race(Promise<T> first, Promise<Rest>...)`

Each scan checks inputs in argument order and returns the first ready result. If a scan exhausts its turn, the next poll resumes at the first unvisited input. When several branches are ready on the same poll, the earliest argument wins even if a later argument finished first. The node releases losing branches before invoking a continuation.

All inputs must have the same value type, which can be `void`. Here the second producer publishes first, but both results are ready when the caller polls.

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>

int main() {
    auto a = xpp::async<int>();
    auto b = xpp::async<int>();
    auto winner = xpp::race(std::move(a.first), std::move(b.first));
    b.second.resolve(20);
    a.second.resolve(10);
    int value = winner.await();
    XPP_ASSERT(value == 10, "the first input should win a tie");
}
```

## Select a branch

Include `<xpp/select.h>`. Use `XPP_SELECT` to handle different input types. Each pair contains a promise and a handler. A handler for a void input takes no argument. All handlers return the same result type, directly or wrapped in a promise. Only the winner's handler runs, after the losing promises have been released.

```cpp
#include <xpp/panic.h>
#include <xpp/select.h>
#include <xpp/sync/cancellation_token.h>

int main() {
    xpp::sync::CancellationToken stop;
    stop.cancel();
    auto choice = XPP_SELECT(
        (xpp::resolve(7), [](int value) { return value; }),
        (xpp::priority(stop.cancelled()), [] { return xpp::resolve(-1); }));
    int result = choice.await();
    XPP_ASSERT(result == -1, "the priority cancellation branch should win");
}
```

Priority inputs run first in declaration order. Each selection draws a fresh random order for ordinary inputs and keeps it across suspensions. Prefer `race` when all inputs have the same type and argument order should break ties. The function form accepts `xpp::select(xpp::make_pair(input, handler), ...)`. Move named promises into their pairs. Input expressions are evaluated when constructing the selection, so use `xpp::lazy` to defer side effects until polling.

In a coroutine, build the selection first, then use `co_await std::move(choice)`. This keeps the handler's captures in the selection across suspension. GCC 12 can destroy an owning lambda capture twice when the lambda is constructed directly inside a `co_await` expression.

## Resume an operation

Use `std::move(promise).into_operation()` when losing a selection or reaching a timeout should release only the wait. Each `op.wait()` produces a new promise. The first poll claims exclusive access. A dropped pending wait releases that claim and keeps the operation's progress, including any held resource or buffer.

```cpp
#include <xpp/io/simplex.h>
#include <xpp/io/utils.h>
#include <xpp/panic.h>
#include <xpp/promise.h>

int main() {
    auto pipe = xpp::io::simplex(2);
    char data[2] = {};
    auto read = xpp::io::read_exact(pipe.first, data, sizeof(data)).into_operation();
    pipe.second.write("A", 1).await().unwrap();
    auto pending = xpp::timeout(0, read.wait()).await();
    XPP_ASSERT(!pending && data[0] == 'A', "timeout should preserve the first byte");
    pipe.second.write("B", 1).await().unwrap();
    auto complete = read.wait().await();
    XPP_ASSERT(complete && data[0] == 'A' && data[1] == 'B', "expected AB after resuming");
}
```

Keep borrowed buffers and handles alive for the entire operation. An outstanding wait retains the operation even if its handle is dropped. A value or rejection consumes the operation. Polling a second concurrent wait or a wait after consumption is fatal by default and throws `std::logic_error` with [xpp exceptions enabled](error.md#choose-an-exception-mode). Releasing the last owner drops the underlying promise. Effects already committed, such as bytes written, remain visible.

## `xpp::timeout(ms, operation)`

The operation gets the first poll on every turn and wins ties. The timer starts on the first pending poll for a positive duration. Zero allows exactly one poll. A ready input yields `Some(value)` or `Some(xpp::Void{})`. Expiry yields `None`. An input that returns `None` itself produces `Some(None)`. See [Timers and timeouts](timers.md#apply-a-timeout) for a complete example.

## `xpp::repeat_while(fn)`

Use `repeat_while` for a C++11 loop that could run for an arbitrary number of frames. It owns the callable and at most one child promise. The first poll calls `fn()`. A completed `Promise<bool>` with `true` starts another step, and `false` completes the outer `Promise<void>`. A suspended step resumes in place. The implementation yields after 64 immediately ready steps in one poll.

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    unsigned frames = 0;
    auto reading = xpp::repeat_while([&] {
        return xpp::resolve(++frames < 1000);
    });
    XPP_ASSERT(frames == 0, "loop started before the first poll");
    reading.await();
    XPP_ASSERT(frames == 1000, "expected 1000 frames");
}
```

A move-only function object can own the connection and its buffers. Each step can borrow that state across suspension. Dropping the loop destroys the pending step before the callable. A rejected step rejects the outer promise. Returning an empty step promise is fatal by default and throws `std::logic_error` with xpp exceptions enabled. For fallible I/O, inspect the [transfer result](../io/utils.md#exact-transfers) before deciding whether to continue.

## Bounded traversal

`xpp::for_each_concurrent(items, limit, fn)` calls `fn(item)` in input order, starting on the first poll. The iterator overload takes `(first, last, limit, fn)`. Each active promise runs on the caller's task. A free slot can take the next item even while the first item is still pending. Only active children need storage, up to `limit` entries.

| Step type | Batch result |
| --- | --- |
| `Promise<void>` | `Promise<void>` completes after every item |
| `Promise<Result<void, E>>` | `Promise<Result<void, E>>` returns `Ok` on success or the first observed `Err` |

This C++11 example schedules two delays at a time. Each callback updates its own element and reports an invalid delay through `Result`. The caller checks the outer result for a runtime failure and the inner result for an invalid delay.

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>

enum class Failure { InvalidDelay };
using Outcome = xpp::Result<void, Failure>;

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    int delays[] = {5, 1, 2, 1};
    auto batch = xpp::for_each_concurrent(delays, 2, [](int &ms) {
        if (ms < 0) return xpp::resolve(Outcome(xpp::err, Failure::InvalidDelay));
        return xpp::after(ms).then([&ms] {
            ms = 0;
            return Outcome(xpp::ok);
        });
    });
    XPP_ASSERT(delays[0] == 5, "delay changed before the first poll");
    auto result = std::move(batch).into_result().await();
    if (result.is_err()) return 1;
    if (result.unwrap().is_err()) return 2;
    for (int ms : delays) XPP_ASSERT(ms == 0, "expected every delay to finish");
}
```

Keep a named range, its iterators and any borrowed elements valid until completion or cancellation. The batch stores the callable by value and accepts a move-only rvalue. A coroutine callback can borrow that callable across suspension. A positive limit is required even for an empty range. Zero and an empty step promise are fatal by default. With xpp exceptions enabled, zero throws `std::invalid_argument` and an empty step promise throws `std::logic_error`.

On a domain `Err`, traversal stops pulling items and releases the other active promises before the downstream continuation runs. Completion order depends on polling. A runtime rejection stops the batch. With xpp exceptions enabled, an exception from user code also stops the batch and propagates to the consumer. Dropping the batch, including through [`timeout`](timers.md#apply-a-timeout), also drops its children. Already completed writes stay visible and an independently spawned task follows its own [cancellation rules](executor.md#join-detach-and-abort).

A step that submits [thread-pool work](adapter.md) should move or copy its inputs into the worker. A running worker can outlive cancellation of the batch. When waiting synchronously across loops, any runnable child can free a slot or report an error. If only another loop on this thread can make progress, [`.await()` fails](await.md#wait-on-the-owning-loop). This is fatal by default. With xpp exceptions enabled, catch `BlockingAwaitError`, re-enter that loop's `WaitScope` and retry the pending promise.

To collect a report for every item, handle each result in the step and return `Promise<void>`. The [HTTP batch example](../#build-the-example-applications) uses this pattern to continue after individual failures.

## How waker sharing works

Children share the parent's scheduling budget. A wake from any child asks the consumer to poll the parent again. A large group can split a scan across turns and remember a wake from an earlier part of the scan. `all` skips completed children. `race` and `timeout` stop polling as soon as they find a winner.

## Waiting for a winner

On an entered loop's main stack, `.await()` drives `X_RUN_WAIT` and checks its notification between steps. A shorter timer can wake the waiter while a longer timer is still registered. A waiting fiber switches back to its current resumer until the scheduler dispatches it.

## Branch cleanup

`race` and `timeout` destroy losing branches before the next continuation runs. `all`, `race` and `timeout` treat a returned `Result<T, E>` as a normal completion, including when `is_err()` is true.

When a child rejects during polling, the combined promise propagates that failure. Apply [`.into_result()`](error.md#handle-a-runtime-failure) to the combined promise to release the remaining branches before handling a runtime failure. Applying it to an input makes a runtime failure on that branch a ready `Err`.

| Node | Destructor behavior |
| ------ | --------------------- |
| `TimerAdapter` | Requests a stop for the original timer ID |
| `WorkAdapter` | Requests cancellation if the work handle is still live. Running work can finish |
| `AdapterPromiseNode` | Releases its result state. A late resolver checks the weak reference |
| `handle.join()` | Releases the pending wait. The task continues and the handle can issue a fresh wait |
| `JoinSet::join_next()` | Releases the wait. The set keeps all unconsumed results and running tasks |
| `Semaphore::acquire()` | Removes a queued waiter or returns its reserved permit |
| `Semaphore::with_permit(fn)` | Drops the guarded operation and returns any held permit |
| `for_each_concurrent` | Drops every active child before destroying the callable |
| `ImmediatePromiseNode` | No cleanup needed |
| `TransformPromiseNode` | Destroys dependency chain |

Keep callback arguments valid until their underlying operation releases them. See [Custom adapters](adapter.md) and [Join, detach and abort](executor.md#join-detach-and-abort).

## Comparison with Other Languages

| Feature | xpp | JS | Rust | folly |
| --------- | ----- | ----- | ------ | ------- |
| `all` | `all(p1, p2)` → `tuple` | `Promise.all` → `array` | `try_join` → `tuple` | `collect` → `vector` |
| `race` | `race(p1, p2)` → first | `Promise.race` → first | `select` → first | `any` → first |
| Heterogeneous `all` | Yes (tuple) | No | Yes (tuple) | No |
| Loser cleanup | Destructor | GC | `Drop` | Destructor |
| Executor needed | No | Yes | Yes | Yes |
