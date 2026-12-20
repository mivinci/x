# Combinators: all and race

[← Promise](./)

## When to Use

You need to wait for multiple Promises concurrently (`all`) or take the first result (`race`).

## `xpp::all(Promise<Ts>...)`

Waits for every input and collects the results in argument order. References stay references and owned values can be move-only. In C++11 use `std::get<I>()` to read a tuple. C++17 also supports structured bindings such as `auto [status, body] = response.await();`.

If every input has type `Promise<void>`, the result is a single `Promise<void>`. In a mixed tuple, each completion-only input contributes an `xpp::Void` element. Pass at least one promise.

```cpp
#include <cassert>
#include <string>
#include <tuple>
#include <xpp/promise_combinators.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto response = xpp::all(
        xpp::after(1).then([] { return 200; }),
        xpp::resolve(std::string("ok"))
    );
    auto parts = response.await();
    assert(std::get<0>(parts) == 200 && std::get<1>(parts) == "ok");

    xpp::Promise<void> done = xpp::all(xpp::after(1), xpp::after(2));
    done.await();

    auto mixed = xpp::all(xpp::yield(), xpp::resolve(42)).await();
    assert(std::get<1>(mixed) == 42);
}
```

## `xpp::race(Promise<T> first, Promise<Rest>...)`

Each poll checks inputs in argument order and returns the first ready result. When several branches are ready on the same poll, the earliest argument wins even if a later argument finished first. The node releases losing branches before invoking a continuation.

All inputs must have the same value type, which can be `void`. For a timeout, transform the timer's completion into a value of the operation's type.

```cpp
#include <cassert>
#include <utility>
#include <xpp/promise_combinators.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto pending = xpp::async<int>();
    int result = xpp::race(
        std::move(pending.first),
        xpp::after(5).then([] { return -1; })
    ).await();
    assert(result == -1);

    int first = xpp::race(xpp::resolve(10), xpp::resolve(20)).await();
    assert(first == 10);
    xpp::race(xpp::after(1), xpp::after(50)).await();
}
```

## How Waker Sharing Works

Both `all` and `race` pass the **same** `PromiseContext` to all children. When any child fires the waker (via `cx.waker().wake()`), `await()` re-polls the parent node.

Re-polling is safe because the parent tracks which children are done:

- `AllTuplePromiseNode`: checks `Option::is_some()` per child
- `RacePromiseNode`: returns on first `Some`, remaining children destroyed

## Waiting for a winner

On an entered loop's main stack, `.await()` drives `X_RUN_WAIT` and checks its notification between steps. A shorter timer can wake the waiter while a longer timer is still registered. A waiting fiber switches back to its current resumer until the scheduler dispatches it.

## Branch cleanup

When `race` resolves, it destroys the losing children before returning the winner. If a child throws in `all` or `race`, unwinding releases the remaining branches before the caller catches the exception at `.await()` or `co_await`. Both combinators treat a returned `Result<T, E>` as a normal completion, including when `is_err()` is true.

| Node | Destructor behavior |
| ------ | --------------------- |
| `TimerAdapter` | Requests a stop for the original timer ID |
| `WorkAdapter` | Requests cancellation if the work handle is still live. Running work can finish |
| `AdapterPromiseNode` | Releases its result state. A late resolver checks the weak reference |
| Task join | Detaches the task. Keep the handle to request cancellation explicitly |
| `ImmediatePromiseNode` | No cleanup needed |
| `TransformPromiseNode` | Destroys dependency chain |

Keep callback arguments valid until their underlying operation releases them. See [Custom adapters](adapter.md) and [Join, detach and abort](executor.md#join-detach-and-abort).

## Comparison with Other Languages

| Feature | xpp | JS | Rust | folly |
| --------- | ----- | ----- | ------ | ------- |
| `all` | `all(p1, p2)` → `tuple` | `Promise.all` → `array` | `try_join` → `tuple` | `collect` → `vector` |
| `race` | `race(p1, p2)` → first | `Promise.race` → first | `select` → first | `any` → first |
| Heterogeneous `all` | Yes (tuple) | No | Yes (tuple) | No |
| Loser cleanup | Destructor | GC | `Drop` | Destructor |
| Executor needed | No | Yes | Yes | Yes |
