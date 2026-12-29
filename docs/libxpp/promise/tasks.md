# JoinSet and Semaphore

[← Promise](./)

Use `xpp::task::JoinSet<T>` to collect independently scheduled tasks in completion order. Use `xpp::sync::Semaphore` to limit how many operations run at once. A group can contain more tasks than there are permits.

For a large range, [`for_each_concurrent`](combinators.md#bounded-traversal) bounds the number of resident operations, including those waiting for a permit or a retry delay. In `xpp_http_batch`, up to four URL operations share two permits. Each permit covers one GET through its final body byte. Delays between attempts use only a traversal slot.

## Collect tasks in completion order

Include `<xpp/task/join_set.h>` or `<xpp/task.h>`.

A move-only `xpp::task::JoinSet<T>` accepts callables returning an owned `T` or `Promise<T>`, including move-only results. Use `xpp::task::JoinSet<void>` for completion alone.

- `spawn(fn, args...)` submits work to the current runtime. `spawn_local(fn, args...)` pins work to the submitting loop. `spawn_on(executor, fn, args...)` selects a loop and `spawn_on(*runtime, fn, args...)` selects a [runtime](executor.md#start-a-runtime) by reference. The job owns its arguments.
- A default-constructed set manages independent jobs. Construct `xpp::task::JoinSet<T> jobs(group)` with a [Scope](structured.md) to include each job in the submitting member's subtree. Each submission checks membership and inherits cancellation, the deadline and the current task-local bindings.
- `join_next()` returns `Promise<Option<T>>` or `Promise<Option<xpp::Void>>` for `void`. It takes the oldest queued completion, waits if only running tasks remain, and returns `None` for an empty set. The FIFO follows publication order. Across threads, either producer can publish first.
- `size()` counts running tasks and uncollected completions. You can add tasks while draining the set or reuse it after `empty()` becomes true.

In this C++11 example the first task waits for a signal, so the second result arrives first. A zero-duration [timeout](timers.md#apply-a-timeout) checks for a completion and releases the pending wait. Both tasks remain available to join.

```cpp
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/task/join_set.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto signal = xpp::async<int>();
    xpp::task::JoinSet<int> jobs;
    jobs.spawn_local([](xpp::Promise<int> input) { return input; }, std::move(signal.first));
    jobs.spawn([] { return 2; });

    auto check = xpp::timeout(0, jobs.join_next()).await();
    XPP_ASSERT(!check && jobs.size() == 2, "timeout should leave both jobs in the set");
    auto first = jobs.join_next().await();
    XPP_ASSERT(first && first.unwrap() == 2, "the second job should finish first");
    signal.second.resolve(1);
    auto second = jobs.join_next().await();
    XPP_ASSERT(second && second.unwrap() == 1 && jobs.empty(), "expected job 1 to finish last");
}
```

Use one consumer. Polling another `join_next()` while one wait is pending is fatal by default and throws `std::logic_error` with [xpp exceptions enabled](error.md#choose-an-exception-mode). Dropping a pending wait removes just that waiter. If publication races with the drop, the set retains the completion for the next call. With `timeout(ms, jobs.join_next())`, the outer `None` means expiry and `Some(None)` means an empty set.

## Cancellation and errors

`abort_all()` requests termination of every unfinished task at a poll boundary. It preserves queued results and allows further submissions. Keep joining to observe each exit. An active poll can complete before cancellation takes effect.

Destroying the set or replacing it by move assignment requests cancellation of its unfinished tasks without waiting for them to exit. Give tasks ownership of data they may still need. Each job isolates failures within its own subtree. For a set attached to a scope, cancellation reaches the jobs and the [parent join](structured.md#joining-a-subtree) waits for cleanup. To let children run to completion after the body returns, use `group.spawn` directly.

For expected errors, use [`xpp::task::JoinSet<xpp::Result<T, E>>`](error.md) and check each returned result with `is_ok()` or `is_err()`. A domain error reaches `join_next()` as `Some(Err(e))`.

Use `jobs.join_next().into_result()` to [handle runtime rejections](error.md#handle-a-runtime-failure) while draining. `Ok(None)` means the set is empty. An aborted task yields `Err(AsyncError::Cancelled)` and a submission to a closed executor yields `Err(AsyncError::ExecutorClosed)`. Each consumes one entry, so you can keep joining. A direct `.await()` on a rejected entry is fatal by default. With xpp exceptions enabled, it rethrows the stored exception, including an exception from user code, and consumes only that entry.

## Limit concurrency with a semaphore

Include `<xpp/sync/semaphore.h>`. Construct a semaphore with a positive permit count. Zero is fatal by default and throws `std::invalid_argument` with xpp exceptions enabled. Copies share the same pool, including across worker loops.

In C++11, `with_permit(fn)` waits for a slot before calling `fn`. Create the operation inside `fn` so admission controls when it starts. Here four tasks share two permits, with each permit held until its timer and continuation finish.

```cpp
#include <xpp/panic.h>
#include <xpp/runtime.h>
#include <xpp/sync/semaphore.h>
#include <xpp/task/join_set.h>

int main() {
    auto runtime = xpp::Runtime::builder().workers(2).build();
    if (!runtime) return 1;
    xpp::sync::Semaphore slots(2);
    xpp::task::JoinSet<int> jobs;
    for (int i = 1; i <= 4; ++i) {
        jobs.spawn_on(*runtime, [slots, i] {
            return slots.with_permit([i] {
                return xpp::after(1).then([i] { return i; });
            });
        });
    }

    int sum = 0;
    for (;;) {
        auto next = jobs.join_next().into_result().await();
        if (next.is_err()) return 1;
        auto &entry = next.unwrap();
        if (!entry) break;
        sum += entry.unwrap();
    }
    XPP_ASSERT(sum == 10 && slots.available_permits() == 2,
               "expected all four results and both permits back");
}
```

`with_permit` accepts a [move-only callback](executor.md#move-only-callbacks) returning an owned value, `void` or a promise of either. It holds the permit through the returned promise and releases it before an outer `.then()` runs. On failure or drop it destroys the guarded operation before returning the permit. A separately spawned task or running worker can outlive that scope.

Place `timeout` around `slots.with_permit(fn)` to include time spent waiting for a slot. If the wait expires before admission, `fn` never runs. Return `timeout(ms, operation)` from inside `fn` to start the timeout after admission.

## Permit ownership and FIFO order

- `acquire()` returns a lazy `Promise<Semaphore::Permit>`. Its first poll takes a free permit or joins the FIFO queue. Constructing the promise reserves nothing.
- `acquire_bounded(n)` returns a lazy `Promise<Option<Semaphore::Permit>>`. The first poll takes a permit if available. Otherwise it joins the same FIFO when fewer than `n` waiters are queued, or resolves to `None`. A waiter with a reserved permit has already left the queue. [Service](../service.md) uses this operation to bound waiting requests.
- `try_acquire()` immediately returns an `Option<Semaphore::Permit>`. `available_permits()` is a snapshot of free slots.
- Releasing a permit reserves it for the oldest waiter before waking that waiter. A concurrent `try_acquire()` can take only unreserved capacity. Dropping a queued acquisition removes it. Dropping a selected acquisition before its next poll hands the reservation to the next waiter or restores it to the pool.

### Hold a permit across suspension (C++20)

A move-only `Permit` returns its slot on destruction. Keep it in a coroutine local to cover several awaits. Leaving the block or destroying the suspended frame releases it. Here the task owns a coroutine lambda with a move-only capture. The input and permit both survive the timer wait.

```cpp
#include <utility>

#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/sync/semaphore.h>
#include <xpp/task/join_set.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    xpp::sync::Semaphore slots(1);
    xpp::task::JoinSet<int> jobs;
    xpp::Own<int> input(new int(42));
    jobs.spawn([slots, value = std::move(input)]() -> xpp::Promise<int> {
        auto permit = co_await slots.acquire();
        co_await xpp::after(1);
        auto extra = slots.try_acquire();
        XPP_ASSERT(!extra, "permit released during suspension");
        co_return *value;
    });
    auto result = jobs.join_next().await();
    XPP_ASSERT(result && result.unwrap() == 42, "expected the captured value");
    XPP_ASSERT(slots.available_permits() == 1, "the task should return its permit");
}
```
