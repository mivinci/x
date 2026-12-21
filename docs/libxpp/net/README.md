# Net

## Introduction

`xpp::net` provides Promise-based async TCP, UDP, DNS, URL parsing, and TLS configuration — wrapping libx's C APIs into C++ types.

## Address input

The IPv4, IPv6, IP and socket address parsers accept `xpp::String`, `Span<const char>`, C strings and `std::string`. Length-delimited inputs are checked in full, including embedded NUL bytes. Socket ports use decimal digits in the range 0 through 65535. Enclose an IPv6 literal in brackets when including a port.

```cpp
#include <xpp/net/addr.h>
#include <xpp/string.h>

int main() {
    auto text = xpp::String::from_utf8("[::1]:8080").unwrap();
    auto address = xpp::net::SocketAddr::parse(text);
    return address.is_ok() && address.unwrap().port() == 8080 ? 0 : 1;
}
```

## Loopback echo in C++11

Register the accept before driving the connection. This example uses the port assigned by the OS and keeps both streams alive through the echo.

```cpp
#include <cassert>
#include <utility>
#include <xpp/net/tcp.h>

int main() {
    using xpp::net::TcpListener;
    using xpp::net::TcpStream;
    xpp::EventLoop loop;
    if (!loop) return 1;
    xpp::WaitScope scope(loop);

    auto bound = TcpListener::bind("127.0.0.1:0").await();
    if (bound.is_err()) return 2;
    auto listener = std::move(bound).unwrap();
    auto incoming = listener.accept();
    auto connected = TcpStream::connect(listener.local_addr().unwrap()).await();
    if (connected.is_err()) return 3;
    auto client = std::move(connected).unwrap();
    auto server = incoming.await().first;

    char byte = 0;
    if (client.write("x", 1).await() != 1) return 4;
    if (server.read(&byte, 1).await() != 1) return 5;
    if (server.write(&byte, 1).await() != 1) return 6;
    char reply = 0;
    if (client.read(&reply, 1).await() != 1) return 7;
    assert(reply == 'x');
}
```

Use [exact transfers](../io/utils.md#exact-transfers) for a fixed-size frame. A single `read` or `write` can complete with a short count.

## Scheduling and ownership

Each connection, listener and readiness registration belongs to one loop. A synchronous caller drives that loop with `.await()` inside a `WaitScope`. A task returns a promise or uses `co_await` in C++20. The [runtime](../promise/executor.md) can run independent loops on multiple threads.

| Operation | How it progresses |
| --- | --- |
| TCP and UDP reads and writes | Try the nonblocking operation. On `EAGAIN`, wait through `AsyncFd` and retry on the owner loop. |
| TCP connect | `xTcpConnectManaged` owns the request through resolution, connection and the optional TLS handshake. |
| TCP accept | One waiting promise receives the next connection. Destroying the listener cancels that wait. |
| DNS | `LookupHostAdapter` submits a managed DNS request. Completion or cancellation releases the request. |
| TLS | Supply a `TlsContext` to `connect()`. The connector and transport retain the underlying TLS context. |

## Modules

- [TCP](tcp.md) — `TcpStream` and `TcpListener`: Promise-based async TCP.
- [UDP](udp.md) — `UdpSocket`: async UDP from scratch (libx has no UDP API).
- [DNS](dns.md) — `lookup_host()`: async hostname resolution.
- [URL](url.md) — `Url`: RAII wrapper around `xUrl` with structured errors.
- [TLS](tls.md) — `TlsConfig` and `TlsContext`: RAII TLS configuration.

`bind` methods return `Promise<io::Result<T>>` — see [I/O Error](../io/error.md) for the error type.

## Comparison with tokio::net

| Aspect | xpp::net | tokio::net |
| -------- | ---------- | ------------ |
| Async model | Poll-based Promise + `.await()` | `async fn` + `.await` |
| TCP connect | `Promise<io::Result<TcpStream>>` | `Future<Result<TcpStream>>` |
| Readiness | `AsyncFd` (edge-triggered) | `mio` (edge-triggered) |
| Fast path | `::read` + EAGAIN → readiness | `read` + EAGAIN → readiness |
| TLS | `Option<const TlsContext&>` to `connect()` | `TlsConnector::connect()` |
| DNS | `lookup_host()` → `Promise<Vec<SocketAddr>>` | `lookup_host()` → `Future<impl Iterator>` |
| UDP | `recv_from` → `Promise<pair<ssize_t, SocketAddr>>` | `recv_from` → `Future<Result<(usize, SocketAddr)>>` |
| Bind | Async (`Promise<io::Result<T>>`, DNS for hostnames) | Async (`ToSocketAddrs` may resolve) |
| Error type | `io::Error` (4 bytes, niche-optimized) | `std::io::Error` (heap-allocated) |
| Threading | One owner thread per loop | Multi-threaded runtime |
