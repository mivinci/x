# Timers and timeouts

[← Promise](./)

Include `<xpp/promise.h>` for the promise types and timeout helpers in this guide. `xpp::after(ms)` registers a one-shot timer immediately on the current loop and returns a `Promise<void>`. Enter the loop with a `WaitScope` before creating the promise. A delay of zero still goes through the timer queue.

## Apply a timeout

`xpp::timeout(ms, operation)` takes a duration in milliseconds and consumes a `Promise<T>`. Move a named operation into the call. The returned promise carries an `xpp::Option<T>`, or `xpp::Option<xpp::Void>` for `void`.

Expiry yields `None`. Completion yields `Some(value)` or `Some(xpp::Void{})`. The option preserves move-only values, references and expected errors. For example, a lookup that reports a missing key returns `Some(Err(...))` when its [`Result`](error.md) is ready.

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>

enum class LookupError { Missing };
using Lookup = xpp::Result<int, LookupError>;

int main() {
    xpp::EventLoop loop;
    if (!loop) return 1;
    xpp::WaitScope scope(loop);

    auto pending = xpp::async<Lookup>();
    auto expired = xpp::timeout(5, std::move(pending.first)).into_result().await();
    if (expired.is_err()) return 1;
    XPP_ASSERT(!expired.unwrap() && !pending.second.is_pending(),
               "expiry should drop the pending lookup");

    auto missing = xpp::resolve(Lookup(xpp::err, LookupError::Missing));
    auto reply = xpp::timeout(0, std::move(missing)).await();
    XPP_ASSERT(reply && reply.unwrap().is_err(), "a ready error should beat the timeout");
    XPP_ASSERT(reply.unwrap().unwrap_err() == LookupError::Missing, "expected a missing key");
}
```

Apply [`.into_result()`](error.md#handle-a-runtime-failure) to `timeout` to handle a runtime rejection from either the operation or the timer. Expiry then yields `Ok(None)`. A ready domain error yields `Ok(Some(Err(e)))`. A runtime failure yields `Err(AsyncError)`.

### When the clock starts

- Every poll checks the operation first. If both the operation and the timer are ready, the operation wins. A synchronous poll can run past the deadline.
- For a positive duration, the first **pending** poll starts a single timer on the current loop. Enter a `WaitScope` for that poll. An immediately ready result needs no timer. An operation such as `after(ms)` may already be running when you wrap it.
- `timeout(0, operation)` polls the operation once and drops it if pending, without registering a timer.

Completion stops the timeout timer. Expiry destroys the owned operation before the next `.then()` runs. Passing an empty operation fails at the call. This is fatal by default and throws `std::logic_error` with [xpp exceptions enabled](error.md#choose-an-exception-mode). In that mode, an exception from user code propagates through the promise.

Timing out `task.join()` releases the pending wait. Call `task.join()` again to retrieve the result. Use [`scope_for`](structured.md#deadlines-and-grace-periods) to apply a deadline to a whole subtree. Retain the [handle](executor.md#join-detach-and-abort) to request cancellation. Timing out [`jobs.join_next()`](tasks.md) leaves the group and its results available for another wait.

## Sequence delays

```cpp
#include <xpp/promise.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    xpp::after(10).then([] { return xpp::after(20); }).await();
}
```

The second timer starts when the first continuation runs. To start two timers together, create both before waiting and pass them to `xpp::all`. For periodic callbacks, [`xpp::Timer`](../timer.md) accepts a move-only callable and invokes the stored object on each tick.

## Test with a paused clock

`xpp::test::Runtime` binds its loop to the creating thread until shutdown or destruction. Its default paused clock starts at zero. Drive and destroy nested runtimes in stack order, innermost first. Other threads can read `rt.now_ns()` or `rt.now_ms()` and submit work through `rt.executor()`.

Use `xpp::test::Runtime rt(xpp::test::Clock::Real)` for a blocking test that races a timeout against a socket or disk operation. Manual clock controls require a paused clock. The [test runner](../testing.md) can also drive an entire Promise chain or coroutine.

`rt.run_until_idle()` drains ready work and due timers at the current time. `rt.advance(ms)` moves forward by the given duration, running continuations at each intermediate deadline. Here the first timer fires at 2 ms, so the next delay ends at 5 ms.

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/test/runtime.h>

int main() {
    xpp::test::Runtime rt;
    auto job = rt.spawn([&] {
        return xpp::after(2)
            .then([] { return xpp::after(3); })
            .then([&] { return rt.now_ms(); });
    });
    rt.run_until_idle();
    XPP_ASSERT(rt.now_ns() == 0 && !job.is_finished(), "job should still be pending at time zero");
    rt.advance(8);
    XPP_ASSERT(job.is_finished(), "job should finish within 8 ms");
    auto finished_at = job.join().await();
    XPP_ASSERT(finished_at == 5 && rt.now_ms() == 8, "unexpected completion time or clock reading");

    xpp::after(1).await();
    rt.block_on([] { return xpp::after(2); });
    XPP_ASSERT(rt.now_ms() == 11, "blocking waits should advance the clock by 3 ms");
}
```

Blocking `.await()` and `rt.block_on()` automatically skip to the next timer when the loop is idle. I/O and external producers run in real time. With no timer pending, a wait can block until an I/O event or a wake arrives.

Use [deterministic simulation](simulation.md) to control worker scheduling, packet delivery and node failures alongside timers.

The loop's timers, scope deadlines, service cleanup and `rt.shutdown(grace_ms)` use the same clock. Submitting a scoped `JoinSet` child to an executor with a different clock is fatal by default and throws `std::logic_error` with xpp exceptions enabled. Use independent roots when testing across different runtimes.

Call `run_until_idle()` and `advance()` outside dispatch. Both accept a final `max_turns` argument (default `100000`). Exhausting that budget is fatal by default and throws `std::runtime_error` with xpp exceptions enabled.

Use `rt.elapse(ms)` or `rt.elapse_ns(ns)` to simulate time spent inside a task or callback. Only the clock moves. Dispatch resumes on the next turn.

The first [scope](structured.md#deadlines-and-grace-periods) reaches its deadline while the child is queued. Even with 50 ms of grace, the child factory never runs, so `pending.first` is still available. In the second scope the child takes the promise and suspends. With zero grace, expiry drops the promise.

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/task.h>
#include <xpp/test/runtime.h>

int main() {
    xpp::test::Runtime rt;
    auto pending = xpp::async<void>();
    auto child = [&] { return std::move(pending.first); };

    auto queued = xpp::task::scope_for(2, [&](xpp::task::Scope group) {
        group.spawn(child);
        rt.elapse(2);
    }, 50).await();
    XPP_ASSERT(!queued && pending.first, "the queued child should expire before it starts");

    auto job = rt.spawn([&] {
        return xpp::task::scope_for(2, [&](xpp::task::Scope group) {
            group.spawn(child);
        });
    });
    rt.run_until_idle();
    XPP_ASSERT(!pending.first && pending.second.is_pending(), "child should be waiting");
    rt.advance(2);
    XPP_ASSERT(job.is_finished() && !pending.second.is_pending(),
               "expiry should drop the child's promise");
    auto result = job.join().await();
    XPP_ASSERT(!result, "expected the scope to time out");
}
```

## Timer lifetime

`TimerAdapter` gives each `xTimerStartManaged` registration its own resolver. The registration keeps that resolver alive until the owner dispatches the timer or cancels it.

| Event | Effect |
| --- | --- |
| Expiry | The callback resolves the promise and releases the resolver |
| Early promise destruction on the owner | The adapter stops the timer and the cancellation hook releases the resolver |
| Destruction on another thread | The adapter requests a stop on the owner. A late callback can safely observe that the consumer has gone away |
| Loop destruction with a pending timer | The cancellation hook rejects a surviving promise. `.into_result()` reports `AsyncError::Cancelled` |
| Failure to allocate the timer resolver | `.into_result()` reports `AsyncError::OutOfMemory` |
| Registration failure, including a missing loop | `.into_result()` reports `AsyncError::SubmissionFailed` |

A direct `.await()` on a rejected timer is fatal by default. With xpp exceptions enabled, it throws `xpp::TaskCancelled` for cancellation, `std::bad_alloc` for resolver allocation failure or a `std::runtime_error` for registration failure.

A remote stop can race with expiry. The owner checks the registration ID before removing a timer, so a stale request cannot stop the next timer that reuses its storage.

## Deferred computation

`xpp::yield()` returns an immediately ready unit promise. `xpp::lazy(fn)` runs `fn` on its first poll. Use `after(0)` when the continuation should wait for a timer dispatch.

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>

int main() {
    auto ready = xpp::lazy([] { return xpp::yield(); });
    auto done = xpp::timeout(0, std::move(ready)).await();
    XPP_ASSERT(done.is_some(), "yield should complete on the first poll");
}
```
