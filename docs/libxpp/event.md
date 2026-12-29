# Event loops and thread binding

`xpp::EventLoop` owns a C event loop. `xpp::WaitScope` binds that loop to the current thread. Construct the loop first so that the scope leaves it before the loop is destroyed. The examples on this page work with C++11.

## Run a timer

```cpp
#include <xpp/event.h>
#include <xpp/panic.h>
#include <xpp/timer.h>

int main() {
    xpp::EventLoop loop;
    if (!loop) return 1;
    xpp::WaitScope scope(loop);
    int ticks = 0;
    xpp::Timer timer(1, [&] {
        if (++ticks == 3) loop.stop();
    });
    if (!timer) return 2;
    loop.run();
    XPP_ASSERT(ticks == 3, "loop should stop on the third tick");
}
```

Keep the timer in scope until its callback runs. Destroying the timer stops its registration. Calling `stop()` on the **loop** asks the outer run to return. The loop and its pending registrations remain available for another run.

## Choose a run mode

| `loop.run(mode)` | When control returns |
| --- | --- |
| `RunMode::Default` (default) | On stop or when there are no ready tasks, active handles, timers, pending events, posts or in-flight work |
| `RunMode::Once` | After at most one iteration. The next timer bounds the wait. With no timer the poll is nonblocking |
| `RunMode::NoWait` | After at most one nonblocking iteration |
| `RunMode::Wait` | After a single wait step. An idle loop can sleep until an event, timer, post or wake arrives |

`Wait` runs up to one ready task per step. The 16th consecutive ready step also polls for I/O with a zero timeout and services posts and timers. A wait step leaves stop requests for the outermost ordinary run. Recheck your completion condition after each step because unrelated events and coalesced wakes can also return control.

A task parked on a channel alone may outlive a default run. To wait for a particular result, use `.await()`. To accept future submissions on dedicated loop threads, [build a runtime with workers](promise/executor.md#start-a-runtime).

## Await a callback result

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/timer.h>

int main() {
    xpp::EventLoop loop;
    if (!loop) return 1;
    xpp::WaitScope scope(loop);
    auto pair = xpp::async<int>();
    xpp::Timer timer(1, 0, [&] { pair.second.resolve(42); });
    if (!timer) return 2;
    int value = pair.first.await();
    XPP_ASSERT(value == 42, "expected the timer callback's result");
}
```

On the main stack, a pending `.await()` drives the bound loop with `X_RUN_WAIT`. Inside `xpp::fiber`, it switches back to the current resumer and a later wake schedules the fiber on its owner. A thread without a bound loop can wait for a producer on another thread through a condition variable. See [Waiting for a promise](promise/await.md).

Inside a callback, resolve a promise or schedule work and return. A synchronous `.await()` there is fatal by default, even after rebinding the loop. Callbacks must handle errors before returning to libx. With [xpp exceptions enabled](promise/error.md#choose-an-exception-mode), an invalid wait throws `BlockingAwaitError`, and the C++ `Timer` and `PromiseWaker` wrappers report callback exceptions to the enclosing C++ run after batch cleanup.

## Wake an idle loop from another thread

```cpp
#include <xpp/event.h>
#include <xpp/runtime.h>
#include <xpp/sync/cancellation_token.h>

int main() {
    xpp::EventLoop loop;
    if (!loop) return 1;
    xpp::WaitScope scope(loop);
    auto runtime = xpp::Runtime::builder().workers(1).build();
    if (!runtime) return 1;
    xpp::sync::CancellationToken stop;
    auto job = runtime->spawn([stop, &loop] {
        stop.cancel();
        loop.wake();
    });
    while (!stop.is_cancelled()) {
        loop.run(xpp::RunMode::Wait);
    }
    job.join().await();
}
```

The worker signals the [cancellation token](channels/cancellation_token.md) before calling `wake()`. The token stores the stop request across polls. The wake interrupts a current or future poll. For a callback on the owner thread, use `xEventLoopPost(loop.handle(), fn, arg)` or submit a callable to a captured [Executor](promise/executor.md).

## Ownership and C interop

- The move-only `EventLoop` stores an `OwnedHandle<Destroy>`. Its deleter calls `xEventLoopDestroy`. Check `operator bool()` after construction. A moved-from loop holds an empty handle.
- `WaitScope` calls `xEventLoopEnter` and restores the previous binding with `xEventLoopLeave`. It stays on its original thread and cannot be copied or moved. Each nested scope restores exactly one previous loop.
- `EventLoop::current()` asserts that a loop is bound. Use `xEventLoopCurrent()` when an absent binding is expected. `loop.handle()` returns a borrowed C handle.
- Drive the loop, register I/O and timers, and destroy the scheduler on the owner thread. Moving the wrapper transfers ownership of the handle and preserves the scheduler's thread affinity.
- Other threads may call `wake()`, `stop()` and `xEventLoopPost()` while the handle is alive. Finish such calls before destroying the loop. An executor can outlive the loop and reports closure on subsequent submissions.

See the [C event loop](../libx/base/event.md) for external polling, signal handling and work submission.
