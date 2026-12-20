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

Here `conn` is a connected `TcpStream`. The frame examples use a four-byte length in network byte order. Include `<arpa/inet.h>`, `<cstring>`, `<stdexcept>` and `<vector>`.

### Byte-at-a-time parsing — `.await()`

```cpp
xpp::io::BufReader<xpp::net::TcpStream> buf(std::move(conn));

// Read 4-byte header. A read may return fewer bytes than requested.
char header[4];
size_t done = 0;
while (done < sizeof(header)) {
    ssize_t n = buf.read(header + done, sizeof(header) - done).await();
    if (n <= 0) throw std::runtime_error("incomplete header");
    done += static_cast<size_t>(n);
}
uint32_t network_len;
std::memcpy(&network_len, header, sizeof(network_len));
uint32_t len = ntohl(network_len);

// Read the payload (a large read may bypass the buffer).
std::vector<char> payload(len);
done = 0;
while (done < len) {
    ssize_t n = buf.read(payload.data() + done, len - done).await();
    if (n <= 0) throw std::runtime_error("incomplete payload");
    done += static_cast<size_t>(n);
}
```

### Byte-at-a-time parsing — `co_await` (C++20)

```cpp
xpp::Promise<void> parse_frame(xpp::net::TcpStream conn) {
    xpp::io::BufReader<xpp::net::TcpStream> buf(std::move(conn));
    char header[4];
    size_t done = 0;
    while (done < sizeof(header)) {
        ssize_t n = co_await buf.read(header + done, sizeof(header) - done);
        if (n <= 0) co_return;
        done += static_cast<size_t>(n);
    }
    uint32_t network_len;
    std::memcpy(&network_len, header, sizeof(network_len));
    uint32_t len = ntohl(network_len);
    std::vector<char> payload(len);
    done = 0;
    while (done < len) {
        ssize_t n = co_await buf.read(payload.data() + done, len - done);
        if (n <= 0) co_return;
        done += static_cast<size_t>(n);
    }
}
```

### Compose with io::read_all — `.await()`

These examples read a space-delimited method followed by data that ends at EOF. The peer must close its write side after sending the data.

```cpp
xpp::io::BufReader<xpp::net::TcpStream> buf(std::move(conn));
std::string method;
char c;
while (true) {
    ssize_t n = buf.read(&c, 1).await();
    if (n <= 0 || c == ' ') break;
    method += c;
}
auto body = xpp::io::read_all(buf).await();
```

### Compose with io::read_all — `co_await` (C++20)

```cpp
xpp::Promise<void> read_request(xpp::net::TcpStream conn) {
    xpp::io::BufReader<xpp::net::TcpStream> buf(std::move(conn));
    std::string method; char c;
    while (true) {
        ssize_t n = co_await buf.read(&c, 1);
        if (n <= 0 || c == ' ') break;
        method += c;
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
