# BufWriter

## Introduction

`xpp::io::BufWriter<W>` wraps any `AsyncWriter` with an internal 8KB buffer. Small writes fill the buffer; when it would overflow, pending data is flushed to the inner writer first. Large writes (≥ 8KB) flush pending data and write directly to the inner writer. Reduces per-call syscall overhead for message-building over TCP.

Satisfies the `AsyncWriter` concept — composable with `io::copy`. Takes ownership of the inner writer via move semantics. Works with `.await()` from top-level code or an independent `xpp::fiber`, `.then()` chains, ordinary `spawn` tasks that return the promise, and `co_await` in C++20. Synchronous `.await()` inside a `spawn` task, `.then()` callback, or coroutine throws `xpp::BlockingAwaitError`.

**Call and await `flush()` before dropping the writer.** Destruction discards any bytes still in the buffer.

Only one buffered write or flush may be pending at a time; polling a second buffered operation while the first is pending throws `std::logic_error`. Cancelling or dropping a pending operation releases the slot while retaining any unsent buffered suffix in the live `BufWriter`. A write that fits in the buffer copies all `len` bytes and resolves with `len`; a large write that bypasses the buffer resolves with the inner writer's count, which may be smaller than requested. The source buffer is borrowed and must remain readable and unchanged until the returned promise completes or is destroyed; reissue only the unsent suffix.

## Example — `.await()`

The first two examples connect to a local peer listening on port 9090. The peer reads the response until EOF.

```cpp
#include <xpp/io/buf_writer.h>
#include <xpp/net/tcp.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

auto conn = std::move(xpp::net::TcpStream::connect("127.0.0.1:9090").await()).unwrap();
xpp::io::BufWriter<xpp::net::TcpStream> buf(std::move(conn));

// Small writes accumulate — no syscalls yet
buf.write("HTTP/1.0 200 OK\r\n", 17).await();
buf.write("Content-Length: 5\r\n\r\n", 21).await();
buf.write("hello", 5).await();

// Must flush before dropping!
buf.flush().await();
```

## Example — `co_await` (C++20)

```cpp
auto conn = std::move(co_await xpp::net::TcpStream::connect("127.0.0.1:9090")).unwrap();
xpp::io::BufWriter<xpp::net::TcpStream> buf(std::move(conn));

co_await buf.write("HTTP/1.0 200 OK\r\n", 17);
co_await buf.write("Content-Length: 5\r\n\r\n", 21);
co_await buf.write("hello", 5);
co_await buf.flush();
```

## How it works

```text
write(buf, len)
    │
    ├── len ≥ 8KB? → flush pending + inner.write(buf, len)
    │
    ├── len > remaining capacity? → flush pending first, then buffer
    │
    └── memcpy to m_buf, advance end

flush()
    └── pos < end? → inner.write(m_buf + pos, end - pos)
                       → on success pos += n; on failure/cancel retain [pos, end)

~BufWriter()
    └── discard any bytes still in the buffer
```

Small writes accumulate in the internal buffer with no I/O. When the buffer would overflow, pending data is automatically flushed first, then the new data is buffered. Large writes (≥ 8KB) flush any pending data, then write directly to the inner writer — avoiding double-buffering. A zero-length `write()` returns `0` without flushing; use `flush()` for that.

`flush()` retries short writes until all buffered bytes are sent and then clears the buffer. If an inner write fails (`<= 0`) or the flush promise is cancelled while the `BufWriter` stays alive, only the unwritten suffix remains buffered: the next flush retries from the first unsent byte and does not duplicate bytes already sent. A zero or negative inner write throws `std::runtime_error`. Flushing again after success is a no-op. Closing the inner writer without flushing discards any buffered bytes.

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `BufWriter(W writer)` | | Take ownership of `writer`. Move-only |
| `write(buf, len)` | `Promise<ssize_t>` | Buffered write. May trigger auto-flush |
| `flush()` | `Promise<void>` | Send all buffered data to inner writer |
| `inner()` | `W&` | Access the inner writer (e.g., for `close()`) |

## Usage Examples

### Build HTTP response — `.await()`

```cpp
xpp::io::BufWriter<xpp::net::TcpStream> buf(std::move(conn));

buf.write("HTTP/1.0 200 OK\r\n", 17).await();
buf.write("Content-Type: text/plain\r\n", 26).await();
buf.write("Content-Length: 5\r\n", 19).await();
buf.write("\r\n", 2).await();
buf.write("hello", 5).await();
buf.flush().await();  // Must flush — bytes still in buffer
```

### Build HTTP response — `co_await` (C++20)

```cpp
xpp::Promise<void> respond(xpp::net::TcpStream conn) {
    xpp::io::BufWriter<xpp::net::TcpStream> buf(std::move(conn));
    co_await buf.write("HTTP/1.0 200 OK\r\n", 17);
    co_await buf.write("Content-Type: text/plain\r\n", 26);
    co_await buf.write("Content-Length: 5\r\n", 19);
    co_await buf.write("\r\n", 2);
    co_await buf.write("hello", 5);
    co_await buf.flush();
}
```

### Large bypass — `.await()`

Here `data` points to `len` bytes. A direct write can be short. Advance by the accepted count and flush the final buffered suffix.

```cpp
xpp::io::BufWriter<xpp::net::TcpStream> buf(std::move(conn));

// Small header — buffered
buf.write("data: ", 6).await();

// Large writes bypass the buffer. A smaller suffix can be buffered.
size_t sent = 0;
while (sent < len) {
    ssize_t n = buf.write(data + sent, len - sent).await();
    if (n <= 0) throw std::runtime_error("write failed");
    sent += static_cast<size_t>(n);
}
buf.flush().await();
```

### Large bypass — `co_await` (C++20)

```cpp
xpp::Promise<void> upload(xpp::net::TcpStream conn, const char *data, size_t len) {
    xpp::io::BufWriter<xpp::net::TcpStream> buf(std::move(conn));
    co_await buf.write("data: ", 6);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = co_await buf.write(data + sent, len - sent);
        if (n <= 0) throw std::runtime_error("write failed");
        sent += static_cast<size_t>(n);
    }
    co_await buf.flush();
}
```

### Close after flush

```cpp
// .await()
buf.flush().await();
buf.inner().close();  // close the underlying TcpStream

// co_await (C++20)
co_await buf.flush();
buf.inner().close();
```
