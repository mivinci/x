# Timers and timeouts

[← Promise](./)

`xpp::after(ms)` is a free function in `<xpp/promise.h>`. It returns a `Promise<void>` and registers a one-shot timer immediately on the current loop. Enter the loop with a `WaitScope` before creating the promise. A delay of zero still goes through the timer queue.

## Apply a timeout

```cpp
#include <cassert>
#include <xpp/promise_combinators.h>

int main() {
    xpp::EventLoop loop;
    if (!loop) return 1;
    xpp::WaitScope scope(loop);
    auto pending = xpp::async<int>();
    int result = xpp::race(
        std::move(pending.first),
        xpp::after(5).then([] { return -1; })
    ).await();
    assert(result == -1);
    pending.second.resolve(42);  // The consumer has already gone away.
}
```

`race` polls in argument order. If both inputs are ready on the same poll, the first argument wins. Destroying the losing timer promise requests a stop. If the other branch is a task's join promise, discarding it detaches the task. Keep its [join handle](executor.md) to request cooperative cancellation with `abort()`.

## Sequence delays

```cpp
xpp::after(10)
    .then([] { return xpp::after(20); })
    .await();
```

The second timer starts when the first continuation runs. To start two timers together, create both before waiting and pass them to `xpp::all`. For periodic callbacks, use [Timer](../timer.md).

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
int result = xpp::lazy([] { return 42; }).await();
int value = xpp::yield().then([] { return 1; }).await();
```
