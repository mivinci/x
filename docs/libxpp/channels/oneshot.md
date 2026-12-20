# oneshot

Single-value, single-use channel. Think "async return value".

```text
Sender ──(value)──▶ Receiver
```

Once `send()` is called, the `Receiver`'s promise resolves. Calling `send()`
more than once is safe — only the first call takes effect (atomic CAS).
`T` must be move-constructible; no copy is required. For `T = void`, use
`Sender<void>::send()` with no argument.

## Example — `.await()`

```cpp
#include <thread>

#include <xpp/event.h>
#include <xpp/promise.h>
#include <xpp/sync/oneshot.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

auto ch = xpp::sync::oneshot::channel<int>();
auto tx = std::move(ch.first);
auto rx = std::move(ch.second);

std::thread worker([&tx]() {
  tx.send(42);
  tx.send(99);  // ignored — the channel resolves only once
});

int result = std::move(rx).recv().await();  // resolves when worker sends
// result == 42
worker.join();
```

With `xpp::fiber()` — non-blocking:

```cpp
#include <cstdio>
#include <thread>

#include <xpp/event.h>
#include <xpp/fiber.h>
#include <xpp/promise.h>
#include <xpp/sync/oneshot.h>

xpp::fiber([]() {
  auto ch = xpp::sync::oneshot::channel<int>();
  auto tx = std::move(ch.first);
  auto rx = std::move(ch.second);
  std::thread worker([&tx]() { tx.send(42); });
  int result = std::move(rx).recv().await();  // fiber suspends
  worker.join();
  return result;
}).then([](int v) { printf("got %d\n", v); }).await();
```

## Example — `co_await` (C++20)

```cpp
#include <thread>

#include <xpp/promise.h>
#include <xpp/sync/oneshot.h>

xpp::Promise<int> await_result() {
  auto ch = xpp::sync::oneshot::channel<int>();
  auto tx = std::move(ch.first);
  auto rx = std::move(ch.second);
  std::thread worker([&tx]() { tx.send(42); });
  int value = co_await std::move(rx).recv();
  worker.join();
  co_return value;
}
```

## API

| Type | Method | Description |
| -------- | --------- | ------------- |
| `Sender<T>` | `send(T value)` | Send the value. Idempotent — only the first call resolves. |
| `Sender<void>` | `send()` | Completion-only send with no payload. |
| `Receiver<T>` | `recv() &&` | Returns `Promise<T>`. Resolves when `send()` is called. |
| `channel<T>()` | `std::pair<Sender<T>, Receiver<T>>` | Create a channel. Both halves are move-only. |

## Lifetime and close

- Oneshot is neither cloneable (for the receiver) nor explicitly closeable. It
  has no `close()` and no RAII close: dropping the `Sender` does not resolve or
  reject the receiver, so awaiting `recv()` never completes unless `send()` is
  called.
- Dropping the `Receiver` (or the promise returned by `recv()`) makes a later
  `send()` discard its value silently. The sender has no `is_closed` state and
  remains safe to call; later sends are no-ops because the resolver's weak
  reference can no longer upgrade.
- `recv()` consumes the `Receiver` (it is rvalue-qualified), so it can only be
  called once. `Sender::send()` may be called more than once, but only the
  first resolution wins. A `PromiseResolver` remains safe to use after the
  receiver handle or promise is dropped because it holds a weak reference;
  `resolve()` still upgrades the weak reference before claiming the state.

## Thread safety

`Sender::send()` is inherently thread-safe — `PromiseResolver` stores an
`ArcWeak` and `resolve()` upgrades it before an atomic CAS claims the result.
The `Sender` can be moved to another thread and `send()` called from there
without additional synchronization. The `Receiver` is an ordinary move-only
handle; await `recv()` on the thread that owns it.

## C++11 compatibility

The header and its `.await()`/`.then()` API are C++11-compatible. Non-blocking
`.await()` inside `xpp::fiber()` requires `XPP_FIBER`; `co_await` requires C++20.

## Complete example

```cpp
#include <cassert>
#include <thread>

#include <xpp/event.h>
#include <xpp/fiber.h>
#include <xpp/promise.h>
#include <xpp/sync/oneshot.h>

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto ch = xpp::sync::oneshot::channel<int>();
  auto tx = std::move(ch.first);
  auto rx = std::move(ch.second);

  std::thread worker([&tx] {
    tx.send(42);
    tx.send(99);
  });
  int result = std::move(rx).recv().await();
  assert(result == 42);
  worker.join();

  auto void_ch = xpp::sync::oneshot::channel<void>();
  void_ch.first.send();
  std::move(void_ch.second).recv().await();

  return 0;
}
```
