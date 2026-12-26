# BufWriter

## Introduction

`xpp::io::BufWriter<W>` owns an `AsyncWriter` and an 8 KiB buffer. It combines
small writes into fewer calls to the inner writer. The move-only wrapper is
itself an `AsyncWriter` for [`write_all` and `copy`](utils.md).

`write()` returns `Promise<io::Result<size_t>>`. The count tells you how many
bytes the wrapper accepted. Those bytes may still be in memory.
**Await `flush()` and check its `io::Result<void>` before closing or dropping
the writer.** Destruction discards any bytes left in the buffer.

Use [`.await()`](../promise/await.md) at a synchronous entry point or in an independent `xpp::fiber`.
Return or chain the promise in an ordinary `spawn` task or `.then()` callback.
Use `co_await` in a C++20 coroutine.

## Example — `.await()`

Pass a TCP address such as `127.0.0.1:9090` as the first argument. The peer
reads until EOF. These small writes fit in the buffer, so each successful
write accepts the whole fragment. Each `xpp::CStr` borrows a literal and
excludes its trailing NUL from `len()`. The later examples reuse these
headers and aliases on the stream's owning event loop.

```cpp
#include <cstddef>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/event.h>
#include <xpp/io/buf_writer.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>

using Writer = xpp::io::BufWriter<xpp::net::TcpStream>;
using Status = xpp::io::Result<void>;

int main(int argc, char **argv) {
  if (argc != 2) return 1;
  xpp::EventLoop loop;
  if (!loop) return 2;
  xpp::WaitScope scope(loop);

  auto conn = xpp::net::TcpStream::connect(argv[1]).await();
  if (conn.is_err()) return 3;
  Writer writer(std::move(conn).unwrap());

  const char *parts[] = {"HTTP/1.0 200 OK\r\n", "Content-Length: 5\r\n\r\n", "hello"};
  for (const char *text : parts) {
    const xpp::CStr part(text);
    auto n = writer.write(part.c_str(), part.len()).await();
    if (n.is_err() || *n != part.len()) return 4;
  }
  auto flushed = writer.flush().await();
  if (flushed.is_err()) return 5;
  writer.inner().close();
  return 0;
}
```

## Example — `co_await` (C++20)

Keep `address` alive until the coroutine completes or is dropped. This
one-shot sender returns the flush result to its caller. For retryable
failures, keep the writer in the caller as in the usage examples below.

```cpp
xpp::Promise<Status> send_reply(const char *address) {
  auto conn = co_await xpp::net::TcpStream::connect(address);
  if (conn.is_err()) co_return xpp::err(conn.unwrap_err());
  Writer writer(std::move(conn).unwrap());

  const char *parts[] = {"HTTP/1.0 200 OK\r\n", "Content-Length: 5\r\n\r\n", "hello"};
  for (const char *text : parts) {
    const xpp::CStr part(text);
    auto written = co_await xpp::io::write_all(writer, part.c_str(), part.len());
    if (written.is_err()) co_return written;
  }
  co_return co_await writer.flush();
}
```

## How it works

```text
write(src, len)
    ├── len == 0             → Ok(0)
    ├── len ≥ 8192           → flush pending bytes, then one inner.write(src, len)
    ├── len > 8192 - end     → flush pending bytes, then buffer the new bytes
    └── fits                 → copy into the buffer and return Ok(len)

flush()
    ├── pos < end            → write [pos, end), advancing pos after each success
    └── pos == end           → reset both offsets and return Ok
```

Filling the buffer exactly with small writes leaves it full. A zero-length
write skips the flush. An empty flush succeeds immediately. `flush()` sends
bytes through `inner().write()` only. If the inner writer has its own buffer,
flush that layer separately after this one succeeds. Both `write_all` and
`copy` can leave bytes in a `BufWriter`.

A flush retries short writes. A zero count with data still pending gives
`ErrorKind::WriteZero`. An inner `Err` preserves the [I/O error](error.md).
A legacy writer's negative signed count maps to `ErrorKind::Other`. A direct
write forwards the inner count, including a possible `Ok(0)`.

**Retry only the unwritten suffix.** If a flush fails after the inner writer
reports writing `ab` from `abcdef`, the same writer keeps `cdef`. Once the inner
writer can make progress, call `flush()` again. Repeating the original write
would duplicate data. If an automatic flush fails, the new input is still
unaccepted. Retry that input after the older bytes have drained. After a
short direct write, the caller owns the unsent suffix.

After cancellation, retry `flush()` only if a cancelled inner write makes
no progress. `BufWriter` advances its offset only on a reported success.
A write already submitted to [TLS](../net/tls.md) can finish after the flush
is dropped, so retrying can send the same bytes twice.

Pending `write()` and `flush()` promises retain the writer and buffer across
moves or destruction of the wrapper. Keep the borrowed source readable and
unchanged until completion or until you drop the promise. Helpers such as
`write_all` also borrow the wrapper, which must stay alive and unmoved.

Polling a second nonempty write or flush while one is pending or reporting
more bytes than requested is a [contract violation](error.md#runtime-failures-and-contract-violations).
Completion, cancellation or dropping the pending promise releases the slot.

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `BufWriter(W writer)` | | Move the writer into the wrapper. |
| `write(const void *src, size_t len)` | `Promise<io::Result<size_t>>` | Accept up to `len` bytes. A null source with nonzero length gives `InvalidInput`. |
| `flush()` | `Promise<io::Result<void>>` | Drain buffered bytes to the inner writer. |
| `inner()` | `W&` or `const W&` | Borrow the inner writer, for example to call `close()`. |

A moved-from wrapper returns `BadDescriptor` (`EBADF`) from `write()` and
`flush()`. Call `inner()` only on a wrapper that still owns its writer.

## Usage Examples

### Build HTTP response — `.await()`

The caller keeps the writer alive. If the final flush fails, it can retry
`writer.flush()` on a usable connection.

```cpp
Status respond(Writer &writer) {
  const char headers[] = "HTTP/1.0 200 OK\r\n"
                         "Content-Type: text/plain\r\n"
                         "Content-Length: 5\r\n\r\n";

  auto head = xpp::io::write_all(writer, headers, sizeof(headers) - 1).await();
  if (head.is_err()) return head;
  auto body = xpp::io::write_all(writer, "hello", 5).await();
  if (body.is_err()) return body;
  return writer.flush().await();
}
```

### Build HTTP response — `co_await` (C++20)

```cpp
xpp::Promise<Status> respond_async(Writer &writer) {
  const char headers[] = "HTTP/1.0 200 OK\r\n"
                         "Content-Type: text/plain\r\n"
                         "Content-Length: 5\r\n\r\n";

  auto head = co_await xpp::io::write_all(writer, headers, sizeof(headers) - 1);
  if (head.is_err()) co_return head;
  auto body = co_await xpp::io::write_all(writer, "hello", 5);
  if (body.is_err()) co_return body;
  co_return co_await writer.flush();
}
```

### Large bypass — `.await()`

Here `data` points to `len` readable bytes. Each request of at least 8 KiB
drains the buffered header or other pending bytes first. Advance by the
accepted count. A smaller final suffix can end up buffered, so the last
flush matters even for a large upload.

```cpp
template <class W> Status upload(xpp::io::BufWriter<W> &writer, const char *data, size_t len) {
  auto header = xpp::io::write_all(writer, "data: ", 6).await();
  if (header.is_err()) return header;
  size_t sent = 0;
  while (sent < len) {
    auto n = writer.write(data + sent, len - sent).await();
    if (n.is_err()) return xpp::err(n.unwrap_err());
    if (*n == 0) return xpp::err(xpp::io::Error(xpp::io::ErrorKind::WriteZero));
    sent += *n;
  }
  return writer.flush().await();
}
```

### Large bypass — `co_await` (C++20)

Keep `writer` and `data` valid through suspension. Both upload functions
track progress locally. On error or cancellation the caller cannot recover
the direct-write offset from a `Result<void>`. A resumable upload needs to
track that offset in caller-owned state.

```cpp
template <class W>
xpp::Promise<Status> upload_async(xpp::io::BufWriter<W> &writer, const char *data, size_t len) {
  auto header = co_await xpp::io::write_all(writer, "data: ", 6);
  if (header.is_err()) co_return header;
  size_t sent = 0;
  while (sent < len) {
    auto n = co_await writer.write(data + sent, len - sent);
    if (n.is_err()) co_return xpp::err(n.unwrap_err());
    if (*n == 0) co_return xpp::err(xpp::io::Error(xpp::io::ErrorKind::WriteZero));
    sent += *n;
  }
  co_return co_await writer.flush();
}
```

### Retry a cancelled flush

A two-byte [pipe](simplex.md) accepts `ab` and then fills up. `timeout(0, ...)`
polls once and drops the pending flush. The cancelled pipe write transfers
no bytes. After the reader frees space, the next flush writes just `cd`.

```cpp
#include <xpp/io/simplex.h>
#include <xpp/promise.h>
#include <xpp/span.h>

Status retry_flush() {
  using PipeWriter = xpp::io::BufWriter<xpp::io::SimplexWriter>;
  auto       pipe  = xpp::io::simplex(2);
  PipeWriter writer(std::move(pipe.second));
  auto       queued = xpp::io::write_all(writer, "abcd", 4).await();
  if (queued.is_err()) return queued;

  auto first = xpp::timeout(0, writer.flush()).await();
  if (first.is_some() && first.unwrap().is_err()) return first.unwrap();

  char bytes[4];
  auto prefix = xpp::io::read_exact(pipe.first, bytes, 2).await();
  if (prefix.is_err()) return prefix;
  auto retried = writer.flush().await();
  if (retried.is_err()) return retried;
  writer.inner().close();
  auto suffix = xpp::io::read_exact(pipe.first, bytes + 2, 2).await();
  if (suffix.is_err()) return suffix;
  if (xpp::Span<const char>(bytes) != xpp::Span<const char>("abcd", 4))
    return xpp::err(xpp::io::Error(xpp::io::ErrorKind::InvalidData));
  return xpp::ok;
}
```

### Close after flush

Closing the inner [TCP stream](../net/tcp.md) leaves the wrapper's buffer
intact. A small write can still fit, but a flush requiring TCP I/O or a
pending TCP write fails with `EBADF`. Shutting down the owning loop can
cancel pending TCP I/O. `.into_result()` reports `xpp::AsyncError::Cancelled`.
Check the flush before calling `close()` so the caller can handle any error
with the writer alive.

```cpp
Status finish(Writer &writer) {
  auto flushed = writer.flush().await();
  if (flushed.is_err()) return flushed;
  writer.inner().close();
  return xpp::ok;
}
```

```cpp
xpp::Promise<Status> finish_async(Writer &writer) {
  auto flushed = co_await writer.flush();
  if (flushed.is_err()) co_return flushed;
  writer.inner().close();
  co_return xpp::ok;
}
```
