# C++20 coroutines

[← Promise](./)

With a C++20 compiler and `XPP_HAS_COROUTINES` enabled by `<xpp/compiler.h>`, a function returning `xpp::Promise<T>` can use `co_await` and `co_return`. Include `<xpp/promise.h>`. A coroutine starts suspended. The first poll runs its body, and each pending child lets the loop run other work.

## Await a value or completion

Use `co_await` on a temporary promise, or `co_await std::move(p)` to consume a named promise. A `Promise<void>` signals completion. A `Promise<T>` supplies a value of type `T`. Both work inside a task, where a synchronous `.await()` would throw `xpp::BlockingAwaitError`.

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
    int result = compute().then([](int x) { return x * 2; }).await();
    XPP_ASSERT(result == 42, "expected twice the coroutine result");
}
```

The outer `.await()` drives the loop from the synchronous entry point. Inside `compute()`, the timer and thread pool work suspend the coroutine independently. A continuation can transform the coroutine's result like any other promise.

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

The coroutine frame starts suspended. The first poll resumes it. At `co_await` the frame owns a `PromiseAwaiter<U>`, including the child node, a result slot and an exception slot. The outer node borrows a pointer to this awaiter through the type-erased `AwaitState` interface.

A ready child lets the parent resume in the same poll. A pending child registers the current waker and returns control to the caller. On the next wake the parent polls that child again. A child failure is rethrown at `await_resume()`, so a `try` block around `co_await` can handle it. Unhandled exceptions propagate to the consumer of the coroutine's result.

```cpp
#include <xpp/panic.h>
#include <xpp/runtime/executor.h>

xpp::Promise<bool> observe_cancel() {
    auto task = xpp::Executor::current().spawn([] { return xpp::after(60000); });
    task.abort();
    try {
        co_await task;
    } catch (const xpp::TaskCancelled &) {
        co_return true;
    }
    co_return false;
}

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    bool cancelled = observe_cancel().await();
    XPP_ASSERT(cancelled, "awaiting the aborted task should raise TaskCancelled");
}
```

Destroying a pending coroutine destroys its frame and the child awaiter in that frame. A completed frame is released at node destruction after final suspension. Pass a coroutine lambda directly to `spawn` so the task keeps the closure alive across suspensions. See [Executors and tasks](executor.md).
