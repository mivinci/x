# Sharing across tasks

[← Smart pointers](./)

Choose an owner by considering where the last reference can be dropped. A task runs on its executor's thread, but another thread can submit the callable, receive its result or drop the result.

| Lifetime | Owner |
| --- | --- |
| One consumer takes the value | Move the value or an [`Own<T>`](own.md) into the operation |
| Every owner and observer stays on one thread | [`Rc<T>` and `Weak<T>`](rc.md) |
| Owners or observers can cross threads | [`Arc<T>` and `ArcWeak<T>`](arc.md) |

The old `Shared` alias and `XPP_MT` switch have been retired. The library uses atomic reference counting for shared promise and channel state. `Arc<T>` keeps the object alive. Concurrent updates to the object itself still need synchronization.

## Sharing mutable state

Use `xpp::Arc<xpp::sys::Mutex<T>>` to share a value across threads. Include
`<xpp/sys/mutex.h>`. The mutex owns the value, and `lock()` blocks the calling
thread until it can return a `MutexGuard<T>`. For an immediate attempt,
`try_lock()` returns `Option<MutexGuard<T>>`. Destroy the guard on the thread
that acquired it, before calling user code or suspending a task. The
[publisher example](arc.md#publisher-subscriber-with-arcweak-the-canonical-use)
shows how to release the lock before invoking subscribers.

For a task that needs to wait for a message or a permit, use a
[channel](../channels/) or [`xpp::sync::Semaphore`](../promise/tasks.md).
Their asynchronous waits return promises, so the executor can poll other tasks.

Existing code that includes `<xpp/loom/mutex.h>` can keep using `xpp::loom::Mutex`
and `xpp::loom::MutexGuard`. The header aliases `xpp::loom` to `xpp::sys`.

## Captures and cancellation

A `.then()` chain owns its stored callable. A coroutine can own its inputs by taking them by value. In both cases, passing a reference requires the referenced object to survive every suspension that uses it. When a coroutine lambda captures state, pass the callable itself to `spawn` so the task keeps its closure alive.

An independently spawned task keeps running when the caller drops its result. A running `work` function or an independent fiber can also outlive a task that was cancelled. Give that work its own copy of the data or a strong owner. For example, a background writer can capture an `Arc` to the bytes it needs until the write finishes.

When a callback should run only while its recipient is alive, capture a weak observer. Call `upgrade()` when the callback runs, skip delivery on `None` and keep the returned strong owner through the last use. This also breaks a cycle when an object stores a callback that refers back to it.

See [joining and cancelling tasks](../promise/executor.md#join-detach-and-abort) and [thread-pool work](../promise/adapter.md#thread-pool-work).
