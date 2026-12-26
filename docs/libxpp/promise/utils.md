# Trying candidates in order

[← Promise](./)

Include `<xpp/promise.h>` for `xpp::try_next(items, fn)`. It returns a single-use callable. Invoke it with `()` to start the first attempt. Each call to `fn(item)` returns a `Promise<Result<T, E>>`. The first `Ok` completes the operation. A returned `Err` advances to the next candidate. If every attempt returns `Err`, the last error becomes the result.

A runtime rejection stops the sequence. With [xpp exceptions enabled](error.md#choose-an-exception-mode), an exception from the callback also stops the sequence and propagates to the caller.

The input needs `size()` and indexing. Calling the operation with an empty sequence fails before invoking `fn`. This is fatal by default and throws `std::invalid_argument` with xpp exceptions enabled. Check for an empty sequence first if your application has a specific error for that case.

## C++11 example

The first candidate returns an error after a timer fires. The second succeeds, so the third never starts. [`.into_result()`](error.md#handle-a-runtime-failure) on the whole operation lets the caller check for a timer failure before inspecting the candidate result.

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/vec.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    using Answer = xpp::Result<int, int>;
    xpp::Vec<int> ids;
    for (int id : {10, 20, 30}) ids.push(id);
    int attempts = 0;
    auto next = xpp::try_next(std::move(ids), [&](int id) {
        ++attempts;
        return xpp::after(1).then([id]() -> Answer {
            if (id == 20) return Answer(xpp::ok, id * 10);
            return Answer(xpp::err, -id);
        });
    });
    auto pending = next();
    XPP_ASSERT(attempts == 1, "only the first attempt should have started");
    auto outcome = std::move(pending).into_result().await();
    if (outcome.is_err()) return 1;
    auto &result = outcome.unwrap();
    XPP_ASSERT(result.is_ok() && result.unwrap() == 200, "expected the second candidate's value");
    XPP_ASSERT(attempts == 2, "try_next should stop at the first success");
}
```

Inside a task or continuation, return `next()`. Inside a C++20 coroutine, use `auto result = co_await next()` for the domain result or `co_await next().into_result()` to handle runtime rejections locally. See [Waiting for a promise](await.md).

## Ownership and scheduling

The factory copies lvalues and moves rvalues. Pass `std::move(items)` to transfer a container of move-only values. References captured by `fn` must remain valid until the operation finishes or is dropped.

One promise node owns the sequence, callable and current attempt. Polling resumes the same pending attempt. On `Err` it releases that child before starting the next. Long sequences of ready errors use bounded batches and schedule another poll so sibling tasks can run. Dropping the promise releases the current child and prevents further attempts.
