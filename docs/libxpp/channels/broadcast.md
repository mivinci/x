# broadcast

Multi-producer, multi-consumer channel. Every consumer sees every value.

```text
Sender ──┬──▶ [v0][v1][v2] ──▶ Receiver₁ (pos=2)
Sender ──┘                        Receiver₂ (pos=1)
```

Values are copied out of the shared ring buffer to each receiver, so `T` must
be copy-constructible. The bounded buffer evicts the oldest value when it wraps;
receivers that fall behind get `RecvError::Lagged`.

With `<xpp/stream.h>`, move a subscription into
`xpp::stream::from_receiver(std::move(rx))`. Its [`next_result()`](../stream.md#errors-and-end-of-stream)
reports `Err(RecvError::Lagged)` once per observed gap. Pull again to resume at
the oldest retained value. Closure after draining produces `Ok(None)`.

## Example — `.await()`

```cpp
#include <utility>

#include <xpp/event.h>
#include <xpp/string.h>
#include <xpp/sync/broadcast.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

auto ch = xpp::sync::broadcast::channel<xpp::String>(16);
auto tx = std::move(ch.first);
auto rx1 = std::move(ch.second);
auto rx2 = tx.subscribe();

tx.send(xpp::String::from_utf8("hello").unwrap()).await().unwrap();
tx.send(xpp::String::from_utf8("world").unwrap()).await().unwrap();

// Both receivers see both values
auto v1 = rx1.recv().await();  // Ok("hello")
auto v2 = rx2.recv().await();  // Ok("hello")
auto v3 = rx1.recv().await();  // Ok("world")
auto v4 = rx2.recv().await();  // Ok("world")

// Late subscriber only sees future values
auto rx3 = tx.subscribe();
tx.send(xpp::String::from_utf8("!").unwrap()).await().unwrap();
auto v5 = rx3.recv().await();  // Ok("!") — didn't see hello/world
```

## Example — `co_await` (C++20)

```cpp
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/sync/broadcast.h>

auto [tx, rx1] = xpp::sync::broadcast::channel<xpp::String>(16);
auto rx2 = tx.subscribe();
(co_await tx.send(xpp::String::from_utf8("hello").unwrap())).unwrap();
(co_await tx.send(xpp::String::from_utf8("world").unwrap())).unwrap();
auto v1 = co_await rx1.recv();  // Ok("hello")
auto v2 = co_await rx2.recv();  // Ok("hello")
```

## Handling lag

```cpp
#include <utility>

#include <xpp/sync/broadcast.h>

auto ch = xpp::sync::broadcast::channel<int>(2);
auto tx = std::move(ch.first);
auto rx = std::move(ch.second);

tx.try_send(1).unwrap();
tx.try_send(2).unwrap();
tx.try_send(3).unwrap();  // buffer full → 1 is evicted

auto next = rx.recv().await();
if (next.is_err() && next.unwrap_err() == xpp::sync::broadcast::RecvError::Lagged) {
  next = rx.recv().await();  // Ok(2) — resume at the oldest retained value
}
```

## API

### `Sender<T>`

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `send(T)` | `Promise<Result<size_t, SendError<T>>>` | Send value to all active receivers. Returns receiver count; resolves immediately. |
| `try_send(T)` | `Result<size_t, SendError<T>>` | Synchronous send; evicts oldest when full. |
| `subscribe()` | `Receiver<T>` | Create a receiver starting at the current tail (future values only). |
| `receiver_count()` | `size_t` | Number of active receivers. |
| `len()` | `size_t` | Number of buffered values. |
| `close()` | — | Explicitly close the channel. |

### `Receiver<T>`

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `recv()` | `Promise<Result<T, RecvError>>` | Next value, or `Lagged`/`Closed`. |
| `try_recv()` | `Result<T, TryRecvError>` | Synchronous receive. |

### Error types

| Type | Variant | Description |
| ------ | --------- | ------------- |
| `RecvError` | `Lagged` | Values were evicted before reading. |
| | `Closed` | Receiver was deactivated, or channel closed with no value left. |
| `TryRecvError` | `Empty` | No value available. |
| | `Closed` | Channel empty and closed. |
| | `Lagged` | Values were evicted before reading. |
| `SendError<T>` | `NoReceiver(v)` | No receivers subscribed; value returned. |

## Cloning, lifetime, and close

- `Sender<T>` is copyable (copies share the channel state); multiple senders are
  supported. Dropping the last sender closes the channel and wakes pending
  receivers. `close()` closes it explicitly, and a receiver can still drain
  values already buffered after close.
- `Receiver<T>` is move-only. Synchronous subscribers store their cursor inline.
  The first `recv()` shares that cursor with pending operations. Both
  `try_recv()` and `recv()` advance it. Moving it preserves its position. A pending
  `recv()` holds the shared receiver state, so it remains valid when the
  `Receiver` handle is moved; it still returns `Lagged` or the buffered value
  according to the cursor. Dropping the `Receiver` handle deactivates its shared
  state, so a pending `recv()` resolves with `RecvError::Closed` on its next
  poll, even if the cursor was behind; deactivation is checked before lag.
  Receiver-state drops also occur on destruction or move reassignment, with the
  same behavior.
- While a receiver handle is active, `recv()` reads and advances only that
  receiver's cursor. Each active receiver gets its own copied value from the
  shared ring buffer, so `T` must be copy-constructible.
- A sender with no active receivers fails `send`/`try_send` with
  `SendError::NoReceiver` and returns the value; calling `subscribe()` later
  creates a receiver that sees only subsequent values.

## Thread safety

- Send and receive operations serialize on the channel mutex.
- Receiver is single-consumer.
- Multiple senders (cloned Sender) supported.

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
#include <xpp/sync/broadcast.h>

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto ch = xpp::sync::broadcast::channel<xpp::String>(2);
  auto tx = std::move(ch.first);
  auto rx1 = std::move(ch.second);
  auto rx2 = tx.subscribe();

  tx.send(xpp::String::from_utf8("hello").unwrap()).await().unwrap();
  tx.send(xpp::String::from_utf8("world").unwrap()).await().unwrap();
  XPP_ASSERT(rx1.recv().await().unwrap() == "hello", "rx1 missed the first message");
  XPP_ASSERT(rx2.recv().await().unwrap() == "hello", "rx2 missed the first message");
  XPP_ASSERT(rx1.recv().await().unwrap() == "world", "rx1 missed the second message");
  XPP_ASSERT(rx2.recv().await().unwrap() == "world", "rx2 missed the second message");

  auto late = tx.subscribe();
  tx.send(xpp::String::from_utf8("!").unwrap()).await().unwrap();
  XPP_ASSERT(late.recv().await().unwrap() == "!", "late subscriber saw an earlier message");

  auto lag = xpp::sync::broadcast::channel<int>(2);
  auto lag_tx = std::move(lag.first);
  auto lag_rx = std::move(lag.second);
  lag_tx.try_send(1).unwrap();
  lag_tx.try_send(2).unwrap();
  lag_tx.try_send(3).unwrap();
  auto missed = lag_rx.recv().await();
  XPP_ASSERT(missed.is_err(), "expected eviction");
  XPP_ASSERT(missed.unwrap_err() == xpp::sync::broadcast::RecvError::Lagged, "expected lag");
  XPP_ASSERT(lag_rx.recv().await().unwrap() == 2, "expected the oldest retained message");
  XPP_ASSERT(lag_rx.recv().await().unwrap() == 3, "expected the latest message");

  return 0;
}
```
