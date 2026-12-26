# Chaining promises with `then()`

[← Promise\<T\>](./)

`then(fn)` consumes its input promise and returns a new promise for the result of `fn`. The callback runs when a consumer polls the chain and the input is ready. Drive the chain with `.await()` at a synchronous entry point, return it from a task, pass it to `xpp::spawn` or use `co_await` in C++20.

## Transform a value

The callback receives the input value. For a `Promise<void>` it takes no arguments. A `Promise<xpp::Void>` carries an explicit `xpp::Void` value, so its callback takes one argument. A callback that returns `void` produces a `Promise<void>` that signals completion.

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/string.h>

int main() {
    xpp::String message;
    xpp::Promise<void> done = xpp::resolve(10)
        .then([](int x) { return x * 2; })
        .then([](int x) { return xpp::String::from_utf8(x >= 20 ? "ready" : "waiting").unwrap(); })
        .then([&message](xpp::String text) { message = std::move(text); });
    XPP_ASSERT(message.empty(), "message changed before the first poll");
    done.await();
    XPP_ASSERT(message == "ready", "expected the ready message");
}
```

`.discard()` consumes the source and returns a `Promise<void>`, including when the source already has type `Promise<void>`. It discards any value, including a domain `Err`, and propagates a rejection.

## Return another promise

A callback returning `Promise<U>` produces a chain of type `Promise<U>`. The chain polls the inner promise until it completes. This lets the owner loop run other work while the inner operation is pending.

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    xpp::Promise<int> answer = xpp::resolve(21).then([](int x) {
        return xpp::after(1).then([x] { return 2 * x; });
    });
    auto result = std::move(answer).into_result().await();
    if (result.is_err()) return 1;
    XPP_ASSERT(result.unwrap() == 42, "expected the inner promise to double the input");
}
```

A rejection skips `.then()` callbacks until [`.into_result()`](error.md#handle-a-runtime-failure) turns a runtime failure into `Err`. Here it covers the whole chain, including timer registration.

A synchronous [`.await()` inside the callback](await.md#return-a-promise-from-an-asynchronous-task) fails before polling. It is fatal by default and throws `xpp::BlockingAwaitError` with [xpp exceptions enabled](error.md#choose-an-exception-mode).

## Derive two values from one input

Each promise has a single consumer. After `root.then(...)`, `root` is empty. Compute both results in one callback if they share the same input.

```cpp
#include <xpp/pair.h>
#include <xpp/panic.h>
#include <xpp/promise.h>

int main() {
    auto root = xpp::resolve(7);
    auto both = root.then([](int x) { return xpp::make_pair(2 * x, 3 * x); });
    XPP_ASSERT(!root, "then must consume the source promise");
    auto values = both.await();
    XPP_ASSERT(values.first == 14 && values.second == 21, "expected double and triple the input");
}
```

Calling `.then()` on an empty promise fails immediately. Returning an empty promise fails when the chain reaches that callback. Both are fatal by default and throw `std::logic_error` with xpp exceptions enabled.

## Handle a domain error

A `Result<T, E>` reaches the next callback as a value. The last callback below handles both outcomes and returns an `int`.

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>

enum class MathError { DivideByZero };
using Quotient = xpp::Result<int, MathError>;

xpp::Promise<int> compute(int divisor) {
    return xpp::resolve(divisor)
        .then([](int x) -> Quotient {
            if (x == 0) return Quotient(xpp::err, MathError::DivideByZero);
            return Quotient(xpp::ok, 100 / x);
        })
        .then([](Quotient result) {
            return result.is_ok() ? result.unwrap() * 2 : 0;
        });
}

int main() {
    int value = compute(4).await();
    int fallback = compute(0).await();
    XPP_ASSERT(value == 50 && fallback == 0, "unexpected doubled quotient or fallback");
}
```

## Chain operations on one branch of a result

Use these methods on a `Promise<Result<T, E>>` when a step only needs one branch. Each method consumes the promise immediately. Polling the chain runs the callback once the input is ready and the branch matches. The other branch passes through by move.

| Method | Callback | Returned promise |
| --- | --- | --- |
| `and_then(fn)` | On `Ok`, return `Result<U, E>` or `Promise<Result<U, E>>` | `Promise<Result<U, E>>` |
| `map_ok(fn)` | On `Ok`, transform `T` to `U` synchronously | `Promise<Result<U, E>>` |
| `map_err(fn)` | On `Err`, transform `E` to `F` synchronously | `Promise<Result<T, F>>` |

`and_then` polls a returned promise to completion. Both forms require the same error type `E`. Use `map_err` to convert errors before chaining an operation that expects a different type.

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>

enum class OrderError { Empty };
using Quantity = xpp::Result<int, OrderError>;

xpp::Promise<xpp::Result<long long, int>> price_in_cents(int count) {
    return xpp::resolve(Quantity(xpp::ok, count))
        .and_then([](int n) -> Quantity {
            if (n <= 0) return xpp::err(OrderError::Empty);
            return xpp::ok(n);
        })
        .map_ok([](int n) { return 250LL * n; })
        .map_err([](OrderError) { return 400; });
}

int main() {
    auto price = price_in_cents(4).await();
    auto error = price_in_cents(0).await();
    XPP_ASSERT(price.is_ok() && price.unwrap() == 1000, "expected a price of 1000 cents");
    XPP_ASSERT(error.is_err() && error.unwrap_err() == 400, "expected 400 for an empty order");
}
```

For `Result<void, E>`, both `and_then` and `map_ok` call `fn()` on success. A `map_ok` callback returning `void` produces `Result<void, E>`, keeping the error available to later steps.

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    using Done = xpp::Result<void, int>;
    int observed = 0;
    auto chain = xpp::resolve(Done(xpp::ok))
        .and_then([] {
            return xpp::after(1).then([] { return xpp::Result<int, int>(xpp::ok, 42); });
        })
        .map_ok([&](int value) { observed = value; });
    XPP_ASSERT(observed == 0, "map_ok ran before the first poll");
    Done result = chain.await();
    XPP_ASSERT(result.is_ok() && observed == 42, "map_ok should observe the timer result");
}
```

As with `then`, the chain stores the callback and invokes it as an lvalue. Pass a move-only callback with `std::move` or as a temporary. The callback stays alive while the child is pending. Dropping the chain releases the child before the callback.

The same empty-promise checks apply to these methods. A runtime rejection skips all three callbacks, including `map_err`. Applying `.into_result()` to `Promise<Result<T, E>>` keeps a domain error inside `Ok(Err(e))` and reports a runtime failure as `Err(AsyncError)`.

By default, handle any exceptions from user code inside the callback. With xpp exceptions enabled, ordinary callback exceptions propagate to the consumer. See [Error handling](error.md).

## Allocation

The initial node has its own heap allocation. Small continuation nodes can share a 256-byte arena. A node that exceeds the available space or requires stronger alignment gets a separate allocation. The chain owns its dependencies through completion or cancellation. See [Promise internals](internals.md#chainpromisenode).
