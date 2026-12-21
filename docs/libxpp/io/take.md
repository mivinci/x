# Take

## Introduction

`xpp::io::Take<R>` owns an `AsyncReader` and limits how many bytes it can
return. Once the limit reaches zero, reads give `Ok(0)` without calling the
inner reader. This lets [`read_all` and `copy`](utils.md) stop at a protocol
boundary even when the peer keeps the connection open.

`read()` returns `Promise<io::Result<size_t>>`. A short read consumes only the
bytes returned. An error or early EOF leaves the remaining count intact.
**A limit is an upper bound.** For a fixed-length body, check both the
collection result and `remaining()` to detect truncation.

`Take` is move-only and poll-driven in C++11 and C++20. Use `.await()` at a
synchronous entry point or in an independent `xpp::fiber`. Return or chain
the promise in an ordinary `spawn` task or `.then()` callback. Use `co_await`
in a C++20 coroutine. Calling `.await()` in those tasks, callbacks or
coroutines throws `xpp::BlockingAwaitError`.

## Example — `.await()`

Pass a TCP address such as `127.0.0.1:9090` as the first argument. The peer
sends at least 128 bytes or closes its write side. This program accepts a
shorter prefix and prints both counts. The later examples reuse these
headers and aliases on the stream's owning event loop.

```cpp
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/event.h>
#include <xpp/io/take.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/vec.h>

using Limited = xpp::io::Take<xpp::net::TcpStream>;
using Data    = xpp::io::Result<xpp::Vec<uint8_t>>;

int main(int argc, char **argv) {
  if (argc != 2) return 1;
  xpp::EventLoop loop;
  if (!loop) return 2;
  xpp::WaitScope scope(loop);

  auto conn = xpp::net::TcpStream::connect(argv[1]).await();
  if (conn.is_err()) return 3;
  Limited prefix(std::move(conn).unwrap(), 128);
  auto    data = xpp::io::read_all(prefix).await();
  if (data.is_err()) return 4;
  std::printf("%zu bytes, %zu remaining\n", data->len(), prefix.remaining());
  return 0;
}
```

## Example — `co_await` (C++20)

Keep `address` alive until the coroutine completes or is dropped.
`read_prefix` forwards the collection result, including any read or allocation
error. Check `is_err()` before accessing the returned vector.

```cpp
xpp::Promise<Data> read_prefix(const char *address) {
  auto conn = co_await xpp::net::TcpStream::connect(address);
  if (conn.is_err()) co_return xpp::err(conn.unwrap_err());
  Limited prefix(std::move(conn).unwrap(), 128);
  co_return co_await xpp::io::read_all(prefix);
}
```

## How it works

```text
Take<R> → shared reader, remaining byte count and active read

read(dst, len)
    ├── len == 0 or remaining == 0  → Ok(0) without an inner read
    └── inner.read(dst, min(len, remaining))
            ├── Ok(n)   → subtract n from remaining and return Ok(n)
            └── Err(e)  → return Err(e) with remaining unchanged
```

`read_all` continues after short positive reads and stops at the first
`Ok(0)`. Early inner EOF can leave `remaining() > 0`. A later nonempty
`read()` can still ask the inner reader for more. On failure `read_all`
returns `Err` even after collecting some bytes. Those earlier reads still
count toward the limit. Native [I/O errors](error.md) retain their codes.
A legacy reader's negative signed count maps to `ErrorKind::Other`.

A direct read retains the reader and shared counter across moves and
destruction of `Take`. Keep the destination alive and writable until
completion or until you drop the promise. Helpers such as `read_all(limit)`
also borrow the wrapper, so keep it alive and unmoved for the whole transfer.

Polling a second nonempty read while one is pending throws `std::logic_error`.
The same exception signals an inner count larger than the capped request.
Completion, cancellation or dropping the pending promise releases the slot.
Cancelling a pending read preserves the unused limit. Cancelling a helper
leaves earlier successful reads consumed.

The limit controls the bytes returned through this wrapper. A
[`BufReader`](buf_reader.md) inside `Take` can prefetch beyond the boundary.
Placing `Take` inside `BufReader` caps each refill at the remaining limit.
In that order, `remaining()` decreases with each refill and can reach zero
while the buffer still holds unread bytes.

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `Take(R reader, size_t limit)` | | Move the reader into the wrapper and set the byte limit. |
| `read(void *dst, size_t len)` | `Promise<io::Result<size_t>>` | Read up to the smaller of `len` and `remaining()`. A null destination with a positive effective length gives `InvalidInput`. |
| `remaining() const` | `size_t` | Unused portion of the limit, independent of inner EOF. |

A moved-from wrapper reports zero remaining bytes and returns `BadDescriptor`
(`EBADF`) from `read()`. `Take` has no `inner()`, `close()` or release method.
Reaching the limit leaves the inner reader open. With `Take<TcpStream>`,
destroying the last owner of the shared state closes the connection.

## Usage Examples

### HTTP body with Content-Length — `.await()`

These functions take ownership of a connection positioned at the first body
byte. Validate `content_length` against your memory budget before collecting
the body. The examples treat any early EOF as `UnexpectedEof`, including an
empty response to a positive length. A length of zero succeeds immediately.

```cpp
Data read_body(xpp::net::TcpStream conn, size_t content_length) {
  Limited body(std::move(conn), content_length);
  auto    data = xpp::io::read_all(body).await();
  if (data.is_err()) return data;
  if (body.remaining() != 0) return xpp::err(xpp::io::Error(xpp::io::ErrorKind::UnexpectedEof));
  return data;
}
```

### HTTP body with Content-Length — `co_await` (C++20)

```cpp
xpp::Promise<Data> read_body_async(xpp::net::TcpStream conn, size_t content_length) {
  Limited body(std::move(conn), content_length);
  auto    data = co_await xpp::io::read_all(body);
  if (data.is_err()) co_return data;
  if (body.remaining() != 0) co_return xpp::err(xpp::io::Error(xpp::io::ErrorKind::UnexpectedEof));
  co_return data;
}
```

### Protocol frame boundary — `.await()`

Read a four-byte big-endian length with `read_exact`, then reuse the body
check above. This example caps the frame at 1 MiB. EOF before the prefix
gives `EndOfStream` and a partial prefix gives `UnexpectedEof`. The function
consumes the connection for one frame. For successive frames on the same
connection, [borrow a single `BufReader`](buf_reader.md#length-prefixed-frames).

```cpp
#include <arpa/inet.h>

Data read_frame(xpp::net::TcpStream conn) {
  uint32_t length;
  auto     header = xpp::io::read_exact(conn, &length, sizeof(length)).await();
  if (header.is_err()) return xpp::err(header.unwrap_err());
  length = ntohl(length);
  if (length > 1024 * 1024) return xpp::err(xpp::io::Error(xpp::io::ErrorKind::InvalidInput));
  return read_body(std::move(conn), length);
}
```

### Protocol frame boundary — `co_await` (C++20)

```cpp
xpp::Promise<Data> read_frame_async(xpp::net::TcpStream conn) {
  uint32_t length;
  auto     header = co_await xpp::io::read_exact(conn, &length, sizeof(length));
  if (header.is_err()) co_return xpp::err(header.unwrap_err());
  length = ntohl(length);
  if (length > 1024 * 1024) co_return xpp::err(xpp::io::Error(xpp::io::ErrorKind::InvalidInput));
  co_return co_await read_body_async(std::move(conn), length);
}
```

### Read limit hits zero — `.await()`

The ten-byte destination leaves room for another nonempty read after the
first five bytes. That read gives `Ok(0)` even if the peer has more data.
Check `remaining()` to distinguish this case from early EOF.

```cpp
xpp::io::Result<size_t> read_five(xpp::net::TcpStream conn, char (&bytes)[10]) {
  Limited limit(std::move(conn), 5);
  size_t  done = 0;
  for (;;) {
    auto n = limit.read(bytes + done, sizeof(bytes) - done).await();
    if (n.is_err()) return xpp::err(n.unwrap_err());
    if (*n == 0) break;
    done += *n;
  }
  if (limit.remaining() != 0) return xpp::err(xpp::io::Error(xpp::io::ErrorKind::UnexpectedEof));
  return xpp::ok(done);
}
```

### Read limit hits zero — `co_await` (C++20)

The caller keeps `bytes` writable throughout the coroutine.

```cpp
xpp::Promise<xpp::io::Result<size_t>> read_five_async(xpp::net::TcpStream conn, char (&bytes)[10]) {
  Limited limit(std::move(conn), 5);
  size_t  done = 0;
  for (;;) {
    auto n = co_await limit.read(bytes + done, sizeof(bytes) - done);
    if (n.is_err()) co_return xpp::err(n.unwrap_err());
    if (*n == 0) break;
    done += *n;
  }
  if (limit.remaining() != 0) co_return xpp::err(xpp::io::Error(xpp::io::ErrorKind::UnexpectedEof));
  co_return xpp::ok(done);
}
```
