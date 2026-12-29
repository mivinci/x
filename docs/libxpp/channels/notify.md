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

A local task can signal the fiber after a timer fires. Both share the
`Notify` through `xpp::Rc` on the same loop.

```cpp
#include <cstdio>

#include <xpp/event.h>
#include <xpp/fiber.h>
#include <xpp/promise.h>
#include <xpp/rc.h>
#include <xpp/sync/notify.h>
#include <xpp/task/spawn.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

xpp::fiber([] {
  auto n = xpp::Rc<xpp::sync::Notify>::make();
  auto worker = xpp::spawn_local([n] {
    return xpp::after(10).then([n] { n->notify_one(); });
  });

  xpp::all(n->notified(), worker.join()).await();  // only the fiber suspends
  std::puts("woken up");
}).await();
```

## Example — `co_await` (C++20)

Keep `n` alive until `wait_for_signal` finishes.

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
#include <xpp/sync/notify.h>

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

`xpp::sys::Mutex<Vec<PromiseResolver<void>>>` protects the waiter list.
An atomic counter records notifications that arrive before a waiter registers.
The notifier increments it under the same lock that the waiter takes to check
the count again before parking.

```text
notified() → m_pending > 0? → resolve immediately (lock-free fast path)
          → lock → re-check pending → discard stale → push resolver → unlock

notify_one() → lock → waiters empty? → m_pending++ → unlock
            → otherwise pop one resolver → unlock → resolve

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

The last notification comes from a [dedicated worker](../promise/executor.md#start-a-runtime).
Each thread holds an `xpp::Arc` to keep the same `Notify` alive.

```cpp
#include <utility>

#include <xpp/arc.h>
#include <xpp/event.h>
#include <xpp/fiber.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/sync/notify.h>

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto n = xpp::Arc<xpp::sync::Notify>::make();
  n->notify_one();
  n->notified().await();

  auto one = n->notified();
  n->notify_one();
  one.await();

  auto p1 = n->notified();
  auto p2 = n->notified();
  n->notify_one();
  n->notify_waiters();
  p1.await();
  p2.await();

  auto runtime = xpp::Runtime::builder().workers(1).build();
  if (!runtime) return 1;
  auto waiter = xpp::fiber([n] { n->notified().await(); });
  auto worker = runtime->spawn([n] {
    return xpp::after(10).then([n] { n->notify_one(); });
  });
  xpp::all(std::move(waiter), worker.join()).await();

  return 0;
}
```
