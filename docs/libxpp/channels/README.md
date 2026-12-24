# Channels and synchronization

Use `xpp::sync` to exchange values, wait for a signal, protect shared state or limit concurrency. All of the headers support C++11 promises. C++20 coroutines can `co_await` the same operations.

| Primitive | What a task needs |
| --- | --- |
| [oneshot](oneshot.md) | A single result from one sender |
| [mpsc](mpsc.md) | A work queue for multiple producers and one consumer. A bounded sender can reserve space before building a message |
| [broadcast](broadcast.md) | Each receiver observes the stream of retained messages |
| [watch](watch.md) | Readers observe the latest value, such as current configuration |
| [Notify](notify.md) | A wake-up without a payload |
| [CancellationToken](cancellation_token.md) | A one-shot signal observable by both current and future waiters |
| [Mutex and RwLock](locks.md) | Exclusive updates or concurrent reads of a shared value |
| [Condvar](conditions.md) | A mutex guard when a condition on the protected value holds |
| [Barrier](barrier.md) | A point in each round where all participants must arrive before work continues |
| [Once](once.md) | A single successful initialization, optionally with a shared result |
| [Semaphore](../promise/tasks.md#limit-concurrency-with-a-semaphore) | A bound on the number of operations in flight |

## Ownership and threads

`mpsc`, `broadcast` and `watch` senders are copyable. Each receiver is move-only and has one consumer. Both `oneshot` endpoints are move-only. Handles can move between threads. Values sent between threads must support that use, including destruction on the receiving thread.

`oneshot` and `mpsc` support move-only values. `broadcast` copies retained messages out to each receiver. `watch` copies the initial value into shared storage. Both require a copy-constructible value.

Use [`xpp::sys::Mutex<T>`](locks.md) for a short critical section where blocking the thread is appropriate. Release its guard before suspending. For a task that needs to suspend while waiting for access, use `xpp::sync::Mutex<T>` or `xpp::sync::RwLock<T>`.

## Closing and cancellation

Dropping the last sender of an `mpsc`, `broadcast` or `watch` channel closes the value stream and wakes blocked receivers. Bounded `mpsc` also wakes queued senders and retires unused permits. `mpsc` and `broadcast` expose explicit `close()` operations. For `watch`, `is_closed()` reports whether the active receiver count has reached zero.

Dropping a `oneshot` sender leaves a pending receive unresolved. `Notify` has no close operation. For coordinated shutdown, share a [cancellation token](cancellation_token.md) and explicitly cancel it when the operation should stop.
