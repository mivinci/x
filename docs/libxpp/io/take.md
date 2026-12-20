# Take

## Introduction

`xpp::io::Take<R>` wraps any `AsyncReader` with a byte limit. Once the limit is reached, `read()` returns `0` (EOF) regardless of whether the inner reader has more data, without calling the inner reader. Essential for HTTP `Content-Length` parsing and protocol frame boundaries.

Satisfies the `AsyncReader` concept — composable with `io::read_all`, `io::copy`, and `BufReader`. Takes ownership via move semantics. Each `read()` caps the requested length to the remaining limit and subtracts only a positive returned count. A short or zero read can leave `remaining() > 0`; it does not force an EOF. A negative inner count is returned unchanged and does not reduce the limit. The destination buffer is borrowed and must remain writable and alive until completion. Each direct `read()` retains the reader and its shared byte count across moves and destruction of `Take`. Once a read is pending, polling another nonempty read throws `std::logic_error`. Completion or cancellation releases the slot. A helper such as `read_all(reader)` borrows the wrapper for the entire transfer.

Take is poll-driven in C++11 and C++20. Use `.await()` from the top-level stack or an independent `xpp::fiber`, or return/chain the promise from an ordinary `spawn` task or `.then()` callback; synchronous `.await()` inside those contexts or a C++20 coroutine throws `xpp::BlockingAwaitError`.

## Example — `.await()`

The first two examples expect a local peer on port 9090 that sends at least 128 bytes or closes its write side. The later fragments take an already connected `conn`.

```cpp
#include <xpp/io/take.h>
#include <xpp/net/tcp.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

auto conn = std::move(xpp::net::TcpStream::connect("127.0.0.1:9090").await()).unwrap();
xpp::io::Take<xpp::net::TcpStream> body(std::move(conn), 128);

auto data = xpp::io::read_all(body).await();  // stops at 128 bytes or inner EOF
```

## Example — `co_await` (C++20)

```cpp
auto conn = std::move(co_await xpp::net::TcpStream::connect("127.0.0.1:9090")).unwrap();
xpp::io::Take<xpp::net::TcpStream> body(std::move(conn), 128);
auto data = co_await xpp::io::read_all(body);
```

## How it works

```text
Take<R> → shared { reader, remaining, active read }

read(buf, len):
  len == 0 or remaining == 0? → return 0 without touching inner
  otherwise → cap len to remaining, forward to inner
  inner returns n → if n > 0, remaining -= n; return n unchanged
```

The remaining-byte counter records only successful positive reads. A short inner read returns before the limit is exhausted; `read_all` will continue until the inner reader returns `0` or the limit reaches zero.

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `Take(R reader, size_t limit)` | | Take ownership and set byte limit |
| `read(buf, len)` | `Promise<ssize_t>` | Read up to `len` bytes, capped by remaining limit |
| `remaining()` | `size_t` | Bytes remaining before EOF |

## Usage Examples

### HTTP body with Content-Length — `.await()`

```cpp
xpp::io::Take<xpp::net::TcpStream> body(std::move(conn), content_length);
auto data = xpp::io::read_all(body).await();
// data.size() <= content_length; a short inner read does not force EOF
```

### HTTP body with Content-Length — `co_await` (C++20)

```cpp
xpp::Promise<void> read_body(xpp::net::TcpStream conn, size_t content_length) {
    xpp::io::Take<xpp::net::TcpStream> body(std::move(conn), content_length);
    auto data = co_await xpp::io::read_all(body);
}
```

### Protocol frame boundary — `.await()`

```cpp
char header[4];
size_t done = 0;
while (done < sizeof(header)) {
    ssize_t n = conn.read(header + done, sizeof(header) - done).await();
    if (n <= 0) break;
    done += static_cast<size_t>(n);
}
if (done == sizeof(header)) {
    uint32_t network_len;
    std::memcpy(&network_len, header, sizeof(network_len));
    uint32_t body_len = ntohl(network_len);
    xpp::io::Take<xpp::net::TcpStream> body(std::move(conn), body_len);
    auto data = xpp::io::read_all(body).await();
}
```

### Protocol frame boundary — `co_await` (C++20)

```cpp
xpp::Promise<void> read_frame(xpp::net::TcpStream conn) {
    char header[4];
    size_t done = 0;
    while (done < sizeof(header)) {
        ssize_t n = co_await conn.read(header + done, sizeof(header) - done);
        if (n <= 0) co_return;
        done += static_cast<size_t>(n);
    }
    uint32_t network_len;
    std::memcpy(&network_len, header, sizeof(network_len));
    uint32_t body_len = ntohl(network_len);
    xpp::io::Take<xpp::net::TcpStream> body(std::move(conn), body_len);
    auto data = co_await xpp::io::read_all(body);
}
```

### Read limit hits zero — `.await()`

```cpp
xpp::io::Take<xpp::net::TcpStream> limit(std::move(conn), 5);
char buf[10];
ssize_t n1 = limit.read(buf, 5).await();
// If n1 == 5, remaining() == 0 and the next read returns EOF (0).
ssize_t n2 = limit.read(buf, 10).await();
// EOF also occurs if the inner reader ends early
```

### Read limit hits zero — `co_await` (C++20)

```cpp
xpp::io::Take<xpp::net::TcpStream> limit(std::move(conn), 5);
char buf[10];
ssize_t n1 = co_await limit.read(buf, 5);  // may be short
ssize_t n2 = co_await limit.read(buf, 10); // returns EOF if n1 reached the limit
```
