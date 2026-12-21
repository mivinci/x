# Chaining promises with `then()`

[← Promise\<T\>](./)

`then(fn)` consumes its input promise and returns a new promise for the result of `fn`. The callback runs when a consumer polls the chain and the input is ready. Drive the chain with `.await()` at a synchronous entry point, return it from a task, pass it to `xpp::spawn` or use `co_await` in C++20.

## Transform a value

The callback receives the input value. For a `Promise<void>` it takes no arguments. A `Promise<xpp::Void>` carries an explicit `xpp::Void` value, so its callback takes one argument. A callback that returns `void` produces a `Promise<void>` that signals completion.

```cpp
#include <cassert>
#include <utility>
#include <xpp/promise.h>
#include <xpp/string.h>

int main() {
    xpp::String message;
    xpp::Promise<void> done = xpp::resolve(10)
        .then([](int x) { return x * 2; })
        .then([](int x) { return xpp::String::from_utf8(x >= 20 ? "ready" : "waiting").unwrap(); })
        .then([&message](xpp::String text) { message = std::move(text); });
    assert(message.empty());
    done.await();
    assert(message == "ready");
}
```

Use `.discard()` when only completion and exceptions matter. It consumes the source and returns a `Promise<void>`, including when the source already has type `Promise<void>`.

## Return another promise

A callback returning `Promise<U>` produces a chain of type `Promise<U>`. The chain polls the inner promise until it completes. This lets the owner loop run other work while the inner operation is pending.

```cpp
#include <cassert>
#include <xpp/promise.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    xpp::Promise<int> answer = xpp::resolve(21).then([](int x) {
        return xpp::after(1).then([x] { return 2 * x; });
    });
    int value = answer.await();
    assert(value == 42);
}
```

A synchronous `.await()` inside the callback throws `xpp::BlockingAwaitError` before polling. See [Waiting for a promise](await.md).

## Derive two values from one input

Each promise has a single consumer. After `root.then(...)`, `root` is empty. Compute both results in one callback if they share the same input.

```cpp
#include <cassert>
#include <utility>
#include <xpp/promise.h>

int main() {
    auto root = xpp::resolve(7);
    auto both = root.then([](int x) { return std::make_pair(2 * x, 3 * x); });
    assert(!root);
    auto values = both.await();
    assert(values.first == 14 && values.second == 21);
}
```

Calling `.then()` on an empty promise throws `std::logic_error` immediately. Returning an empty promise from a callback raises `std::logic_error` when the chain reaches that callback.

## Handle a domain error

A `Result<T, E>` reaches the next callback as a value. The last callback below handles both outcomes and returns an `int`.

```cpp
#include <cassert>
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
    assert(value == 50 && fallback == 0);
}
```

A thrown exception skips later callbacks and reaches the consumer. See [Error handling](error.md).

## Allocation

The initial node has its own heap allocation. Small continuation nodes can share a 256-byte arena. A node that exceeds the available space or requires stronger alignment gets a separate allocation. The chain owns its dependencies through completion or cancellation. See [Promise internals](internals.md#chainpromisenode).
