# Deferred Resolution

[← Promise](./)

## Manual completion

`xpp::async<T>()` returns a move-only promise and resolver. Pass the resolver to the producer and keep the promise for one consumer. A producer can call `resolve` or `reject` on another thread. Keep the resolver object alive for the whole call, including the wake after publication.

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>

int main() {
    xpp::Runtime worker(1);
    auto pending = xpp::async<int>();
    auto producer = worker.spawn([](xpp::PromiseResolver<int> resolver) {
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

The first completion claims the state, writes the payload or exception, then publishes readiness. Later calls have no effect. Use `resolve()` for `async<void>()`. `reject(std::current_exception())` inside a catch block forwards the original failure. A consumer observes it through `.await()` or `co_await`.

The resolver holds a weak reference. Once the consumer releases its state, a late completion simply drops its result. `is_pending()` is a thread-safe snapshot. A competing completion can win immediately after the check. Dropping the only resolver leaves an unresolved promise pending, so arrange a completion or explicit cancellation on every exit path.

For a reference result such as `async<int &>()`, keep the referenced object alive until the consumer has finished using it. Use owned values for [executor tasks](executor.md). See [Internals](internals.md) for the publication and wake protocol.
