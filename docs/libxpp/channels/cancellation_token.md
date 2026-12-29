# CancellationToken

`xpp::sync::CancellationToken` is a copyable, one-shot signal. Share copies with tasks that should stop together. Calling `cancel()` on any copy sets the flag for all of them. Each default-constructed token starts an independent group.

| Method | Returns | Behavior |
| --- | --- | --- |
| `cancel() const` | `void` | Set the flag and wake waiters. Safe to repeat or call from another thread |
| `is_cancelled() const` | `bool` | Read the shared flag synchronously |
| `cancelled() const` | `Promise<void>` | Wait for the signal. Calls after cancellation are immediately ready |

## Wait from C++11

Each call to `cancelled()` creates an independent wait. A pending wait registers on its first poll and keeps the shared state alive. Dropping or timing out a wait removes that waiter. A cancellation concurrent with registration is visible either during the poll or through a wake. Here a [dedicated worker](../promise/executor.md#start-a-runtime) cancels the token.

```cpp
#include <xpp/event.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/sync/cancellation_token.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    xpp::sync::CancellationToken token;

    auto expired = xpp::timeout(0, token.cancelled()).await();
    XPP_ASSERT(!expired && !token.is_cancelled(), "timeout only drops the wait");

    auto runtime = xpp::Runtime::builder().workers(1).build();
    if (!runtime) return 1;
    auto wait = token.cancelled().then([] { return 42; });
    auto worker = runtime->spawn([token] { token.cancel(); });
    int result = wait.await();
    worker.join().await();
    XPP_ASSERT(result == 42 && token.is_cancelled(), "worker cancellation must reach the caller");
    token.cancelled().await();
}
```

## Stop a pending operation in C++20

A signal is cooperative. To stop a pending operation, race a wait against it. Both branches of [`race`](../promise/combinators.md) return the same type. Here `true` means shutdown won and `false` means the timer completed. When both are ready on the same poll, the first branch wins.

```cpp
#include <utility>

#include <xpp/event.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/tuple.h>

xpp::Promise<bool> wait_or_stop(xpp::sync::CancellationToken stop) {
    auto cancelled = stop.cancelled().then([] { return true; });
    auto timer = xpp::after(1000).then([] { return false; });
    co_return co_await xpp::race(std::move(cancelled), std::move(timer));
}

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    xpp::sync::CancellationToken stop;
    auto signal = xpp::after(1).then([stop] { stop.cancel(); });
    auto results = xpp::all(wait_or_stop(stop), std::move(signal)).await();
    XPP_ASSERT(xpp::get<0>(results), "expected cancellation before the timer");
}
```

`race` drops the losing promise. For a queued lock or channel acquisition this releases its place. For a [task join](../promise/executor.md), dropping the join relinquishes its result while the task continues. Keep the task handle to call `abort()`, or pass a token into the task and let it observe cancellation directly. A synchronous callback or system call already running can finish.

Dropping the last token handle leaves any pending wait alive. Signal shutdown explicitly. Once a group has stopped, create a new token for the next group.
