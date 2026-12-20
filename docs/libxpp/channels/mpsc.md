# mpsc

Multi-producer, single-consumer channel. Each value is consumed exactly once.

```text
Sender ──┬──▶ [v0][v1][v2] ──▶ Receiver
Sender ──┘
```

Bounded and unbounded variants available:

| Variant | API | Backend |
| --------- | ----- | --------- |
| Bounded | `channel<T>(cap)` | Lock-free ring buffer (pre-allocated slots; `cap > 0`) |
| Unbounded | `channel<T>()` | Lock-free linked list (heap-allocated per send) |

## Bounded channel — `.await()`

```cpp
#include <cstdio>
#include <thread>

#include <xpp/event.h>
#include <xpp/fiber.h>
#include <xpp/promise.h>
#include <xpp/sync/mpsc.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

auto ch = xpp::sync::mpsc::channel<int>(16);
auto tx = std::move(ch.first);
auto rx = std::move(ch.second);

// Async: .await() suspends (fiber) or blocks + drives loop
tx.send(42).await();

// Sync: returns immediately, fails when full
auto sent = tx.try_send(99);
if (sent.is_err()) { /* Full or Closed */ }

// Clone the sender for multiple producers
auto tx2 = tx;
tx2.send(10).await();

// Receive
auto v = rx.recv().await();   // Option<T> — none if closed
auto received = rx.try_recv();  // Result<T, TryRecvError>
```

With fiber — non-blocking:

```cpp
xpp::fiber([]() {
  auto ch = xpp::sync::mpsc::channel<int>(4);
  auto tx = std::move(ch.first);
  auto rx = std::move(ch.second);

  std::thread producer([&tx]() {
    for (int i = 0; i < 10; i++) tx.send(i).await();  // blocks when full
  });

  for (int i = 0; i < 10; i++) {
    auto v = rx.recv().await();  // fiber suspends when empty
    printf("got %d\n", v.unwrap());
  }
  producer.join();
}).await();
```

## Bounded channel — `co_await` (C++20)

```cpp
auto ch = xpp::sync::mpsc::channel<int>(16);
auto tx = std::move(ch.first);
auto rx = std::move(ch.second);
co_await tx.send(42);
auto tx2 = tx;
co_await tx2.send(10);
auto v = co_await rx.recv();
```

## Unbounded channel — `.await()`

```cpp
auto ch = xpp::sync::mpsc::channel<int>();  // no capacity argument
auto tx = std::move(ch.first);
auto rx = std::move(ch.second);

tx.send(42);       // void — takes by value, never blocks
tx.try_send(99);   // bool — false only if closed; otherwise always true

auto recv_p = rx.recv();      // Promise<Option<T>> — async receive
auto v = recv_p.await();      // Option<T>
auto next = rx.try_recv();    // sync receive — Option<T>
```

## Unbounded channel — `co_await`

```cpp
auto ch = xpp::sync::mpsc::channel<int>();
auto tx = std::move(ch.first);
auto rx = std::move(ch.second);
tx.send(42);
auto v = co_await rx.recv();
```

## API

### Bounded `Sender<T>`

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `send(T)` | `Promise<void>` | Async send. Suspends when full; resolves after enqueue or if the channel closes. |
| `try_send(T)` | `Result<Void, TrySendError<T>>` | Sync send. Fails with `Full` or `Closed`, preserving the value in the error. |
| `close()` | — | Explicitly close. Wakes all waiters; receiver can still drain buffered values. |

### Bounded `Receiver<T>`

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `recv()` | `Promise<Option<T>>` | Async receive. `none` when closed & empty. |
| `try_recv()` | `Result<T, TryRecvError>` | Sync receive. |

### Unbounded `UnboundedSender<T>`

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `send(T)` | `void` | Never blocks; drops the value if the channel is closed. |
| `try_send(T)` | `bool` | Never blocks; returns `false` if the channel is closed. |
| `close()` | — | Explicitly close. |

### Unbounded `UnboundedReceiver<T>`

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `recv()` | `Promise<Option<T>>` | Async receive. |
| `try_recv()` | `Option<T>` | Sync receive; returns `none` when empty. |

## Cloning, lifetime, and close

- Bounded `Sender<T>` and unbounded `UnboundedSender<T>` are copyable (copies
  share the channel state); both receivers are move-only. Moving a receiver is
  the only way to transfer it; both receivers are single-consumer. Dropping the
  sender does not invalidate an in-flight `recv()` or `send()` promise — those
  nodes keep their own reference to the channel.
- Dropping the last sender automatically closes the channel and wakes blocked
  receivers and bounded senders. `close()` is explicit and idempotent for
  shutdown and also wakes blocked senders (bounded) and receivers. A bounded
  receiver can still drain values buffered before close, then gets
  `none`/`Closed`; an unbounded receiver also drains buffered nodes before
  `recv()` returns `none`/`try_recv()` returns `none`.
- A pending `recv()` holds a reference to the read end until it completes or is
  dropped, so replacing or moving the `Receiver` handle does not close that
  channel while the receive is still outstanding. The channel closes when both
  the public receiver handle and pending receive nodes release their read-end
  references.
- Bounded `send()` parks in a FIFO when the buffer is full and is woken as
  capacity frees. If the channel closes while `send()` is pending, it resolves
  without enqueuing the value. `try_send()` returns the original value in its
  error.
- `T` must be move-constructible. Bounded channels store up to `cap` values;
  unbounded channels allocate one linked-list node per send. No copy is
  required.

## Thread safety

- Bounded: fast-path send/receive are lock-free CAS on the ring state; the
  channel mutex only appears on the full-buffer (suspended sender) path.
- Multiple threads can `try_send` concurrently.
- Unbounded: lock-free linked list. Multiple threads can `send` concurrently.
- Both channel types allow one active receive. Creating a `recv()` promise
  is lazy. Its first poll takes the receive slot until completion or
  cancellation. Polling a second receive or calling `try_recv()` while the
  slot is occupied throws `std::logic_error`. The first receive keeps its
  place even if a sender has already woken it.

## C++11 compatibility

The headers and their `.await()`/callback APIs are C++11-compatible.
`.await()` inside `xpp::fiber()` requires `XPP_FIBER`; `co_await` requires C++20.

## Complete example

```cpp
#include <cassert>
#include <thread>

#include <xpp/event.h>
#include <xpp/fiber.h>
#include <xpp/promise.h>
#include <xpp/sync/mpsc.h>

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto bounded = xpp::sync::mpsc::channel<int>(2);
  auto bounded_tx = std::move(bounded.first);
  auto bounded_rx = std::move(bounded.second);
  bounded_tx.send(1).await();
  bounded_tx.send(2).await();
  assert(bounded_tx.try_send(3).is_err());
  auto first = bounded_rx.try_recv();
  assert(first.is_ok() && first.unwrap() == 1);
  bounded_tx.send(3).await();
  assert(bounded_tx.try_send(4).is_err());
  auto second = bounded_rx.try_recv();
  assert(second.is_ok() && second.unwrap() == 2);
  assert(bounded_tx.try_send(4).is_ok());

  auto pending = xpp::sync::mpsc::channel<int>(1);
  auto pending_tx = std::move(pending.first);
  auto pending_rx = std::move(pending.second);
  auto blocked = pending_tx.send(10);
  blocked.await();
  auto got = pending_rx.recv().await();
  assert(got.is_some() && got.unwrap() == 10);

  auto fiber_chan = xpp::sync::mpsc::channel<int>(2);
  auto fiber_tx = std::move(fiber_chan.first);
  auto fiber_rx = std::move(fiber_chan.second);
  std::thread producer([&fiber_tx] {
    for (int i = 0; i < 3; ++i) fiber_tx.send(i).await();
    fiber_tx.close();
  });
  int total = 0;
  for (int i = 0; i < 3; ++i) {
    auto value = fiber_rx.recv().await();
    assert(value.is_some());
    total += value.unwrap();
  }
  assert(fiber_rx.recv().await().is_none());
  assert(total == 3);
  producer.join();

  auto unbounded = xpp::sync::mpsc::channel<int>();
  auto unbounded_tx = std::move(unbounded.first);
  auto unbounded_rx = std::move(unbounded.second);
  assert(unbounded_tx.try_send(7));
  assert(unbounded_rx.try_recv().unwrap() == 7);
  unbounded_tx.close();
  assert(!unbounded_tx.try_send(8));
  assert(unbounded_rx.try_recv().is_none());
  assert(unbounded_rx.recv().await().is_none());

  return 0;
}
```
