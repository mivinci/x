# Notify

Reusable multi-waiter notification primitive. Unlike oneshot, Notify can be
used repeatedly — after `notify_one()` wakes a waiter, a subsequent call to
`notified()` will park the coroutine until the next notification.

Think "manual condvar": a sender can signal waiting coroutines without
sending data.

## Example — `.await()`

```cpp
#include <xpp/event.h>
#include <xpp/promise.h>
#include <xpp/sync/notify.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

xpp::sync::Notify n;

// notified() registers each waiter immediately.
auto p1 = n.notified();
auto p2 = n.notified();

n.notify_one();     // wakes exactly one waiter; p1 or p2
n.notify_waiters(); // wakes all remaining waiters

p1.await();
p2.await();
```

With fiber — non-blocking:

```cpp
#include <chrono>
#include <cstdio>
#include <thread>

#include <xpp/event.h>
#include <xpp/fiber.h>
#include <xpp/promise.h>
#include <xpp/sync/notify.h>

xpp::fiber([]() {
  xpp::sync::Notify n;

  std::thread worker([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    n.notify_one();
  });

  n.notified().await();  // fiber suspends, event loop continues
  worker.join();
  printf("woken up\n");
}).await();
```

## Example — `co_await` (C++20)

```cpp
#include <xpp/promise.h>
#include <xpp/sync/notify.h>

xpp::Promise<void> wait_for_signal(xpp::sync::Notify &n) {
  co_await n.notified();  // suspends until notified; returns immediately if pending
  co_return;
}

// From another coroutine or thread:
//   n.notify_one()     wakes one registered waiter
//   n.notify_waiters() wakes all currently registered waiters
```

## When notify arrives before notified()

If a worker thread calls `notify_one()` before any coroutine has called
`notified()`, the notification is accumulated as a pending count. The next
`notified()` call resolves immediately without suspending.

If `notify_waiters()` runs when no waiters are registered, it also accumulates
one pending notification. Pending notifications are consumed one at a time:
two early `notify_one()` calls satisfy two later `notified()` calls, while one
early `notify_waiters()` call adds only one. When at least one waiter is
registered, `notify_one()` resolves one waiter and `notify_waiters()` resolves
all waiters registered at that moment; neither adds a pending notification.

```cpp
xpp::sync::Notify n;

// No waiters registered yet:
n.notify_one();

n.notified().await();  // resolves immediately — notification was pending
```

`notified()` registers its waiter synchronously inside the call; `.await()` and
`co_await` only poll the returned promise. Dropping a returned promise before it
resolves leaves a non-pending resolver in the waiter list, and later `notified()`
/`notify_*` calls discard stale entries lazily only from the back of that list.
Those dropped waiters have no live promise to resolve and do not consume a
pending notification; they can remain in the list until they reach the back.

There is no `close()` or sender/receiver lifetime for `Notify`.

## API

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `notified()` | `Promise<void>` | Register a waiter (or consume one pending notification). |
| `notify_one()` | `void` | Wake one waiter, or accumulate one pending notification. |
| `notify_waiters()` | `void` | Wake all current waiters, or accumulate one pending notification if none are waiting. |

## Internals

Uses `loom::Mutex<std::vector<PromiseResolver<void>>>` for the waiter list. An atomic
pending counter handles the "notify before notified" race; the pending
increment happens under the same lock as waiter registration, and a waiter
re-checks the pending count under that lock before parking.

```text
notified() → m_pending > 0? → resolve immediately (lock-free fast path)
          → lock → re-check pending → discard stale → push_back resolver → unlock

notify_one() → lock → waiters empty? → m_pending++ → unlock
            → otherwise pop_back one resolver → unlock → resolve

notify_waiters() → lock → waiters empty? → m_pending++ → unlock
                → otherwise swap all resolvers out → unlock → resolve all
```

## Thread safety

`PromiseResolver::resolve()` holds an `ArcWeak` to the shared resolve state
and upgrades it before claiming `Waiting` with an atomic CAS. The pending
counter is atomic. Cross-thread wakeup flows through
`PromiseWaker::wake()` → `LoopState::enqueue()` / `xEventLoopWake()` for
loop-bound waiters, and through the condition-variable path when the waiter
was created without an event loop.
Both `notify_one()` and `notify_waiters()` may be called from any thread.
`notified()` uses a shared mutex-protected waiter vector; a returned promise can
be awaited from the thread that owns its poll context.

## C++11 compatibility

`Notify` and its `.await()`/`.then()` API are C++11-compatible. Non-blocking
`.await()` inside `xpp::fiber()` requires `XPP_FIBER`; `co_await` requires C++20.

## Complete example

```cpp
#include <cassert>
#include <chrono>
#include <thread>

#include <xpp/event.h>
#include <xpp/fiber.h>
#include <xpp/promise.h>
#include <xpp/sync/notify.h>

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::sync::Notify n;
  n.notify_one();
  n.notified().await();

  auto one = n.notified();
  n.notify_one();
  one.await();

  auto p1 = n.notified();
  auto p2 = n.notified();
  n.notify_one();
  n.notify_waiters();
  p1.await();
  p2.await();

  std::thread worker([&n] {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    n.notify_one();
  });
  xpp::fiber([&n] {
    n.notified().await();
    return true;
  }).await();
  worker.join();

  return 0;
}
```
