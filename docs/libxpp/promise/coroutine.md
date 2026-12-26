# C++20 coroutines

[← Promise](./)

With a C++20 compiler and `XPP_HAS_COROUTINES` enabled by `<xpp/compiler.h>`, a function returning `xpp::Promise<T>` can use `co_await` and `co_return`. Include `<xpp/promise.h>`. A coroutine starts suspended. The first poll runs its body, and each pending child lets the loop run other work.

## Await a value or completion

Use `co_await` on a temporary promise, or `co_await std::move(p)` to consume a named promise. A `Promise<void>` signals completion. A `Promise<T>` supplies a value of type `T`. Both work inside a task, where a synchronous [`.await()`](await.md#return-a-promise-from-an-asynchronous-task) is fatal by default and throws `xpp::BlockingAwaitError` with xpp exceptions enabled.

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>

xpp::Promise<void> delay() {
    co_await xpp::after(1);
    co_return;
}

xpp::Promise<int> compute() {
    co_await delay();
    int x = co_await xpp::work([] { return 20; });
    co_return x + 1;
}

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto result = compute().then([](int x) { return x * 2; }).into_result().await();
    if (result.is_err()) return 1;
    XPP_ASSERT(result.unwrap() == 42, "expected twice the coroutine result");
}
```

The outer `.await()` drives the loop from the synchronous entry point. Inside `compute()`, the timer and thread pool work suspend the coroutine independently. A runtime rejection skips the continuation and reaches `.into_result()`. A coroutine that returns a domain `Result<T, E>` delivers it as a value, including `Err`.

## Combine operations

`xpp::all` collects both results in argument order. `xpp::race` selects the first result observed ready and releases the losing branch. A worker can run to completion after its consumer goes away, so give the worker ownership of any data it needs.

```cpp
#include <xpp/bytes.h>
#include <xpp/panic.h>
#include <xpp/promise.h>

xpp::Promise<int> fetch_both() {
    auto [status, body] = co_await xpp::all(
        xpp::work([] { return 200; }),
        xpp::work([] { return xpp::Bytes::from("ok"); })
    );
    co_return status + static_cast<int>(body.size());
}

xpp::Promise<int> fetch_with_timeout() {
    co_return co_await xpp::race(
        fetch_both(),
        xpp::after(5000).then([] { return -1; })
    );
}

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    int result = fetch_with_timeout().await();
    XPP_ASSERT(result == 202, "expected status plus body size before timeout");
}
```

## Sequential waits in C++11

C++11 callers can [return a chain](then.md). Enabling `XPP_FIBER` also supports linear code on a separate stack. Start the fiber inside a `WaitScope`. Each pending wait yields to the fiber's current resumer.

```cpp
#include <xpp/fiber.h>
#include <xpp/panic.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    // Leave room for the first worker's startup under sanitizers.
    int result = xpp::fiber(256 * 1024, []() -> int {
        int x = xpp::resolve(1).await() + 1;
        return xpp::work([x] { return x * 2; }).await() - 3;
    }).await();
    XPP_ASSERT(result == 1, "unexpected fiber result");
}
```

## How suspension works

The coroutine frame starts suspended. The first poll resumes it. At `co_await` the frame owns a `PromiseAwaiter<U>`, including the child promise and a result slot. The outer node borrows a pointer to this awaiter through the type-erased `AwaitState` interface.

A ready child lets the parent resume in the same poll. A pending child registers the current waker and returns control to the caller. On the next wake the parent polls that child again. By default, a rejected child propagates its failure to the caller and the coroutine stays suspended. To handle a runtime rejection inside the coroutine in either mode, apply [`.into_result()`](error.md#handle-a-runtime-failure) to the child before `co_await`.

```cpp
#include <xpp/panic.h>
#include <xpp/runtime/executor.h>

xpp::Promise<bool> observe_cancel() {
    auto task = xpp::Executor::current().spawn([] { return xpp::after(60000); });
    task.abort();
    auto result = co_await task.join().into_result();
    co_return result.is_err() && result.unwrap_err() == xpp::AsyncError::Cancelled;
}

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    bool cancelled = observe_cancel().await();
    XPP_ASSERT(cancelled, "expected cancellation of the aborted task");
}
```

With [xpp exceptions enabled](error.md#choose-an-exception-mode) (`XPP_ENABLE_EXCEPTIONS=1`), the awaiter can also store an exception and rethrow it in `await_resume()`. A `try` block around `co_await` can then handle [an exception from user code](error.md#recover-inside-a-coroutine-c20). An uncaught exception reaches the consumer.

Destroying a pending coroutine destroys its frame and the child awaiter in that frame. A completed frame is released at node destruction after final suspension. Pass a coroutine lambda directly to `spawn` so the task keeps the closure alive across suspensions. See [Executors and tasks](executor.md).
