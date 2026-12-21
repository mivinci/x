# BufReader

## Introduction

`xpp::io::BufReader<R>` wraps any `AsyncReader` with an internal 8KB buffer. Small reads copy from the buffer with no additional I/O; a read of 8KB or more bypasses the buffer only when the buffer is empty. Reduces per-call Promise overhead for byte-at-a-time parsing over TCP.

Satisfies the `AsyncReader` concept — composable with `io::read_all`, `io::copy`, or nested in another `BufReader`. Takes ownership of the inner reader via move semantics. Works with `.await()` from top-level code or an independent `xpp::fiber`, `.then()` chains, ordinary `spawn` tasks that return the promise, and `co_await` in C++20. Synchronous `.await()` inside a `spawn` task, `.then()` callback, or coroutine throws `xpp::BlockingAwaitError`.

Each pending operation retains the reader and its 8KB buffer. Only one buffered read may be pending at a time; polling a second buffered read while the first is pending throws `std::logic_error`. Cancelling or dropping a pending read releases the slot. The destination buffer is borrowed and must remain writable and alive until the read completes or is destroyed.

## Example — `.await()`

The TCP examples assume a local peer on port 9090. For the first two examples, have the peer send at least two bytes on connection.

```cpp
#include <xpp/io/buf_reader.h>
#include <xpp/net/tcp.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

auto conn = std::move(xpp::net::TcpStream::connect("127.0.0.1:9090").await()).unwrap();
xpp::io::BufReader<xpp::net::TcpStream> buf(std::move(conn));

// A refill can supply multiple small reads.
char c;
buf.read(&c, 1).await();  // fills buffer from TCP
buf.read(&c, 1).await();  // uses a buffered byte if available
```

## Example — `co_await` (C++20)

```cpp
auto conn = std::move(co_await xpp::net::TcpStream::connect("127.0.0.1:9090")).unwrap();
xpp::io::BufReader<xpp::net::TcpStream> buf(std::move(conn));

char c;
co_await buf.read(&c, 1);  // fills buffer from TCP
co_await buf.read(&c, 1);  // uses a buffered byte if available
```

## How it works

```text
read(buf, len)
    │
    ├── buffer has data? → copy only up to available bytes, advance pos
    │
    ├── buffer empty and len ≥ 8KB? → inner.read(buf, len)
    │
    └── buffer empty and len < 8KB? → refill m_buf, copy min(len, available)

Internal state:
  data[8KB]     internal Buffer
  pos / end     unread range [pos, end)
```

The first small `read()` fills the buffer from the inner reader and copies up to the requested count. Subsequent small reads drain it with no additional I/O. When the buffer is exhausted, it refills from the inner reader.

If buffered data is already available, even a read of 8KB or more is served from the buffer in that call. When the buffer is empty, a read of 8KB or more goes directly to the inner reader without refilling the buffer, avoiding a double-copy for bulk transfers.

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `BufReader(R reader)` | | Take ownership of `reader`. Move-only |
| `read(buf, len)` | `Promise<ssize_t>` | Read up to `len` bytes. Resolves to bytes read (0 = EOF, negative = error) |
| `inner()` | `R&` | Access the inner reader (e.g., for `close()`) |

## Usage Examples

### Length-prefixed frames

These functions read one frame from a buffered TCP connection. Pass the same reader to the next call so any bytes already buffered remain available. The prefix is a four-byte big-endian length. Both versions check the 1 MiB limit before allocating the payload and use [`read_exact`](utils.md) for short reads.

```cpp
#include <arpa/inet.h>
#include <cstdint>
#include <utility>

#include <xpp/io/buf_reader.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/vec.h>

using Reader = xpp::io::BufReader<xpp::net::TcpStream>;
using Frame = xpp::io::Result<xpp::Vec<uint8_t>>;

Frame read_frame(Reader &reader) {
    uint32_t length;
    auto header = xpp::io::read_exact(reader, &length, sizeof(length)).await();
    if (header.is_err()) return xpp::err(header.unwrap_err());
    length = ntohl(length);
    if (length > 1024 * 1024)
        return xpp::err(xpp::io::Error(xpp::io::ErrorKind::InvalidInput));

    xpp::Vec<uint8_t> payload;
    if (payload.try_resize(length, 0).is_err())
        return xpp::err(xpp::io::Error::from_xerrno(xErrno_NoMemory));
    auto body = xpp::io::read_exact(reader, payload.data(), length).await();
    if (body.is_err()) return xpp::err(body.unwrap_err());
    return xpp::ok(std::move(payload));
}
```

At a synchronous entry point call `read_frame(reader)`. In a C++20 task use `co_await read_frame_async(reader)` with the same types and headers.

```cpp
xpp::Promise<Frame> read_frame_async(Reader &reader) {
    uint32_t length;
    auto header = co_await xpp::io::read_exact(reader, &length, sizeof(length));
    if (header.is_err()) co_return Frame(xpp::err, header.unwrap_err());
    length = ntohl(length);
    if (length > 1024 * 1024)
        co_return Frame(xpp::err, xpp::io::Error(xpp::io::ErrorKind::InvalidInput));

    xpp::Vec<uint8_t> payload;
    if (payload.try_resize(length, 0).is_err())
        co_return Frame(xpp::err, xpp::io::Error::from_xerrno(xErrno_NoMemory));
    auto body = co_await xpp::io::read_exact(reader, payload.data(), length);
    if (body.is_err()) co_return Frame(xpp::err, body.unwrap_err());
    co_return Frame(xpp::ok, std::move(payload));
}
```

An `EndOfStream` while reading the prefix means the peer closed between frames. The same error while reading a nonempty payload means the frame is incomplete. A partial prefix or partial payload returns `UnexpectedEof`.

### Compose with io::read_all — `.await()`

Here `conn` is a connected `TcpStream`. These examples read a space-delimited method followed by data that ends at EOF. The peer must close its write side after sending the data.

```cpp
xpp::io::BufReader<xpp::net::TcpStream> buf(std::move(conn));
xpp::Vec<char> method;
char c;
while (true) {
    ssize_t n = buf.read(&c, 1).await();
    if (n <= 0 || c == ' ') break;
    method.push(c);
}
auto body = xpp::io::read_all(buf).await();
```

### Compose with io::read_all — `co_await` (C++20)

```cpp
xpp::Promise<void> read_request(xpp::net::TcpStream conn) {
    xpp::io::BufReader<xpp::net::TcpStream> buf(std::move(conn));
    xpp::Vec<char> method;
    char c;
    while (true) {
        ssize_t n = co_await buf.read(&c, 1);
        if (n <= 0 || c == ' ') break;
        method.push(c);
    }
    auto body = co_await xpp::io::read_all(buf);
}
```

### Large bypass

Reads of 8KB or more go directly to the inner reader when the buffer is empty. No double-buffering:

```cpp
// .await()
xpp::io::BufReader<xpp::net::TcpStream> buf(std::move(conn));
char data[65536];  // 64KB — larger than buffer
buf.read(data, sizeof(data)).await();  // direct read if buffer is empty

// co_await (C++20)
xpp::Promise<void> download_chunk(xpp::net::TcpStream conn) {
    xpp::io::BufReader<xpp::net::TcpStream> buf(std::move(conn));
    char data[65536];
    co_await buf.read(data, sizeof(data));
}
```
