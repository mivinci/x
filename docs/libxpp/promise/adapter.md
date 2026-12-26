# Custom adapters

[← Promise](./)

Use `xpp::adapt<T, Adapter>(args...)` to expose a callback-based operation as a `Promise<T>`. Include `<xpp/promise.h>`. The node constructs the adapter immediately with a `PromiseResolver<T>` and the forwarded arguments. Polling observes the result. Use `xpp::lazy` if submission itself should wait until the first poll.

## A one-shot callback with cleanup

This C++11 adapter returns an integer after a delay. A successful registration transfers the callback argument to the C timer. Exactly one of the fire or cancellation callbacks releases it. On failure the constructor retains the argument and rejects the promise.

```cpp
#include <exception>
#include <stdexcept>
#include <utility>

#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/promise.h>

class DelayedNumber {
    struct Pending {
        xpp::PromiseResolver<int> resolver;
        int value;
    };
    xTimer timer;

    static void fire(void *arg) {
        xpp::Own<Pending> pending(static_cast<Pending *>(arg));
        pending->resolver.resolve(pending->value);
    }

    static void cancel(void *arg) {
        xpp::Own<Pending> pending(static_cast<Pending *>(arg));
        if (pending->resolver.is_pending())
            pending->resolver.reject(std::make_exception_ptr(xpp::TaskCancelled()));
    }

public:
    DelayedNumber(xpp::PromiseResolver<int> resolver, int number, uint64_t ms) {
        xpp::Own<Pending> pending(new Pending{std::move(resolver), number});
        timer = xTimerStartManaged(&fire, pending.get(), &cancel, ms, 0);
        if (timer) {
            pending.release();
        } else {
            pending->resolver.reject(
                std::make_exception_ptr(std::runtime_error("timer registration failed")));
        }
    }
    DelayedNumber(const DelayedNumber &) = delete;
    DelayedNumber &operator=(const DelayedNumber &) = delete;
    ~DelayedNumber() {
        if (timer) xTimerStop(timer);
    }
};

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto result = xpp::adapt<int, DelayedNumber>(42, 1);
    int value = result.await();
    XPP_ASSERT(value == 42, "timer delivered the wrong number");
}
```

The timer handle identifies one registration. A stop on the owner removes that registration immediately. A stop from another thread posts a request, and expiry can win the race. Keeping the callback payload separate from the adapter lets either callback finish after the adapter is gone. The built-in `xpp::after(ms)` uses the same pattern. See [Timer ownership in libx](../../libx/base/event.md).

## Resolver lifetime

The node keeps the strong reference to the result state. Its destructor releases that reference before destroying the adapter. A synchronous cancellation callback then sees an expired resolver. A producer that already upgraded its weak reference can finish publishing safely. The first call to `resolve(value)`, `resolve()` for `void`, or `reject(exception)` claims completion.

The resolver protects the result state. Your adapter must also arrange for any callback argument, borrowed buffer and external resource to survive their last use. A captured `this` pointer requires a guarantee that callbacks have finished before destruction. For manual completion without an owned operation, use [`async<T>()`](deferred.md).

## Thread-pool work

`xpp::work(fn)` submits immediately to the current loop's task group. It copies an lvalue callable or moves an rvalue into a worker context. The worker publishes the return value or the original exception. Submission failure produces a rejected promise. A continuation runs on the consumer's poll thread.

Use a dedicated [`xpp::WorkPool`](executor.md#isolate-synchronous-work) when a group of synchronous calls needs its own thread limit and queue capacity.

Use the worker for synchronous operations. Calling `.await()` inside `fn` throws `xpp::BlockingAwaitError` before polling, even on a ready promise. This prevents workers from waiting on other jobs queued behind them in the same bounded pool. Chain asynchronous operations on the promise returned by `work`.

The C `xWork` handle is borrowed until dispatch. The built-in adapter shares the handle under a mutex with the loop's completion and cancellation callbacks. Each callback clears it before releasing the context. This prevents a delayed destructor from cancelling a new job in a recycled slot.

The worker checks for a live consumer before invoking the callable. Dropping a queued promise on another thread also skips work that has yet to start. A running worker may continue after its promise is dropped, even if the enclosing task was aborted. Capture data by value or keep shared ownership through worker completion. A retained promise can deliver its worker's result after loop destruction. The loop's done or cancel callback owns final cleanup. For raw C submission, release the context yourself if `xWorkSubmit` returns `NULL`.
