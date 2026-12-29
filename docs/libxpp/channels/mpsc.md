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

Move either receiver into `xpp::stream::from_receiver(std::move(rx))` from
`<xpp/stream.h>` to get a [`Stream<T>`](../stream.md). It drains admitted
messages before EOF. Cancelling a pending pull releases the waiter. A message
that woke it remains in the queue until a poll takes it.

## Bounded channel — `.await()`

```cpp
#include <utility>

#include <xpp/event.h>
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
auto v = rx.recv().await();     // Option<T> — none when closed and empty
auto received = rx.try_recv();  // Result<T, TryRecvError>
```

Run both fibers on one loop. The producer suspends when the buffer fills.
Moving the only sender into the task lets the receiver drain the queue
and finish when the producer exits.

```cpp
#include <cstdio>
#include <utility>

#include <xpp/event.h>
#include <xpp/fiber.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task/spawn.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

xpp::fiber([] {
  auto ch = xpp::sync::mpsc::channel<int>(4);
  auto producer = xpp::spawn_local([](xpp::sync::mpsc::Sender<int> tx) {
    return xpp::fiber([tx]() mutable {
      for (int i = 0; i < 10; ++i) tx.send(i).await();
    });
  }, std::move(ch.first));

  while (auto v = ch.second.recv().await()) {  // fiber suspends when empty
    std::printf("got %d\n", v.unwrap());
  }
  producer.join().await();
}).await();
```

## Bounded channel — `co_await` (C++20)

```cpp
#include <xpp/promise.h>
#include <xpp/sync/mpsc.h>

auto [tx, rx] = xpp::sync::mpsc::channel<int>(16);
co_await tx.send(42);
auto tx2 = tx;
co_await tx2.send(10);
auto v = co_await rx.recv();
```

## Reserve capacity before building a message

Use `reserve()` when building the next value is expensive. The first poll
claims one slot or joins the same FIFO as `send()`. Use `try_reserve()`
to decide immediately whether to start the work.

```cpp
#include <utility>

#include <xpp/own.h>
#include <xpp/sync/mpsc.h>

auto ch = xpp::sync::mpsc::channel<xpp::Own<int>>(1);
auto pending = ch.first.reserve();  // lazy
auto result = pending.await();      // or co_await std::move(pending)
if (result.is_ok()) {
  auto permit = std::move(result).unwrap();
  xpp::Own<int> value(new int(42));  // allocate after acquiring capacity
  auto sent = permit.send(std::move(value));
  if (sent.is_err()) {
    // The channel closed. Recover ownership of the allocation.
    value = std::move(sent).unwrap_err().value;
  }
}
```

A `SendPermit<T>` owns one slot. You can move it to another thread or
hold it across a suspension. Dropping it or replacing it by move assignment
returns its slot. A held permit leaves other slots usable. For example, on
a channel of capacity two, a producer can hold one permit while another
producer sends a value that the receiver can read immediately.

The FIFO orders **capacity grants**. When a slot opens, the oldest queued
writer owns it before being woken. New calls to `try_send()` and
`try_reserve()` cannot take that slot. Cancelling a queued operation removes
it from the FIFO. Cancelling after a grant passes the slot to the next
writer. Messages take their position in the ring when sent, so two permits
can send in either order.

If a reservation races with `close()`, it can succeed just before close
revokes the permit. Check the result of `permit.send(value)` to recover
an unsent value. After `close()` returns, both reservation methods report
`ReserveError::Closed`, even when the buffer is full.

## Unbounded channel — `.await()`

```cpp
#include <utility>

#include <xpp/sync/mpsc.h>

auto ch = xpp::sync::mpsc::channel<int>();  // no capacity argument
auto tx = std::move(ch.first);
auto rx = std::move(ch.second);

tx.send(42);       // void — takes by value, never blocks
tx.try_send(99);   // bool — false only if closed; otherwise always true

auto recv_p = rx.recv();      // Promise<Option<T>> — async receive
auto v = recv_p.await();      // Option<T>
auto next = rx.try_recv();    // sync receive — Option<T>
```

## Unbounded channel — `co_await` (C++20)

```cpp
#include <xpp/promise.h>
#include <xpp/sync/mpsc.h>

auto [tx, rx] = xpp::sync::mpsc::channel<int>();
tx.send(42);
auto v = co_await rx.recv();
```

## API

### Bounded `Sender<T>`

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `send(T)` | `Promise<void>` | Async send. Suspends when full; resolves after enqueue or if the channel closes. |
| `try_send(T)` | `Result<Void, TrySendError<T>>` | Sync send. Fails with `Full` or `Closed`, preserving the value in the error. |
| `reserve()` | `Promise<Result<SendPermit<T>, ReserveError>>` | Wait for a slot. Returns `ReserveError::Closed` if closed while waiting. |
| `try_reserve()` | `Result<SendPermit<T>, ReserveError>` | Claim a slot immediately or return `ReserveError::Full` or `ReserveError::Closed`. |
| `close()` | — | Explicitly close. Wakes all waiters; receiver can still drain buffered values. |

### Bounded `SendPermit<T>`

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `send(value)` | `Result<Void, TrySendError<T>>` | Consume the permit and enqueue immediately. A closed channel or a spent or moved-from permit returns `TrySendError<T>::Closed` with the unsent value. |

Pass `std::move(value)` for a move-only message. A permit covers capacity,
so its send can never report `Full`. Use nonthrowing moves in the default build.
With [xpp exceptions enabled](../promise/error.md#choose-an-exception-mode), if moving into the ring throws, the
exception propagates and the permit is spent. The ring frees the slot
immediately if it can rewind the write. If a later write already owns the
next position, the receiver frees the failed slot as it skips over it.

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
- A permit and a pending `reserve()` keep the channel state alive. Dropping
  the last `Sender` still closes the channel. Close revokes unused permits,
  including grants whose tasks have yet to resume. The receiver can finish
  while those permits are still held. A send already admitted to the ring
  before close finishes publishing or rolling back before end of stream.
- `T` must be move-constructible. Bounded channels store up to `cap` values;
  unbounded channels allocate one linked-list node per send. No copy is
  required.

## Thread safety

- Bounded send, reserve and receive use atomic operations on the fast path.
  The channel mutex protects the FIFO of waiting writers. A producer moves
  its value into the ring after releasing that mutex.
- Multiple threads can call `try_send()` and `try_reserve()` concurrently.
  Transfer a permit by moving it to a single owner.
- Unbounded: lock-free linked list. Multiple threads can `send` concurrently.
- Both channel types allow one active receive. Creating a `recv()` promise
  is lazy. Its first poll takes the receive slot until completion or
  cancellation. Polling a second receive or calling `try_recv()` while the
  slot is occupied is fatal by default. With xpp exceptions enabled, it throws
  `std::logic_error` and the first receive keeps its place even if a sender has already woken it.

## C++11 compatibility

The headers and their `.await()`/callback APIs are C++11-compatible.
`.await()` inside `xpp::fiber()` requires `XPP_FIBER`; `co_await` requires C++20.

## Complete example

A [dedicated worker](../promise/executor.md#start-a-runtime) sends three values
through a two-slot channel while the caller drains it.

```cpp
#include <utility>

#include <xpp/event.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/sync/mpsc.h>

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto bounded = xpp::sync::mpsc::channel<int>(2);
  auto bounded_tx = std::move(bounded.first);
  auto bounded_rx = std::move(bounded.second);
  bounded_tx.send(1).await();
  bounded_tx.send(2).await();
  using xpp::sync::mpsc::TrySendError;
  auto rejected = bounded_tx.try_send(3);
  XPP_ASSERT(rejected.is_err() && rejected.unwrap_err().kind == TrySendError<int>::Full,
             "expected a full queue");
  auto first = bounded_rx.try_recv();
  XPP_ASSERT(first.is_ok() && first.unwrap() == 1, "expected the oldest value");
  bounded_tx.send(3).await();
  rejected = bounded_tx.try_send(4);
  XPP_ASSERT(rejected.is_err() && rejected.unwrap_err().kind == TrySendError<int>::Full,
             "expected the third send to refill the queue");
  auto second = bounded_rx.try_recv();
  XPP_ASSERT(second.is_ok() && second.unwrap() == 2, "expected FIFO order");
  XPP_ASSERT(bounded_tx.try_send(4).is_ok(), "expected a free slot after receiving");

  auto pending = xpp::sync::mpsc::channel<int>(1);
  auto pending_tx = std::move(pending.first);
  auto pending_rx = std::move(pending.second);
  auto slot = pending_tx.reserve().await();
  XPP_ASSERT(slot.is_ok(), "expected one available slot");
  auto full = pending_tx.try_reserve();
  XPP_ASSERT(full.is_err() && full.unwrap_err() == xpp::sync::mpsc::ReserveError::Full,
             "the permit holds the only slot");
  auto sent = slot.unwrap().send(10);
  XPP_ASSERT(sent.is_ok(), "reserved send failed");
  auto got = pending_rx.recv().await();
  XPP_ASSERT(got.is_some() && got.unwrap() == 10, "expected the reserved message");

  auto runtime = xpp::Runtime::builder().workers(1).build();
  if (!runtime) return 1;
  auto ch = xpp::sync::mpsc::channel<int>(2);
  auto producer = runtime->spawn([](xpp::sync::mpsc::Sender<int> tx) {
    auto sends = xpp::all(tx.send(0), tx.send(1), tx.send(2));
    // Keep the sender alive until all three messages are queued.
    return sends.then([tx]() mutable { tx.close(); });
  }, std::move(ch.first));
  int total = 0;
  for (int i = 0; i < 3; ++i) {
    auto value = ch.second.recv().await();
    XPP_ASSERT(value.is_some(), "producer closed early");
    total += value.unwrap();
  }
  producer.join().await();
  XPP_ASSERT(ch.second.recv().await().is_none(), "expected a closed, drained channel");
  XPP_ASSERT(total == 3, "expected the sum of 0, 1 and 2");

  auto unbounded = xpp::sync::mpsc::channel<int>();
  auto unbounded_tx = std::move(unbounded.first);
  auto unbounded_rx = std::move(unbounded.second);
  XPP_ASSERT(unbounded_tx.try_send(7), "unbounded send failed");
  XPP_ASSERT(unbounded_rx.try_recv().unwrap() == 7, "unexpected unbounded message");
  unbounded_tx.close();
  XPP_ASSERT(!unbounded_tx.try_send(8), "closed channel accepted a send");
  XPP_ASSERT(unbounded_rx.try_recv().is_none(), "expected an empty channel");
  XPP_ASSERT(unbounded_rx.recv().await().is_none(), "expected end of stream");

  return 0;
}
```
