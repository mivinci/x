# watch

Single-value, version-tracked channel. Only the latest value is retained.
Each receiver tracks which version it has "seen".

```text
Sender ──(value)──▶ [latest] ──▶ Receiver₁ (seen=v2)
                    version++    Receiver₂ (seen=v1)
```

Use for configuration hot-reload, state observation, or any pattern where
consumers want the *latest* value, not every intermediate value.

## Example — `.await()`

```cpp
#include <iostream>
#include <utility>

#include <xpp/event.h>
#include <xpp/string.h>
#include <xpp/sync/watch.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

auto ch = xpp::sync::watch::channel<xpp::String>(xpp::String::from_utf8("localhost:8080").unwrap());
auto tx = std::move(ch.first);
auto rx = std::move(ch.second);

// Wait for changes
tx.send(xpp::String::from_utf8("0.0.0.0:9090").unwrap()).unwrap();
for (int i = 0; i < 2; ++i) {
    auto r = rx.changed().await();
    if (r.is_err()) break;  // sender dropped or receiver deactivated

    {
        auto ref = rx.borrow_and_update();
        std::cout << *ref << "\n";
    }
    if (i == 0) tx.send(xpp::String::from_utf8("localhost:9090").unwrap()).unwrap();
}
```

## Example — `co_await` (C++20)

```cpp
#include <iostream>

#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/sync/watch.h>

auto [tx, rx] = xpp::sync::watch::channel(xpp::String::from_utf8("localhost:8080").unwrap());
tx.send(xpp::String::from_utf8("0.0.0.0:9090").unwrap()).unwrap();
for (int i = 0; i < 2; ++i) {
    auto r = co_await rx.changed();
    if (r.is_err()) break;
    {
        auto ref = rx.borrow_and_update();
        std::cout << *ref << "\n";
    }
    if (i == 0) tx.send(xpp::String::from_utf8("localhost:9090").unwrap()).unwrap();
}
```

## "Seen" semantics

```text
Initial: version=0, rx.seen=0
subscribe(): rx.seen=current version   (new receiver has seen current value)

tx.send("hello")   → version=1
rx.changed()       → version≠seen → mark seen=1, return Ok
rx.changed()       → version==seen → wait

tx.send("world")   → version=2
rx.changed()       → resume, seen=2, return Ok
```

`changed()` checks the current version when polled and marks it seen when it
returns `Ok`. `borrow()` reads without marking seen — `changed()` will still
trigger. `borrow_and_update()` reads AND marks seen — `changed()` will wait for
the next send.

Multiple versions may advance before a receiver polls again; `changed()` only
reports that at least one unseen value exists and then marks the latest version
as seen. `borrow_and_update()` returns the latest stored value.

## API

### `Sender<T>`

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `send(T)` | `Result<T, SendError<T>>` | Replace value. Returns the old value; fails with `NoReceiver` if there are no active receivers. |
| `borrow()` | `Ref<T>` | Read-lock current value. |
| `subscribe()` | `Receiver<T>` | Add a receiver that has already seen the current value. |
| `receiver_count()` | `size_t` | Number of active receivers. |
| `is_closed()` | `bool` | True when there are no active receivers. |
| `closed()` | `Promise<void>` | Resolves when all receivers are dropped or the last sender is dropped. |

### `Receiver<T>`

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `changed()` | `Promise<Result<void, RecvError>>` | Wait for an unseen value; marks the latest version seen on `Ok`. Fails with `RecvError` if the receiver was deactivated, or if the last sender was dropped and no unseen value exists. |
| `has_changed()` | `Result<bool, RecvError>` | Sync check, does NOT mark seen. Fails with `RecvError` if the receiver was deactivated or the last sender was dropped after no unseen value exists. |
| `borrow_and_update()` | `Ref<T>` | Read + mark seen. |
| `borrow()` | `Ref<T>` | Read, does NOT mark seen. |

### `Ref<T>`

A read guard holds an exclusive lock on the shared value. Another `borrow()`
or `send()` waits until the guard is destroyed. End the guard's scope before
sending, borrowing again or suspending. Copy the value first if you need
it after a wait.

`Ref<T>` is move-only. It retains the shared channel state, so a borrow remains
valid even after both original handles are dropped.

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `operator*()` | `const T&` | Access the value. |
| `operator->()` | `const T*` | Access members. |

## Cloning, lifetime, and close

- `Sender<T>` is copyable (copies share one sender count); multiple senders are
  supported. Dropping the last sender closes the value stream: pending
  `changed()`/`closed()` waiters are woken, and subsequent `changed()` calls
  fail with `RecvError` unless an unseen value was already available.
  `closed()` also resolves when the active receiver count reaches zero.
  `is_closed()` reports only the receiver count (`receiver_count() == 0`), not
  whether senders remain. `send()` fails with `SendError::NoReceiver` when no
  active receivers remain, even if a sender is still alive.
  `Sender::subscribe()` can add a receiver again after the active receiver
  count reaches zero.
- `Receiver<T>` is move-only. Moving it preserves its seen version and active
  wait state; a pending `changed()` follows the moved receiver and remains valid.
- Dropping a `Receiver` deactivates it. A pending `changed()` on that receiver
  resolves with `RecvError`, and `has_changed()` fails. Other receivers and the
  sender are unaffected.
- `T` is passed to `watch::channel(const T&)` and stored by copy construction,
  so `T` must be copy-constructible. `send(T)` moves the new value in and returns
  the previous value by move.

## Thread safety

- An `xpp::sys::Mutex` protects the value and its version. Readers and writers take the same exclusive lock.
- `Ref<T>` releases the lock on destruction. Drop it on the borrowing thread before suspending a task.
- Cross-thread wakeup uses the channel's shared `WaitList`; each wake re-polls
  the readiness predicate before parking.

## C++11 compatibility

The header and its `.await()`/callback API are C++11-compatible (`.await()`
outside a fiber parks on the event loop; stackful non-blocking waits require
`XPP_FIBER`). `co_await` requires C++20.

## Complete example

```cpp
#include <utility>

#include <xpp/event.h>
#include <xpp/panic.h>
#include <xpp/string.h>
#include <xpp/sync/watch.h>

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto ch = xpp::sync::watch::channel<xpp::String>(xpp::String::from_utf8("old").unwrap());
  auto tx = std::move(ch.first);
  auto rx = std::move(ch.second);

  tx.send(xpp::String::from_utf8("new").unwrap()).unwrap();
  auto result = rx.changed().await();
  XPP_ASSERT(result.is_ok(), "expected a new version");
  {
    auto value = rx.borrow_and_update();
    XPP_ASSERT(*value == "new", "unexpected updated value");
  }
  {
    auto borrow = rx.borrow();
    XPP_ASSERT(*borrow == "new", "borrow should read the same version");
  }
  XPP_ASSERT(!rx.has_changed().unwrap(), "version should be marked seen");

  auto pending = rx.changed();
  auto moved = std::move(rx);
  tx.send(xpp::String::from_utf8("latest").unwrap()).unwrap();
  XPP_ASSERT(pending.await().is_ok(), "pending wait should follow the moved receiver");
  {
    auto value = moved.borrow();
    XPP_ASSERT(*value == "latest", "moved receiver missed the update");
  }
  XPP_ASSERT(!moved.has_changed().unwrap(), "wait should mark the latest version seen");

  auto late = tx.subscribe();
  XPP_ASSERT(!late.has_changed().unwrap(), "new subscriber should start at the current version");
  tx.send(xpp::String::from_utf8("final").unwrap()).unwrap();
  XPP_ASSERT(late.changed().await().is_ok(), "new subscriber missed the next update");
  {
    auto value = late.borrow_and_update();
    XPP_ASSERT(*value == "final", "unexpected final value");
  }

  return 0;
}
```
