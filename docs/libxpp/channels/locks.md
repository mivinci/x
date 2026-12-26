# Mutex and RwLock

`xpp::sync::Mutex<T>` gives one task mutable access to a value. `xpp::sync::RwLock<T>` lets readers share const access and a writer take exclusive access. Both construct `T` in place. Copies of a lock refer to the same value and queue. An acquisition or guard keeps the value alive independently of the original handle.

A pending acquisition suspends the task so its event loop can run the current holder. For a short, synchronous critical section, `xpp::sys::Mutex<T>` blocks the calling thread. Release its guard before suspending. The same rule applies to [`watch::Ref<T>`](watch.md), which holds a synchronous lock.

| Header | Operation | Return type | Access |
| --- | --- | --- | --- |
| `<xpp/sync/mutex.h>` | `lock()` | `Promise<Guard>` | `T&` |
| | `try_lock()` | `Option<Guard>` | `T&` |
| | `with_lock(fn)` | `Promise<R>` | `fn(T&)` |
| | [`condvar(predicate)`](conditions.md) | `Condvar<T>` | Predicate reads `const T&` |
| `<xpp/sync/rwlock.h>` | `read()` | `Promise<ReadGuard>` | `const T&` |
| | `try_read()` | `Option<ReadGuard>` | `const T&` |
| | `with_read(fn)` | `Promise<R>` | `fn(const T&)` |
| | `write()` | `Promise<WriteGuard>` | `T&` |
| | `try_write()` | `Option<WriteGuard>` | `T&` |
| | `with_write(fn)` | `Promise<R>` | `fn(T&)` |

## A shared counter in C++11

`with_lock`, `with_read` and `with_write` wait asynchronously for access, then call `fn` synchronously under the lock. The callback returns `void` or an owned value `R`. The templates reject references and promises as return types. Keep pointers, views and other borrows inside the callback, including when starting another task. The lock is released before a continuation sees the result or the caller receives an exception.

Here each task increments the same counter. The main thread drives both tasks with `await()`.

```cpp
#include <xpp/event.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/sync/mutex.h>
#include <xpp/task/spawn.h>

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::sync::Mutex<int> count(0);
  auto increment = [count] { return count.with_lock([](int &value) { ++value; }); };

  auto a = xpp::spawn(increment);
  auto b = xpp::spawn(increment);
  xpp::all(a.join(), b.join()).await();
  auto value = count.try_lock();
  XPP_ASSERT(value && *value.unwrap() == 2, "expected both increments");
}
```

To keep access across a suspension, hold the guard from `lock()`, `read()` or `write()` explicitly. A guard passed by value to `lock().then(fn)` goes out of scope when `fn` returns unless moved elsewhere. A child promise returned by `fn` can still be pending then.

For a concurrency limit, [`Semaphore::with_permit(fn)`](../promise/tasks.md#limit-concurrency-with-a-semaphore) holds a permit until the child promise finishes. Cancellation destroys the child before returning the permit.

## Reading and updating in C++20

A guard stored in a coroutine frame survives suspension. End its scope as soon as the operation has finished with the value. Here the update releases the write guard before taking a read guard.

```cpp
#include <xpp/event.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/sync/rwlock.h>

xpp::Promise<int> update(xpp::sync::RwLock<int> versions) {
  {
    auto write = co_await versions.write();
    ++*write;
  }
  auto read = co_await versions.read();
  co_return *read;
}

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::sync::RwLock<int> versions(41);
  auto                   current = update(versions).await();
  XPP_ASSERT(current == 42, "reader missed the update");
}
```

Guards are move-only. Destruction releases the lock. Move assignment also releases the destination's previous lock. Use pointers and references only while the guard owns access. When tasks move between workers, the value must support access on the new thread. A read lock also requires safe concurrent reads.

## Queue order and cancellation

- Acquisitions, including the callback forms, start on first poll. Contended requests join a FIFO in registration order. A `try_` operation succeeds immediately or returns `None`. It respects both queued requests and grants awaiting their next poll.
- `RwLock` grants consecutive readers at the front together. Once a writer is waiting, later readers queue behind it. Tasks on different executors can resume in a different order from their grants.
- Dropping a queued acquisition removes it. Dropping one that has been granted but has yet to resume returns the grant. Cancelling a queued writer can let readers behind it join the current readers immediately.
- Dropping a callback operation before it takes the grant skips the callback. Cancelling a suspended task releases any guard when its frame is destroyed. Changes already made remain visible to the next holder, including changes made before an exception.
- `xpp::timeout(ms, lock.write())` bounds the wait for access. A timeout drops the acquisition and returns `None`. After success the caller owns the guard and controls its lifetime.

These locks are non-recursive. Waiting for a write guard while holding a read guard on the same value can deadlock. Even a second read can queue behind a writer waiting for the first read to finish. Release the guard first, then reacquire and recheck any assumptions about the value.
