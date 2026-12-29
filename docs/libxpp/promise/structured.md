# Task scopes and cancellation

[← Promise](./)

Include `<xpp/task.h>`. A task has two independent properties. Its [submission API](executor.md#choose-a-submission-api) decides where it can run. Its parent decides whose completion and cancellation include it.

## Joining a subtree

`xpp::spawn`, `xpp::spawn_local`, `executor.spawn` and [`runtime->spawn`](executor.md#start-a-runtime) create independent roots. To join a subtree, call `xpp::task::scope(fn)`. Its first poll starts the body on the current loop and passes a copyable `xpp::task::Scope` by value. Return an owned value, `void` or a promise. The result becomes ready after the body, all admitted descendants and registered cleanup finish.

```cpp
#include <xpp/arc.h>
#include <xpp/panic.h>
#include <xpp/runtime.h>
#include <xpp/sys/mutex.h>
#include <xpp/task.h>

int main() {
    auto runtime = xpp::Runtime::builder().workers(2).build();
    if (!runtime) return 1;
    auto completed = xpp::Arc<xpp::sys::Mutex<int>>::make(0);
    runtime->block_on([completed] {
        return xpp::task::scope([completed](xpp::task::Scope group) {
            for (int i = 0; i < 8; ++i) {
                group.spawn([completed] { ++*completed->lock(); }).detach();
            }
        });
    });
    XPP_ASSERT(*completed->lock() == 8, "the scope must wait for all eight children");
}
```

`group.spawn` lets a child migrate within the runtime. `group.spawn_local` pins it to the submitting loop. The child belongs to its caller's subtree. A child can capture `group` by value and start its own children even after the body returns. Give it ownership of the data it needs, since the body's stack variables can already have been destroyed.

A copy of `group` holds a weak reference. Only members of that innermost scope may submit or signal it. Using a group from outside its scope or after expiry is fatal by default. With [xpp exceptions enabled](error.md#choose-an-exception-mode), an unrelated root or a task inside a nested scope gets `std::logic_error` and an expired group throws `ExecutorClosed`. If cancellation wins the race with child admission, `handle.join().into_result()` reports `AsyncError::ExecutorClosed`. Otherwise cancellation includes the admitted child.

An unhandled child failure stops the group at the nearest scope or root, even if the parent drops the join. Use `task::scope(fn).into_result()` to handle the first runtime failure after cleanup. With xpp exceptions enabled, an exception from user code follows the same group rules and keeps its original type. A later failure stays observable through that child's join. The runtime logs an unobserved secondary failure once.

Return a [`Result<T, E>`](error.md#handle-a-result-in-a-chain) for an expected domain error. To handle a runtime rejection within a child, call [`.into_result()`](error.md#handle-a-runtime-failure) on the operation inside that child. Both deliver a value and let sibling tasks continue. Use a [`JoinSet`](tasks.md) when each job should have its own failure boundary.

The body can return a value while a child is still running. If a failure, cancellation or deadline then prevents delivery, the task drops that value and waits for cleanup started by its destructor. For example, a socket returned by the body is closed before the join reports the child's failure.

`handle.detach()` discards a handle while preserving the lifetime chosen at submission. Use `xpp::task::JoinSet<T> jobs(group)` for completion-order results with per-job failure isolation and the group's cancellation and cleanup guarantees.

Use [`group.spawn_blocking(fn, args...)`](executor.md#run-blocking-tasks) to keep a
synchronous call in the subtree. A queued job can be withdrawn immediately. A running
call can observe `task::is_cancelled()` and finish cleanup on its blocking thread.
An independent `xpp::spawn_blocking` job has its own lifetime.

## Companion services

Use `group.spawn_service(fn, args...)` for work that should run alongside its parent, such as a heartbeat or a temporary server. `group.spawn_local_service` pins the service to the submitting loop. Both return the same `JoinHandle<T>` as ordinary tasks.

A service belongs to the task that submitted it. When that task's body and all its ordinary child subtrees finish, the runtime stops every remaining direct service and its descendants. A nested service can therefore stop while a sibling of its parent continues running. The parent publishes its result after all services and their cleanup finish.

With a positive grace period, services first receive a cooperative stop. At the end of grace the runtime aborts any that are still running. Zero grace requests an immediate abort, which can skip a queued factory. A scope deadline also applies while services are stopping. An early return from a service leaves ordinary work running. A service failure follows the group's usual failure rules.

Signal readiness explicitly when ordinary work depends on startup. Here the body waits for the service to start, then returns 42. The service observes cancellation and records its cleanup before `block_on` returns.

```cpp
#include <utility>

#include <xpp/arc.h>
#include <xpp/panic.h>
#include <xpp/runtime.h>
#include <xpp/sys/mutex.h>
#include <xpp/task.h>

int main() {
    auto runtime = xpp::Runtime::builder().workers(2).build();
    if (!runtime) return 1;
    auto stopped = xpp::Arc<xpp::sys::Mutex<bool>>::make(false);
    int result = runtime->block_on([stopped] {
        return xpp::task::scope([stopped](xpp::task::Scope group) {
            auto ready = xpp::async<void>();
            group.spawn_service([stopped](xpp::PromiseResolver<void> notify) {
                notify.resolve();
                return xpp::task::cancelled().then([stopped] { *stopped->lock() = true; });
            }, std::move(ready.second)).detach();
            return ready.first.then([] { return 42; });
        }, 1000);
    });
    XPP_ASSERT(result == 42 && *stopped->lock(), "the service must clean up before return");
}
```

Joining a long-running service in the body keeps the body pending. Wait for a readiness signal and let the scope stop the service, or call `cancel()` before joining. [Child processes](../process.md#companion-processes) follow the same rules.

## Cancellation

- `group.cancel()` and `group.abort()` signal every member. `group.is_cancelled()` reads the group signal. Use a child handle to stop only its subtree.
- `handle.cancel()` signals the task and its descendants. Read `xpp::task::is_cancelled()` at a checkpoint or await `xpp::task::cancelled()`. A task may finish asynchronous cleanup and return a value.
- `handle.abort()` asks the scheduler to terminate the subtree at a poll boundary. A queued factory can be skipped. A running poll may still complete. If the scheduler stops the task, `handle.join().into_result()` reports `AsyncError::Cancelled`. A direct `.await()` on the rejected join is fatal by default and throws `xpp::TaskCancelled` with xpp exceptions enabled.
- Both operations are idempotent. Calling `abort()` after `cancel()` upgrades the request. A child can be stopped independently. If the parent propagates that child's cancelled join, the parent stops its own subtree too.

A pending read, lock or receive keeps its own completion conditions. To respond to a stop while waiting, [select](combinators.md#select-a-branch) between the operation and `task::cancelled()`. Outside a running task, `is_cancelled()` returns false. Calling `cancelled()` there is fatal by default and throws `std::logic_error` with xpp exceptions enabled.

```cpp
#include <xpp/panic.h>
#include <xpp/runtime.h>
#include <xpp/task.h>

int main() {
    auto runtime = xpp::Runtime::builder().workers(2).build();
    if (!runtime) return 1;
    auto job = runtime->spawn([] {
        return xpp::task::cancelled().then([] {
            return xpp::task::yield_now().then([] { return 42; });
        });
    });
    job.cancel();
    auto result = job.join().into_result().await();
    if (result.is_err()) return 1;
    XPP_ASSERT(result.unwrap() == 42, "expected the result from cancellation cleanup");
}
```

## Deadlines and grace periods

`scope_for(timeout_ms, fn, grace_ms)` returns a promise of `Option<T>` (`Option<xpp::Void>` for a void body). The timeout begins on the first poll and covers queueing, execution and cleanup. Zero skips the factory. At the deadline the group receives a cooperative stop. After the grace period the scheduler aborts remaining work. Both `scope` and `scope_for` default to zero grace.

```cpp
#include <xpp/panic.h>
#include <xpp/task.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope wait(loop);
    auto result = xpp::task::scope_for(5, [](xpp::task::Scope) {
        return xpp::task::cancelled().then([] { return xpp::after(1); });
    }, 100).into_result().await();
    if (result.is_err()) return 1;
    XPP_ASSERT(result.unwrap().is_none(), "the scope deadline should expire");
}
```

An inner scope inherits the earlier deadline. Only the scope that owns the expired deadline returns `None`, observed here as `Ok(None)` after `.into_result()`. Descendants receive the stop request. A failure recorded before expiry wins even when cleanup crosses the deadline. Joining still waits for any running poll to return and for mandatory cleanup. Dropping a started scope requests cancellation and leaves its parent responsible for joining. For a timeout that ends one wait while retaining the work, use an [`Operation`](combinators.md#resume-an-operation).

Use a [paused clock](timers.md#test-with-a-paused-clock) to test expiry before a child starts or after it suspends.

## Task-local values

`xpp::task::Local<T>` is a typed key. Copies refer to the same key. `with(value, fn)` binds a snapshot for the call and its returned promise, including cleanup. A scope inherits active bindings on entry. A scoped child or attached set entry inherits the submitting member's snapshot. Independent roots and default-constructed sets start with empty bindings. Workers restore the bindings on each poll, and independent branches can shadow a key. `get()` returns an owned `Option<T>`.

```cpp
#include <xpp/panic.h>
#include <xpp/runtime.h>
#include <xpp/task.h>

int main() {
    auto runtime = xpp::Runtime::builder().workers(2).build();
    if (!runtime) return 1;
    xpp::task::Local<int> request;
    auto job = runtime->spawn([request] {
        return request.with(81, [request] {
            return xpp::task::scope([request](xpp::task::Scope group) {
                return group.spawn([request] { return request.get().unwrap_or(-1); }).join();
            });
        });
    });
    int id = job.join().await();
    XPP_ASSERT(id == 81, "the child must inherit the request ID");
    XPP_ASSERT(request.get().is_none(), "the request ID must stay inside its binding");
}
```

Use arithmetic types, enums, `xpp::String` or `xpp::Bytes`. A string is copied when bound and read. Binding bytes copies the visible range once, so a writable pointer into the source cannot alter a child's snapshot. Reads then share the immutable bytes. Pass shared mutable state explicitly as task arguments.

## Cooperative scheduling

Synchronous code runs until it returns control. Split a long compute loop into bounded chunks or use a dedicated [`xpp::WorkPool`](executor.md#isolate-synchronous-work) for a call that cannot yield.

`xpp::task::consume_budget()` charges one step against the current turn's budget. With credit available, the coroutine continues immediately. Otherwise it yields and charges the step on resumption. Use `xpp::task::yield_now()` to request another turn even with credit left. `xpp::yield()` completes immediately, like `xpp::resolve()`.

This C++20 loop checks the budget before scanning each chunk of up to 4096 bytes.

```cpp
#include <algorithm>
#include <cstddef>

#include <xpp/panic.h>
#include <xpp/runtime.h>
#include <xpp/string.h>
#include <xpp/task.h>

xpp::Promise<std::size_t> count_newlines(xpp::String text) {
    std::size_t count = 0;
    for (std::size_t offset = 0; offset < text.len();) {
        co_await xpp::task::consume_budget();
        auto size = std::min<std::size_t>(4096, text.len() - offset);
        auto chunk = text.as_bytes().subspan(offset, size);
        count += std::count(chunk.begin(), chunk.end(), '\n');
        offset += size;
    }
    co_return count;
}

int main() {
    auto runtime = xpp::Runtime::builder().build();
    if (!runtime) return 1;
    auto line = xpp::String::from_utf8("example\n").unwrap();
    auto count = runtime->block_on(count_newlines, line.repeat(1000000));
    XPP_ASSERT(count == 1000000, "every input line should contribute one newline");
}
```

`consume_budget()` and `yield_now()` both return `Promise<void>`. A direct `co_await` in an `xpp::Promise<T>` coroutine stores the awaiter in the coroutine frame and allocates no checkpoint node. The coroutine itself can still allocate. Chaining with `.then()` or waiting with `.await()` at a synchronous entry point creates a separate checkpoint node.
