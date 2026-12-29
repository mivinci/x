# Error handling

[← Promise](./)

When an API returns a [`Result<T, E>`](../result.md) or [`Option<T>`](../option.md), check it for a domain error or an absent value. A promise delivers either type as an ordinary value. Use [`.into_result()`](#handle-a-runtime-failure) to handle runtime failures such as cancellation.

## Choose an exception mode

The xpp headers default to `XPP_HAS_EXCEPTIONS=0`, even when the compiler enables exceptions. Your application can still use exceptions in its own code. In this mode, catch any exceptions inside callbacks before they reach xpp. On GCC and Clang, the bundled examples use `-fno-exceptions` by default.

To propagate exceptions through xpp, configure CMake with `-DXPP_ENABLE_EXCEPTIONS=ON` or compile directly with `-DXPP_ENABLE_EXCEPTIONS=1`. This requires compiler exception support and sets `XPP_HAS_EXCEPTIONS` to `1` in `<xpp/compiler.h>`. This mode also declares the exception types `TaskCancelled`, `ExecutorClosed`, `WorkPoolFull` and `BlockingAwaitError`. Use the same xpp mode in every translation unit.

Calling `.await()` directly on a rejected promise is fatal by default. Use [`xpp::set_throw_handler`](../panic.md#fatal-error-handler) to customize fatal error reporting. With xpp exceptions enabled, `.await()` and `co_await` rethrow the stored exception.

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

## Handle a runtime failure

`Promise<T>::into_result() &&` consumes the promise and returns `Promise<Result<T, AsyncError>>` in either mode. Call it on a temporary or move a named promise. For `Promise<void>`, the result is `Result<void, AsyncError>`. A borrowed `Promise<T &>` yields `Result<T *, AsyncError>`. The original owner must keep the referenced value alive.

A producer can call `PromiseResolver<T>::reject(AsyncError)`. This caller treats cancellation as normal completion.

```cpp
#include <utility>

#include <xpp/promise.h>

int main() {
    auto pending = xpp::async<void>();
    pending.second.reject(xpp::AsyncError::Cancelled);

    auto result = std::move(pending.first).into_result().await();
    if (result.is_ok()) return 0;
    return result.unwrap_err() == xpp::AsyncError::Cancelled ? 0 : 1;
}
```

`.into_result()` converts only the runtime failures represented by `xpp::AsyncError` — `Cancelled`, `ExecutorClosed`, `WorkPoolFull`, `OutOfMemory` and `SubmissionFailed`. Some allocation failures are fatal. With xpp exceptions enabled, ordinary exceptions from user code still propagate.

For `Promise<Result<T, E>>`, the outer result reports runtime failure and the inner result carries the domain outcome. In the [lookup example](#handle-a-result-in-a-chain), `lookup(8).into_result().await()` yields `Ok(Err(LookupError::Missing))`.

## Handle task exceptions

[Runtime startup](executor.md#start-a-runtime) returns a checked result in both modes. The task and coroutine examples below require `XPP_HAS_EXCEPTIONS=1`. A continuation that throws skips later success callbacks.

```cpp
#include <stdexcept>

#include <xpp/panic.h>
#include <xpp/runtime.h>

int main() {
    auto runtime = xpp::Runtime::builder().workers(1).build();
    if (!runtime) return 1;
    auto task = runtime->spawn([]() -> int {
        throw std::logic_error("invalid job");
    });
    try {
        task.join().await();
        return 1;
    } catch (const std::logic_error &) {
        runtime->shutdown();
    }
    XPP_ASSERT(runtime->executor().is_closed(), "shutdown should close the executor");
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

[File](../fs.md) and [network](../net/) operations use [`io::Result<T>`](../io/error.md). A missing file is an `Err` in the I/O result. If loop teardown cancels a pending filesystem request, `.into_result()` reports `AsyncError::Cancelled` in the outer result. A [cancellation token](../channels/cancellation_token.md) lets an application signal other operations explicitly.
