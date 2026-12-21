# Mutex and RwLock

`xpp::sync::Mutex<T>` gives one task mutable access to a value. `xpp::sync::RwLock<T>` lets readers share const access and a writer take exclusive access. Both construct `T` in place. Copies of a lock refer to the same value and queue. An acquisition or guard keeps the value alive independently of the original handle.

A pending acquisition suspends the task so its event loop can run the current holder. For a short, synchronous critical section, `xpp::sys::Mutex<T>` blocks the calling thread. Keep a synchronous guard within that section and release it before awaiting other work.

| Header | Operation | Return type | Access |
| --- | --- | --- | --- |
| `<xpp/sync/mutex.h>` | `lock()` | `Promise<Guard>` | `T&` |
| | `try_lock()` | `Option<Guard>` | `T&` |
| `<xpp/sync/rwlock.h>` | `read()` | `Promise<ReadGuard>` | `const T&` |
| | `try_read()` | `Option<ReadGuard>` | `const T&` |
| | `write()` | `Promise<WriteGuard>` | `T&` |
| | `try_write()` | `Option<WriteGuard>` | `T&` |

## A shared counter in C++11

Each task returns a chain that waits for the mutex, updates the counter and releases its guard when the callback returns. The main thread drives both tasks with `await()`.

```cpp
#include <cassert>
#include <utility>

#include <xpp/event.h>
#include <xpp/promise_combinators.h>
#include <xpp/spawn.h>
#include <xpp/sync/mutex.h>

using Counter = xpp::sync::Mutex<int>;

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    Counter count(0);
    auto increment = [count] {
        return count.lock().then([](Counter::Guard value) { ++*value; });
    };
    auto a = xpp::spawn(increment);
    auto b = xpp::spawn(increment);
    xpp::all(std::move(a), std::move(b)).await();
    auto value = count.try_lock();
    assert(value && *value.unwrap() == 2);
}
```

Guards are move-only. Destruction releases the lock. Moving a guard transfers access, and move assignment also releases the destination's previous lock. References and pointers obtained from a guard are valid for the duration of its access. In a chain, a callback's local guard goes out of scope when the callback returns, even if the return value is another promise.

## Reading and updating in C++20

A guard stored in a coroutine frame survives suspension. End its scope as soon as the operation has finished with the value. Here the update releases the write guard before taking a read guard.

```cpp
#include <cassert>

#include <xpp/event.h>
#include <xpp/sync/rwlock.h>

using Versions = xpp::sync::RwLock<int>;

xpp::Promise<int> update(Versions versions) {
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
    Versions versions(41);
    auto current = update(versions).await();
    assert(current == 42);
}
```

## Queue order and cancellation

- `lock()`, `read()` and `write()` start on first poll. Contended requests join a FIFO in polling order. A `try_` operation succeeds immediately or returns `None`. It respects both queued requests and grants awaiting their next poll.
- `RwLock` grants consecutive readers at the front together. Once a writer is waiting, later readers queue behind it. Tasks on different executors can resume in a different order from their grants.
- Dropping a queued acquisition removes it. Dropping one that has been granted but has yet to resume returns the grant. Cancelling a queued writer can let readers behind it join the current readers immediately.
- `xpp::timeout(ms, lock.write())` bounds the wait for access. A timeout drops the acquisition and returns `None`. After success the caller owns the guard and controls its lifetime.

These locks are non-recursive. Waiting for a write guard while holding a read guard on the same value can deadlock. Even a second read can queue behind a writer waiting for the first read to finish. Release the guard first, then reacquire and recheck any assumptions about the value.
