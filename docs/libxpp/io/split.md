# Split

## Introduction

`xpp::io::split(stream)` moves a stream into an `xpp::Arc<T>` and returns
two move-only handles. `ReadHalf<T>` reads from the stream and `WriteHalf<T>`
writes to it. This lets a reader and writer work independently on the same
connection.

C++11 checks the operations as they are used. C++20 requires `AsyncReadWriter`,
which checks `read()` and `write()`. Calling `WriteHalf::flush()` also
requires the stream to provide `flush()`.

## Concurrent read and write in C++11

Split one end of a [duplex](duplex.md) pipe. Its peer sends `"in"` and
receives `"hi"`. `xpp::all` polls all four operations together and returns
their `io::Result<size_t>` values in argument order. Check each result and
count before using either buffer.

```cpp
#include <cstddef>
#include <utility>

#include <xpp/event.h>
#include <xpp/io/duplex.h>
#include <xpp/io/split.h>
#include <xpp/promise.h>
#include <xpp/span.h>
#include <xpp/tuple.h>

bool transferred(const xpp::io::Result<size_t> &result, size_t expected) {
  return result.is_ok() && *result == expected;
}

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  auto  pair   = xpp::io::duplex(2);
  auto  halves = xpp::io::split(std::move(pair.first));
  auto &peer   = pair.second;
  char  incoming[2], outgoing[2];

  auto results = xpp::all(halves.first.read(incoming, 2), halves.second.write("hi", 2),
                          peer.write("in", 2), peer.read(outgoing, 2))
                   .await();
  if (!transferred(xpp::get<0>(results), 2) || !transferred(xpp::get<1>(results), 2)) return 2;
  if (!transferred(xpp::get<2>(results), 2) || !transferred(xpp::get<3>(results), 2)) return 3;
  using View = xpp::Span<const char>;
  if (View(incoming) != View("in", 2)) return 4;
  return View(outgoing) == View("hi", 2) ? 0 : 5;
}
```

## How it works

```text
ReadHalf<T>  ──read───────────┐
                              ├──▶ shared T
WriteHalf<T> ──write, flush───┘
```

The halves share ownership of one stream. Moving a half transfers its
reference and keeps the stream at the same address. The last half to drop
destroys the stream.

A default-constructed or moved-from half has no stream. Its `read()`,
`write()` or `flush()` returns a ready error with `ErrorKind::BadDescriptor`
and `raw_os_error() == EBADF`. This check also applies to zero-length
requests.

### Pending operations and close

The halves forward operations directly. The stream determines how many
operations can be pending at once, when they wake and how they report EOF or
errors. A split `DuplexStream` still allows one pending read and one pending
write on that endpoint. Polling a second operation that needs an occupied
slot is a [contract violation](error.md#runtime-failures-and-contract-violations).

`WriteHalf` exposes `write()` and `flush()` only. Dropping the write half
releases its reference. The read half still owns the stream. In particular,
dropping a split `DuplexStream` writer leaves the peer waiting for EOF.
Use a known message length when the protocol needs to finish a read while
the connection stays open.

A direct promise relies on the inner stream's lifetime guarantees. The
promise itself holds no extra copy of the halves' `Arc<T>`. Keep at least
one half alive while the operation borrows the stream. When using a
[transfer helper](utils.md), keep the specific half it borrows alive and
unmoved until completion or cancellation. Keep the destination writable and
the source readable and unchanged for as long as the operation uses them.

A successful transfer can be short. A nonempty read returns `Ok(0)` at EOF.
Native I/O errors pass through unchanged. For older custom streams, negative
counts become `ErrorKind::Other` and a completed void flush becomes `Ok`.

## Echo one byte in C++20

The peer supplies a byte before the coroutine reads it. The coroutine
returns immediately on a read error or EOF. Otherwise it writes and flushes
the reply. The caller checks the echoed count before waiting for the reply.

```cpp
#include <cstddef>
#include <utility>

#include <xpp/io/duplex.h>
#include <xpp/io/split.h>
#include <xpp/io/utils.h>

xpp::Promise<xpp::io::Result<size_t>> echo(xpp::io::DuplexStream stream) {
  auto [reader, writer] = xpp::io::split(std::move(stream));
  char byte;
  auto read = co_await reader.read(&byte, 1);
  if (read.is_err() || *read == 0) co_return read;

  auto sent = co_await writer.write(&byte, 1);
  if (sent.is_err()) co_return sent;

  auto flushed = co_await writer.flush();
  if (flushed.is_err()) co_return xpp::err(flushed.unwrap_err());
  co_return sent;
}

int main() {
  auto [stream, peer] = xpp::io::duplex(1);
  if (xpp::io::write_all(peer, "x", 1).await().is_err()) return 1;
  auto echoed = echo(std::move(stream)).await();
  if (echoed.is_err() || *echoed != 1) return 2;

  char reply;
  if (xpp::io::read_exact(peer, &reply, 1).await().is_err()) return 3;
  return reply == 'x' ? 0 : 4;
}
```

Use [`.await()`](../promise/await.md) at a synchronous entry point or in
an independent `xpp::fiber`. In an ordinary task or continuation, return or
chain the promise.

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `split(stream)` | `xpp::Pair<ReadHalf<T>, WriteHalf<T>>` | Share one stream between two move-only halves. |
| `ReadHalf::read(buf, len)` | `Promise<io::Result<size_t>>` | Read up to `len` bytes from the shared stream. |
| `WriteHalf::write(buf, len)` | `Promise<io::Result<size_t>>` | Write up to `len` bytes to the shared stream. |
| `WriteHalf::flush()` | `Promise<io::Result<void>>` | Forward the flush to the shared stream. |
