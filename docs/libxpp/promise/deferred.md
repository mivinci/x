# Deferred Resolution

[← Promise](./)

## Manual completion

`xpp::async<T>()` returns a move-only promise and resolver. Pass the resolver to the producer and keep the promise for one consumer. A producer can call `resolve` or `reject` on a [dedicated worker](executor.md#start-a-runtime). Keep the resolver object alive for the whole call, including the wake after publication.

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>

int main() {
    auto runtime = xpp::Runtime::builder().workers(1).build();
    if (!runtime) return 1;
    auto pending = xpp::async<int>();
    auto producer = runtime->spawn([](xpp::PromiseResolver<int> resolver) {
        resolver.resolve(42);
    }, std::move(pending.second));
    int result = pending.first.await();
    producer.join().await();
    XPP_ASSERT(result == 42, "expected the value published by the worker");
}
```

A loop-free caller sleeps on a condition variable if the result is pending. For a timer on this thread, bind a loop so the wait can drive it. Keep the callback timer alive until completion.

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/timer.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto pending = xpp::async<int>();
    xpp::Timer timer(1, 0, [&] { pending.second.resolve(42); });
    int value = pending.first.await();
    XPP_ASSERT(value == 42, "expected the value published by the timer");
}
```

## Publication and errors

The first completion claims the state, writes the value or failure, then publishes readiness. Later calls have no effect. Use `resolve()` for `async<void>()`. For an expected domain error, resolve a `Result<T, E>` containing `Err`.

Use `reject(xpp::AsyncError::Cancelled)` to report cancellation. In either mode, `std::move(promise).into_result().await()` returns `Err(AsyncError::Cancelled)` for that rejection. A direct `.await()` on a rejected promise is fatal by default. See [Handling a runtime failure](error.md#handle-a-runtime-failure).

With [xpp exceptions enabled](error.md#choose-an-exception-mode) (`XPP_ENABLE_EXCEPTIONS=1`), a producer can call `reject(std::current_exception())` inside a `catch` block to forward an exception from user code. A direct `.await()` or `co_await` rethrows it.

The resolver holds a weak reference. Once the consumer releases its state, a late completion simply drops its result. `is_pending()` is a thread-safe snapshot. A competing completion can win immediately after the check. Dropping the only resolver leaves an unresolved promise pending, so arrange a completion or explicit cancellation on every exit path.

For a reference result such as `async<int &>()`, keep the referenced object alive until the consumer has finished using it. Use owned values for [executor tasks](executor.md). See [Internals](internals.md) for the publication and wake protocol.
