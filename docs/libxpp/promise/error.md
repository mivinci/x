# Error handling

[← Promise](./)

A promise can deliver a value or propagate an exception. Use `Promise<Result<T, E>>` when the caller should handle an expected domain error as part of the return type. A rejected promise raises its exception at `.await()` or at the `co_await` expression. A continuation that throws skips later success callbacks.

## Handle a result in a chain

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>

enum class LookupError { Missing };
using Lookup = xpp::Result<int, LookupError>;

xpp::Promise<Lookup> lookup(int key) {
    if (key == 7) return xpp::resolve(Lookup(xpp::ok, 42));
    return xpp::resolve(Lookup(xpp::err, LookupError::Missing));
}

int main() {
    int value = lookup(8).then([](Lookup result) {
        if (result.is_ok()) return result.unwrap();
        XPP_ASSERT(result.unwrap_err() == LookupError::Missing, "expected a missing key");
        return 0;
    }).await();
    XPP_ASSERT(value == 0, "expected the fallback for a missing key");
}
```

`Result::unwrap()` requires a success and `unwrap_err()` requires an error. Check the variant first. A `Result` containing an error is still a ready value, so `.then()` receives it.

Use [`.and_then()`](then.md) when the next fallible step depends on a success. The callback may return a result or a promise of a result with the same error type. Use `.map_ok()` to transform a success or `.map_err()` to convert an error into a different domain. All three propagate a rejected promise without invoking the callback.

## Handle task exceptions

```cpp
#include <stdexcept>

#include <xpp/panic.h>
#include <xpp/runtime.h>

int main() {
    xpp::Runtime runtime(1);
    auto task = runtime.spawn([]() -> int {
        throw std::logic_error("invalid job");
    });
    try {
        task.join().await();
        return 1;
    } catch (const std::logic_error &) {
        runtime.shutdown();
    }
    XPP_ASSERT(runtime.executor().is_closed(), "shutdown should close the executor");
}
```

| Source | What the consumer observes |
| --- | --- |
| Callable, continuation, coroutine, fiber or worker throws | The original exception |
| `PromiseResolver::reject(exception)` | The exception stored in the supplied `std::exception_ptr` |
| A synchronous wait would reenter dispatch or block its own loop | `xpp::BlockingAwaitError` |
| A continuation returns an empty promise, or `.then()` consumes an empty source | `std::logic_error` |
| A task is cancelled before it completes | `xpp::TaskCancelled` |
| An executor rejects a new submission after closure | `xpp::ExecutorClosed` |
| A timer or work submission fails, for example without a bound loop | `std::runtime_error` |

A join is single-use. Dropping it relinquishes the result. An uncaught child failure still reaches the closest [scope or root](structured.md#joining-a-subtree).

A C++ [Timer](../timer.md) or a `PromiseWaker` callback can throw. The enclosing `EventLoop::run()` or synchronous wait rethrows the first exception after the C dispatcher finishes the batch. A runtime worker or a top-level raw C run logs the error. Callbacks supplied directly to the C API must catch their own exceptions.

## Recover inside a coroutine (C++20)

```cpp
#include <stdexcept>

#include <xpp/panic.h>
#include <xpp/promise.h>

xpp::Promise<int> run_job() {
    try {
        co_return co_await xpp::work([]() -> int {
            throw std::runtime_error("worker failed");
        });
    } catch (const std::runtime_error &) {
        co_return 0;
    }
}

int main() {
    xpp::EventLoop loop;
    if (!loop) return 1;
    xpp::WaitScope scope(loop);
    int value = run_job().await();
    XPP_ASSERT(value == 0, "expected the fallback after worker failure");
}
```

The coroutine awaiter saves an exception from polling and rethrows it in `await_resume()`. An enclosing `catch` in the coroutine gets the first chance to handle it.

## Try alternatives in order

`xpp::try_next(items, fn)` creates a callable. Invoke it once with `()` to start the chain. Supply a nonempty indexed collection. The callback returns `Promise<Result<T, E>>`. The chain returns the first success or the last error.

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/vec.h>

int main() {
    using Attempt = xpp::Result<int, int>;
    xpp::Vec<int> keys;
    keys.push(1);
    keys.push(2);
    auto attempt = xpp::try_next(std::move(keys), [](int key) {
        if (key == 1) return xpp::resolve(Attempt(xpp::err, key));
        return xpp::resolve(Attempt(xpp::ok, key));
    });
    auto result = attempt().await();
    XPP_ASSERT(result.is_ok() && result.unwrap() == 2, "the second key should succeed");
}
```

[File](../fs.md) and [network](../net/) operations use [`io::Result<T>`](../io/error.md). For example, a missing file is an `Err` value. A pending filesystem request cancelled by loop teardown raises `TaskCancelled`. A [cancellation token](../channels/cancellation_token.md) lets an application signal other operations explicitly.
