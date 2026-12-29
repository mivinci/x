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

Use `.workers(1)` to [start a dedicated worker](../promise/executor.md#start-a-runtime).
Move the sender into its task and wait for the result on the calling thread.

```cpp
#include <utility>

#include <xpp/runtime.h>
#include <xpp/sync/oneshot.h>

int main() {
  auto runtime = xpp::Runtime::builder().workers(1).build();
  if (!runtime) return 1;
  auto ch = xpp::sync::oneshot::channel<int>();
  auto worker = runtime->spawn([](xpp::sync::oneshot::Sender<int> tx) {
    tx.send(42);
    tx.send(99);  // ignored — the channel resolves only once
  }, std::move(ch.first));

  int result = std::move(ch.second).recv().await();
  worker.join().await();
  return result == 42 ? 0 : 1;
}
```

With `xpp::fiber()`, the receiver can suspend while a local task sends on the same loop.

```cpp
#include <cstdio>
#include <utility>

#include <xpp/event.h>
#include <xpp/fiber.h>
#include <xpp/promise.h>
#include <xpp/sync/oneshot.h>
#include <xpp/task/spawn.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

xpp::fiber([]() {
  auto ch = xpp::sync::oneshot::channel<int>();
  auto worker = xpp::spawn_local([](xpp::sync::oneshot::Sender<int> tx) {
    tx.send(42);
  }, std::move(ch.first));
  int result = std::move(ch.second).recv().await();
  worker.join().await();
  return result;
}).then([](int v) { std::printf("got %d\n", v); }).await();
```

## Example — `co_await` (C++20)

Run `await_result()` on a bound event loop. The local task owns the sender
even if the coroutine is cancelled before the task runs.

```cpp
#include <utility>

#include <xpp/promise.h>
#include <xpp/sync/oneshot.h>
#include <xpp/task/spawn.h>

xpp::Promise<int> await_result() {
  auto [tx, rx] = xpp::sync::oneshot::channel<int>();
  auto worker = xpp::spawn_local([tx = std::move(tx)]() mutable { tx.send(42); });
  int value = co_await std::move(rx).recv();
  co_await worker.join();
  co_return value;
}
```

## API

| Type | Method | Description |
| -------- | --------- | ------------- |
| `Sender<T>` | `send(T value)` | Send the value. Idempotent — only the first call resolves. |
| `Sender<void>` | `send()` | Completion-only send with no payload. |
| `Receiver<T>` | `recv() &&` | Returns `Promise<T>`. Resolves when `send()` is called. |
| `channel<T>()` | `xpp::Pair<Sender<T>, Receiver<T>>` | Create a channel. Both halves are move-only. |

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
#include <utility>

#include <xpp/panic.h>
#include <xpp/runtime.h>
#include <xpp/sync/oneshot.h>

int main() {
  auto runtime = xpp::Runtime::builder().workers(1).build();
  if (!runtime) return 1;
  auto ch = xpp::sync::oneshot::channel<int>();
  auto worker = runtime->spawn([](xpp::sync::oneshot::Sender<int> tx) {
    tx.send(42);
    tx.send(99);
  }, std::move(ch.first));
  int result = std::move(ch.second).recv().await();
  worker.join().await();
  XPP_ASSERT(result == 42, "the first send wins");

  auto void_ch = xpp::sync::oneshot::channel<void>();
  void_ch.first.send();
  std::move(void_ch.second).recv().await();

  return 0;
}
```
