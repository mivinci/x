# Split

## Introduction

`xpp::io::split(stream)` splits any type with `read(void*, size_t)` and `write(const void*, size_t)` returning `Promise<ssize_t>` into `ReadHalf<T>` and `WriteHalf<T>`. Both halves share the underlying stream via `Arc<T>` (atomic refcount), like tokio's `io::split()`. C++20 builds additionally constrain the template parameters with the `AsyncReadWriter` concept; C++11 builds use duck typing.

Keep at least one half alive and unmoved while a promise returned by either half is pending: the halves share `Arc<T>`, but a forwarding promise does not itself retain `Arc<T>` or add lifetime protection beyond what the wrapped stream provides. Destination and source buffers are borrowed and must remain valid and writable/readable until the promise completes or is destroyed. Pending operations also follow the inner stream's own lifetime and close semantics; for example, closing a `TcpStream` takes effect immediately. Operations are poll-driven in both C++11 and C++20. Use `.await()` from the top-level stack or an independent `xpp::fiber`. Inside an ordinary `spawn` task, `.then()` callback, or event callback, return or chain the promise. Inside a C++20 coroutine, use `co_await`. A synchronous `.await()` in any of those async contexts throws `xpp::BlockingAwaitError`.

## Concurrent read and write in C++11

Splitting one endpoint keeps its two directions independent. The peer writes `"in"` to supply the read and receives `"hi"` from the write. Poll all four operations together so both endpoints can make progress.

```cpp
#include <cassert>
#include <cstring>
#include <tuple>
#include <utility>
#include <xpp/io/duplex.h>
#include <xpp/io/split.h>
#include <xpp/promise_combinators.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto pair = xpp::io::duplex(64);
    auto halves = xpp::io::split(std::move(pair.first));
    auto &peer = pair.second;
    char incoming[2], outgoing[2];
    auto counts = xpp::all(
        halves.first.read(incoming, 2), halves.second.write("hi", 2),
        peer.write("in", 2), peer.read(outgoing, 2)
    ).await();
    assert(std::get<0>(counts) == 2 && std::get<1>(counts) == 2);
    assert(std::get<2>(counts) == 2 && std::get<3>(counts) == 2);
    assert(std::memcmp(incoming, "in", 2) == 0);
    assert(std::memcmp(outgoing, "hi", 2) == 0);
}
```

## Concurrent read and write in C++20

```cpp
#include <cassert>
#include <utility>
#include <xpp/io/duplex.h>
#include <xpp/io/split.h>
#include <xpp/promise_combinators.h>

xpp::Promise<void> split_and_use() {
    auto pair = xpp::io::duplex(64);
    auto halves = xpp::io::split(std::move(pair.first));
    auto &peer = pair.second;
    char received = 0, reply = 0;
    auto [read, written, sent, echoed] = co_await xpp::all(
        halves.first.read(&received, 1), halves.second.write("b", 1),
        peer.write("a", 1), peer.read(&reply, 1)
    );
    assert(read == 1 && written == 1 && sent == 1 && echoed == 1);
    assert(received == 'a' && reply == 'b');
}

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    split_and_use().await();
}
```

## How it works

```
io::split(stream)
    └── Arc<T>::make(std::move(stream))
        ├── ReadHalf<T> { Arc<T> m_inner }  → read(buf, len)
        └── WriteHalf<T> { Arc<T> m_inner } → write(buf, len), flush()

Both halves hold a copy of the Arc<T> refcount.
The underlying stream is destroyed when the last half drops.
Keep at least one half alive until pending operations complete or are
destroyed; the forwarding promise does not retain Arc<T> by itself.
ReadHalf and WriteHalf are move-only. Use the halves returned by split().
The inner stream must provide flush() for WriteHalf::flush().
```

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `split(stream)` | `pair<ReadHalf<T>, WriteHalf<T>>` | Split into shared read/write halves; C++20 constrained by `AsyncReadWriter`, C++11 duck-typed |
| `ReadHalf::read(buf, len)` | `Promise<ssize_t>` | Forward to the shared inner reader |
| `WriteHalf::write(buf, len)` | `Promise<ssize_t>` | Forward to the shared inner writer |
| `WriteHalf::flush()` | `Promise<void>` | Forward to the shared inner writer |

## Echo one byte

The peer sends a byte before the split reader waits. The split writer sends it back through the opposite buffer.

### Synchronous caller

```cpp
#include <cassert>
#include <utility>
#include <xpp/io/duplex.h>
#include <xpp/io/split.h>

int main() {
    auto pair = xpp::io::duplex(64);
    auto halves = xpp::io::split(std::move(pair.first));
    auto &peer = pair.second;
    char byte = 0;
    if (peer.write("x", 1).await() != 1) return 1;
    if (halves.first.read(&byte, 1).await() != 1) return 2;
    if (halves.second.write(&byte, 1).await() != 1) return 3;
    char reply = 0;
    if (peer.read(&reply, 1).await() != 1) return 4;
    assert(reply == 'x');
}
```

### C++20 coroutine

```cpp
#include <cassert>
#include <utility>
#include <xpp/io/duplex.h>
#include <xpp/io/split.h>

xpp::Promise<void> echo(xpp::io::DuplexStream conn) {
    auto halves = xpp::io::split(std::move(conn));
    char byte = 0;
    if (co_await halves.first.read(&byte, 1) == 1) {
        co_await halves.second.write(&byte, 1);
    }
}

int main() {
    auto pair = xpp::io::duplex(64);
    if (pair.second.write("x", 1).await() != 1) return 1;
    echo(std::move(pair.first)).await();
    char reply = 0;
    if (pair.second.read(&reply, 1).await() != 1) return 2;
    assert(reply == 'x');
}
```
