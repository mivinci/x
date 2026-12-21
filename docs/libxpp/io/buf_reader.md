# BufReader

## Introduction

`xpp::io::BufReader<R>` owns an `AsyncReader` and an 8 KiB buffer. A single TCP
read can supply many one-byte reads while parsing a header. The move-only
wrapper is itself an `AsyncReader` for [`read_all`, `read_exact` and `copy`](utils.md)
or another `BufReader`.

`read()` returns `Promise<io::Result<size_t>>`. Check for `Err` before using
the count. A short read can succeed. For a nonempty request, `Ok(0)` means
EOF. A zero-length request also gives `Ok(0)` and skips the inner read.

Use `.await()` at a synchronous entry point or in an independent `xpp::fiber`.
Return or chain the promise in an ordinary `spawn` task or `.then()` callback.
Use `co_await` in a C++20 coroutine. Blocking in those tasks, callbacks or
coroutines with `.await()` throws `xpp::BlockingAwaitError`.

## Example — `.await()`

Pass a TCP address such as `127.0.0.1:9090` as the first argument. The peer
sends `OK`. The second read can use a byte from the first refill, or it can
wait for the next byte. The later examples reuse these headers and aliases
on the stream's owning event loop.

```cpp
#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/event.h>
#include <xpp/io/buf_reader.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/vec.h>

using Reader = xpp::io::BufReader<xpp::net::TcpStream>;
using Bytes  = xpp::Vec<uint8_t>;

int main(int argc, char **argv) {
  if (argc != 2) return 1;
  xpp::EventLoop loop;
  if (!loop) return 2;
  xpp::WaitScope scope(loop);

  auto conn = xpp::net::TcpStream::connect(argv[1]).await();
  if (conn.is_err()) return 3;
  Reader reader(std::move(conn).unwrap());

  char reply[2];
  for (char &byte : reply) {
    auto n = reader.read(&byte, 1).await();
    if (n.is_err()) return 4;
    if (*n == 0) return 5;
  }
  return reply[0] == 'O' && reply[1] == 'K' ? 0 : 6;
}
```

## Example — `co_await` (C++20)

Keep `address` alive until the coroutine completes or is dropped. An incomplete
or different reply gives `Ok(false)`. A connection or read failure preserves
the [I/O error](error.md).

```cpp
xpp::Promise<xpp::io::Result<bool>> check_reply(const char *address) {
  auto conn = co_await xpp::net::TcpStream::connect(address);
  if (conn.is_err()) co_return xpp::err(conn.unwrap_err());
  Reader reader(std::move(conn).unwrap());

  char reply[2];
  for (char &byte : reply) {
    auto n = co_await reader.read(&byte, 1);
    if (n.is_err()) co_return xpp::err(n.unwrap_err());
    if (*n == 0) co_return xpp::ok(false);
  }
  co_return xpp::ok(reply[0] == 'O' && reply[1] == 'K');
}
```

## How it works

```text
read(dst, len)
    ├── len == 0             → Ok(0)
    ├── unread bytes remain  → copy up to len bytes from [pos, end)
    ├── empty, len ≥ 8192    → inner.read(dst, len)
    └── empty, len < 8192    → read up to 8192 bytes, then copy up to len
```

A read that starts with buffered data returns after copying up to the
available byte count, even for a large destination. Once the buffer is empty,
the next read can refill or bypass it. Both paths forward inner errors.
A legacy reader's negative signed count maps to `ErrorKind::Other`.

Each direct read retains the reader and buffer across moves or destruction
of the wrapper. Keep the borrowed destination writable and alive until
completion or until you drop the promise. Helpers such as `read_all(reader)`
also borrow the wrapper, so keep it alive and unmoved for the whole transfer.

Polling a second read while one is pending throws `std::logic_error`.
The same exception signals a reader that reports more bytes than it was asked for.
Completion, cancellation or dropping the pending promise releases the slot.
Cancelling a multi-read helper leaves earlier reads consumed.

Reading directly from `inner()` skips any bytes already prefetched. Closing
the inner [TCP stream](../net/tcp.md) leaves those bytes available through
`BufReader`. A pending TCP read or the next read requiring the closed stream
returns `Err` with `raw_os_error() == EBADF`. Shutting down the owning loop
can cancel a pending TCP operation with `xpp::TaskCancelled`.

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `BufReader(R reader)` | | Move the reader into the wrapper. |
| `read(void *dst, size_t len)` | `Promise<io::Result<size_t>>` | Read up to `len` bytes. A null destination with nonzero length gives `InvalidInput`. |
| `inner()` | `R&` or `const R&` | Borrow the inner reader, for example to call `close()`. |

A moved-from wrapper returns `BadDescriptor` (`EBADF`) from `read()`. Call
`inner()` only on a wrapper that still owns its reader.

## Usage Examples

### Length-prefixed frames

Pass the same reader to successive calls so that the next frame's prefetched
bytes stay available. The four-byte big-endian prefix gives the payload
length. Both versions enforce a 1 MiB limit before allocating and use
[`read_exact`](utils.md) to handle short reads.

```cpp
#include <arpa/inet.h>

using Frame = xpp::io::Result<Bytes>;

Frame read_frame(Reader &reader) {
  uint32_t length;
  auto     header = xpp::io::read_exact(reader, &length, sizeof(length)).await();
  if (header.is_err()) return xpp::err(header.unwrap_err());
  length = ntohl(length);
  if (length > 1024 * 1024) return xpp::err(xpp::io::Error(xpp::io::ErrorKind::InvalidInput));

  Bytes payload;
  if (payload.try_resize(length, 0).is_err())
    return xpp::err(xpp::io::Error::from_xerrno(xErrno_NoMemory));
  auto body = xpp::io::read_exact(reader, payload.data(), length).await();
  if (body.is_err()) return xpp::err(body.unwrap_err());
  return xpp::ok(std::move(payload));
}
```

The C++20 version borrows `reader` until the coroutine completes or is dropped.

```cpp
xpp::Promise<Frame> read_frame_async(Reader &reader) {
  uint32_t length;
  auto     header = co_await xpp::io::read_exact(reader, &length, sizeof(length));
  if (header.is_err()) co_return xpp::err(header.unwrap_err());
  length = ntohl(length);
  if (length > 1024 * 1024) co_return xpp::err(xpp::io::Error(xpp::io::ErrorKind::InvalidInput));

  Bytes payload;
  if (payload.try_resize(length, 0).is_err())
    co_return xpp::err(xpp::io::Error::from_xerrno(xErrno_NoMemory));
  auto body = co_await xpp::io::read_exact(reader, payload.data(), length);
  if (body.is_err()) co_return xpp::err(body.unwrap_err());
  co_return xpp::ok(std::move(payload));
}
```

`EndOfStream` before the prefix means the peer closed between frames. The
same error before a nonempty payload means the frame is incomplete. EOF
partway through either field gives `UnexpectedEof`. A zero-length payload
succeeds immediately. After rejecting an oversized frame, the payload is
still unread.

### Compose with io::read_all — `.await()`

This protocol sends a method, a space and a body terminated by EOF. The peer
must close its write side. Use the buffered reader for both fields so
`read_all` includes any body bytes fetched while reading the method.
`read_all` returns `io::Result<xpp::Vec<uint8_t>>` after awaiting. A read or
allocation error returns `Err` even after partial progress. Both fields must
fit in memory.

```cpp
struct Request {
  xpp::Vec<char> method;
  Bytes          body;
};

xpp::io::Result<Request> read_request(Reader &reader) {
  Request request;
  for (;;) {
    char c;
    auto n = reader.read(&c, 1).await();
    if (n.is_err()) return xpp::err(n.unwrap_err());
    if (*n == 0) return xpp::err(xpp::io::Error(xpp::io::ErrorKind::UnexpectedEof));
    if (c == ' ') break;
    if (request.method.try_push(c).is_err())
      return xpp::err(xpp::io::Error::from_xerrno(xErrno_NoMemory));
  }
  auto body = xpp::io::read_all(reader).await();
  if (body.is_err()) return xpp::err(body.unwrap_err());
  request.body = std::move(body).unwrap();
  return xpp::ok(std::move(request));
}
```

### Compose with io::read_all — `co_await` (C++20)

```cpp
xpp::Promise<xpp::io::Result<Request>> read_request_async(Reader &reader) {
  Request request;
  for (;;) {
    char c;
    auto n = co_await reader.read(&c, 1);
    if (n.is_err()) co_return xpp::err(n.unwrap_err());
    if (*n == 0) co_return xpp::err(xpp::io::Error(xpp::io::ErrorKind::UnexpectedEof));
    if (c == ' ') break;
    if (request.method.try_push(c).is_err())
      co_return xpp::err(xpp::io::Error::from_xerrno(xErrno_NoMemory));
  }
  auto body = co_await xpp::io::read_all(reader);
  if (body.is_err()) co_return xpp::err(body.unwrap_err());
  request.body = std::move(body).unwrap();
  co_return xpp::ok(std::move(request));
}
```

### Large bypass

A 64 KiB request bypasses an empty buffer. Keep only the returned prefix
after a short read. An empty vector signals EOF.

```cpp
xpp::io::Result<Bytes> download_chunk(Reader &reader) {
  Bytes data;
  if (data.try_resize(65536, 0).is_err())
    return xpp::err(xpp::io::Error::from_xerrno(xErrno_NoMemory));
  auto n = reader.read(data.data(), data.len()).await();
  if (n.is_err()) return xpp::err(n.unwrap_err());
  data.truncate(*n);
  return xpp::ok(std::move(data));
}
```

In C++20 the coroutine owns the destination across suspension.

```cpp
xpp::Promise<xpp::io::Result<Bytes>> download_chunk_async(Reader &reader) {
  Bytes data;
  if (data.try_resize(65536, 0).is_err())
    co_return xpp::err(xpp::io::Error::from_xerrno(xErrno_NoMemory));
  auto n = co_await reader.read(data.data(), data.len());
  if (n.is_err()) co_return xpp::err(n.unwrap_err());
  data.truncate(*n);
  co_return xpp::ok(std::move(data));
}
```
