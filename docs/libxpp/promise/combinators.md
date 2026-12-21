# Promise combinators

[← Promise](./)

Use `<xpp/promise_combinators.h>` to poll several inputs in one chain. Choose `all` to collect every value, `race` to take the first ready input, `timeout` to limit a wait or `repeat_while` to run steps in sequence. For a changing set of independently scheduled tasks, use [`JoinSet`](tasks.md).

## `xpp::all(Promise<Ts>...)`

Waits for every input and collects the results in argument order. References stay references and owned values can be move-only. In C++11 use `std::get<I>()` to read a tuple. C++17 also supports structured bindings such as `auto [status, body] = response.await();`.

If every input has type `Promise<void>`, the result is a single `Promise<void>`. In a mixed tuple, each completion-only input contributes an `xpp::Void` element. Pass at least one promise.

```cpp
#include <cassert>
#include <tuple>

#include <xpp/promise_combinators.h>
#include <xpp/string.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto response = xpp::all(
        xpp::after(1).then([] { return 200; }),
        xpp::resolve(xpp::String::from_utf8("ok"))
    );
    auto parts = response.await();
    auto& body = std::get<1>(parts);
    assert(std::get<0>(parts) == 200 && body.is_ok() && body.unwrap() == "ok");

    xpp::Promise<void> done = xpp::all(xpp::after(1), xpp::after(2));
    done.await();

    auto mixed = xpp::all(xpp::yield(), xpp::resolve(42)).await();
    assert(std::get<1>(mixed) == 42);
}
```

## `xpp::race(Promise<T> first, Promise<Rest>...)`

Each poll checks inputs in argument order and returns the first ready result. When several branches are ready on the same poll, the earliest argument wins even if a later argument finished first. The node releases losing branches before invoking a continuation.

All inputs must have the same value type, which can be `void`. Here the second producer publishes first, but both results are ready when the caller polls.

```cpp
#include <cassert>
#include <utility>

#include <xpp/promise_combinators.h>

int main() {
    auto a = xpp::async<int>();
    auto b = xpp::async<int>();
    auto winner = xpp::race(std::move(a.first), std::move(b.first));
    b.second.resolve(20);
    a.second.resolve(10);
    int value = winner.await();
    assert(value == 10);
}
```

## `xpp::timeout(ms, operation)`

The operation gets the first poll on every turn and wins ties. The timer starts on the first pending poll for a positive duration. Zero allows exactly one poll. A ready input yields `Some(value)` or `Some(xpp::Void{})`. Expiry yields `None`. An input that returns `None` itself produces `Some(None)`. See [Timers and timeouts](timers.md#apply-a-timeout) for a complete example.

## `xpp::repeat_while(fn)`

Use `repeat_while` for a C++11 loop that could run for an arbitrary number of frames. It owns the callable and at most one child promise. The first poll calls `fn()`. A completed `Promise<bool>` with `true` starts another step, and `false` completes the outer `Promise<void>`. A suspended step resumes in place. The implementation yields after 64 immediately ready steps in one poll.

```cpp
#include <cassert>
#include <xpp/promise_combinators.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    unsigned frames = 0;
    auto reading = xpp::repeat_while([&] {
        return xpp::resolve(++frames < 1000);
    });
    assert(frames == 0);
    reading.await();
    assert(frames == 1000);
}
```

A move-only function object can own the connection and its buffers. Each step can borrow that state across suspension. Dropping the loop destroys the pending step before the callable. Exceptions propagate through the outer promise. An empty step promise raises `std::logic_error`. For fallible I/O, inspect the [transfer result](../io/utils.md#exact-transfers) before deciding whether to continue.

## How waker sharing works

Each combinator passes the same `PromiseContext` to its children. A wake from any child asks the consumer to poll the parent again. `all` skips completed children. `race` and `timeout` stop polling as soon as they find a winner.

## Waiting for a winner

On an entered loop's main stack, `.await()` drives `X_RUN_WAIT` and checks its notification between steps. A shorter timer can wake the waiter while a longer timer is still registered. A waiting fiber switches back to its current resumer until the scheduler dispatches it.

## Branch cleanup

`race` and `timeout` destroy losing branches before the next continuation runs. A child exception propagates to the consumer and unwinding releases the remaining branches. `all`, `race` and `timeout` treat a returned `Result<T, E>` as a normal completion, including when `is_err()` is true.

| Node | Destructor behavior |
| ------ | --------------------- |
| `TimerAdapter` | Requests a stop for the original timer ID |
| `WorkAdapter` | Requests cancellation if the work handle is still live. Running work can finish |
| `AdapterPromiseNode` | Releases its result state. A late resolver checks the weak reference |
| Task join | Detaches the task. Keep the handle to request cancellation explicitly |
| `JoinSet::join_next()` | Releases the wait. The set keeps all unconsumed results and running tasks |
| `Semaphore::acquire()` | Removes a queued waiter or returns its reserved permit |
| `Semaphore::with_permit(fn)` | Drops the guarded operation and returns any held permit |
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
