# Waiting for a promise

[← Promise](./)

Use `.await()` at a synchronous entry point or directly inside an `xpp::fiber`. It consumes the promise and returns its value, including a domain `Result` containing `Err`. A ready result needs no waker or loop, provided the call site permits a synchronous wait.

Use [`.into_result()`](error.md#handle-a-runtime-failure) before waiting to handle runtime rejections in either mode. A direct `.await()` on a rejected promise is fatal by default. With [xpp exceptions enabled](error.md#choose-an-exception-mode) (`XPP_ENABLE_EXCEPTIONS=1`), it rethrows the stored exception. An empty promise fails before any blocking-context check, fatally by default or with `std::logic_error` in exception mode.

## Where a pending wait runs

| Caller | How it waits | Who can make progress |
| --- | --- | --- |
| Synchronous caller with a `WaitScope` | Repeated `X_RUN_WAIT` steps | The current loop handles tasks, I/O, timers and remote wakes |
| `xpp::fiber` | Switch back to the current resumer | The resumer and other work on the loop |
| Thread without a loop | Condition variable | An independent producer, such as a runtime worker |

A wake records that the waiter should poll again. If it arrives between registration and parking, the waiter consumes the notification immediately. Waking a fiber queues it on its owner loop. The producer finishes on its own stack.

## Drive a loop

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto task = xpp::after(1).then([] { return 42; });
    auto answer = std::move(task).into_result().await();
    if (answer.is_err()) return 1;
    XPP_ASSERT(answer.unwrap() == 42, "unexpected timer result");
    XPP_ASSERT(!task, "into_result must consume the promise");
}
```

The scope binds the loop to the calling thread. An idle `X_RUN_WAIT` parks in the backend until an event or wake, even when the sole producer is another thread. `loop.stop()` controls a loop run. To finish a promise wait, settle the promise or cancel its enclosing task.

## Suspend a fiber

Enable the CMake option `XPP_FIBER` and link the `xpp` target. The callable begins immediately on a separate stack. A pending `.await()` returns control to whoever resumed that fiber. The loop later resumes the exact stack that parked, including when a sibling fiber produced the result.

```cpp
#include <xpp/fiber.h>
#include <xpp/panic.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto pair = xpp::async<int>();
    auto reader = xpp::fiber([&] { return pair.first.await() + 1; });
    auto writer = xpp::fiber([&] {
        pair.second.resolve(41);
        xpp::after(1).await();
    });
    int value = reader.await();
    writer.await();
    XPP_ASSERT(value == 42, "unexpected reader result");
}
```

Dropping the returned promise lets the fiber continue independently, so any references captured by the fiber must survive its execution.

If the loop shuts down or a parent aborts a parked fiber, the fiber resumes on its own stack. Use `.into_result().await()` **inside the fiber** to receive `Err(AsyncError::Cancelled)` and return normally so local destructors run. An unchecked wait interrupted this way is fatal by default. With xpp exceptions enabled, it throws `TaskCancelled`, and an exception escaping the fiber reaches its result promise.

## Return a promise from an asynchronous task

A synchronous wait occupies its caller's stack. If a producer blocks there waiting for space in a channel, the consumer that would make space may be waiting to resume on that same stack. Ordinary tasks, thread pool callbacks (`xpp::work`, `xWorkSubmit` and `xTaskSubmit`), `.then()` continuations, event callbacks and C++20 coroutine bodies forbid `.await()` even on a ready value. The check runs before the first poll, including on a promise returned by `.into_result()`. A violation is fatal by default. With xpp exceptions enabled, it throws `xpp::BlockingAwaitError` and leaves a named promise available to return or chain.

```cpp
#include <xpp/panic.h>
#include <xpp/task/spawn.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto answer = xpp::spawn([] {
        return xpp::after(1).then([] { return 42; });
    });
    auto result = answer.join().into_result().await();
    if (result.is_err()) return 1;
    XPP_ASSERT(result.unwrap() == 42, "unexpected task result");
}
```

In C++20, use `co_await` to suspend a coroutine and give control back to its poller. For sequential C++11 code, create an independent fiber. A task can return the promise from that fiber. The C API also supports explicit nested `xEventLoopRun` calls. The C++ wait rules apply at every dispatch depth.

## Wait on the owning loop

Keep the owning `WaitScope` active while waiting for a local task, fiber or timer. If polling discovers a pending result that needs another loop on the calling thread, `.await()` fails before sleeping. This is fatal by default. With xpp exceptions enabled, catch `BlockingAwaitError` and retry the named promise after re-entering its loop. A completed join with a transferable result can be read outside that scope. [Thread-bound results](executor.md#thread-bound-results) require a pinned consumer on their owning loop. A `Runtime` worker drives its own loop, so another thread can wait for its result without entering that loop.

A user-supplied `async<T>()` resolver can run anywhere. Its caller must arrange for the producer to make progress. A task waiting on its own join, for example, cannot complete. See [Executors and tasks](executor.md) and [C++20 coroutines](coroutine.md).
