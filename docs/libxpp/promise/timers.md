# Timers and timeouts

[← Promise](./)

`xpp::after(ms)` is a free function in `<xpp/promise.h>`. It returns a `Promise<void>` and registers a one-shot timer immediately on the current loop. Enter the loop with a `WaitScope` before creating the promise. A delay of zero still goes through the timer queue.

## Apply a timeout

`xpp::timeout(ms, operation)` in `<xpp/promise/combinators.h>` takes a duration in milliseconds and consumes a `Promise<T>`. Move a named operation into the call. The returned promise carries an `xpp::Option<T>`, or `xpp::Option<xpp::Void>` for `void`.

Expiry yields `None`. Completion yields `Some(value)` or `Some(xpp::Void{})`. The option preserves move-only values, references and expected errors. For example, a lookup that reports a missing key returns `Some(Err(...))` when its [`Result`](error.md) is ready.

```cpp
#include <cassert>
#include <utility>

#include <xpp/promise/combinators.h>
#include <xpp/result.h>

enum class LookupError { Missing };
using Lookup = xpp::Result<int, LookupError>;

int main() {
    xpp::EventLoop loop;
    if (!loop) return 1;
    xpp::WaitScope scope(loop);

    auto pending = xpp::async<Lookup>();
    auto expired = xpp::timeout(5, std::move(pending.first)).await();
    assert(!expired && !pending.second.is_pending());

    auto missing = xpp::resolve(Lookup(xpp::err, LookupError::Missing));
    auto reply = xpp::timeout(0, std::move(missing)).await();
    assert(reply && reply.unwrap().is_err());
    assert(reply.unwrap().unwrap_err() == LookupError::Missing);
}
```

### When the clock starts

- Every poll checks the operation first. If both the operation and the timer are ready, the operation wins. A synchronous poll can run past the deadline.
- For a positive duration, the first **pending** poll starts a single timer on the current loop. Enter a `WaitScope` for that poll. An immediately ready result needs no timer. An operation such as `after(ms)` may already be running when you wrap it.
- `timeout(0, operation)` polls the operation once and drops it if pending, without registering a timer.

Completion stops the timeout timer. Expiry destroys the owned operation before the next `.then()` runs. Exceptions propagate through the promise. Passing an empty operation raises `std::logic_error` at the call.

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

## Timer lifetime

`TimerAdapter` gives each `xTimerStartManaged` registration its own resolver. The registration keeps that resolver alive until the owner dispatches the timer or cancels it.

| Event | Effect |
| --- | --- |
| Expiry | The callback resolves the promise and releases the resolver |
| Early promise destruction on the owner | The adapter stops the timer and the cancellation hook releases the resolver |
| Destruction on another thread | The adapter requests a stop on the owner. A late callback can safely observe that the consumer has gone away |
| Loop destruction with a pending timer | The cancellation hook rejects a surviving promise with `xpp::TaskCancelled` |
| Registration failure, including a missing loop | The promise reports `std::runtime_error` at the consuming poll |

A remote stop can race with expiry. The owner checks the registration ID before removing a timer, so a stale request cannot stop the next timer that reuses its storage.

## Deferred computation

`xpp::yield()` returns an immediately ready unit promise. `xpp::lazy(fn)` runs `fn` on its first poll. Use `after(0)` when the continuation should wait for a timer dispatch.

```cpp
#include <cassert>
#include <utility>

#include <xpp/promise/combinators.h>

int main() {
    auto ready = xpp::lazy([] { return xpp::yield(); });
    auto done = xpp::timeout(0, std::move(ready)).await();
    assert(done.is_some());
}
```
