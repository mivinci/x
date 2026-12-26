# Net

## Introduction

`xpp::net` provides asynchronous TCP, UDP and DNS, plus URL parsing and TLS configuration. Each asynchronous operation returns `Promise<io::Result<T>>`. Check `is_err()` after awaiting, then use `unwrap_err()` to inspect the [I/O error](../io/error.md) or `unwrap()` to access a successful value.

Transfers return `size_t` byte counts. A nonempty TCP read that reaches EOF succeeds with zero bytes. A UDP datagram can also carry zero bytes. A null buffer with a nonzero length yields `ErrorKind::InvalidInput` on an open, available socket. Readiness waits yield `io::Result<void>`. The synchronous `try_*` methods use POSIX counts and `errno`.

## Results and cancellation

The xpp headers default to `XPP_HAS_EXCEPTIONS=0` even when the application uses exceptions. To handle cancellation, call [`.into_result()`](../promise/error.md#handle-a-runtime-failure) before awaiting. For a named promise, use `std::move(pending).into_result().await()`. For `Promise<io::Result<T>>`, the outer result reports runtime failures such as `xpp::AsyncError::Cancelled`. The inner `io::Result<T>` carries the value or I/O error.

Calling `.await()` directly on a cancelled promise is fatal by default. With [xpp exceptions enabled](../promise/error.md#choose-an-exception-mode), it throws `xpp::TaskCancelled`. Contract errors such as polling two pending reads on the same socket are fatal by default and raise `std::logic_error` with exceptions enabled, even with `.into_result()`.

## Address input

The IP and socket address parsers accept a borrowed [`xpp::Str`](../string.md#views), an owned `xpp::String`, an `xpp::Span<const char>` or a NUL-terminated `const char *`. The first three forms check the full input and reject embedded NUL bytes. Exclude the terminator from a span. Socket ports use decimal digits in the range 0 through 65535. Enclose an IPv6 literal in brackets when including a port.

`to_string()` returns an owned `xpp::String`. Use `as_bytes()` and `len()` for length-based output, or `xpp::CString::from_string()` when a C API requires a terminator.

```cpp
#include <xpp/net/addr.h>
#include <xpp/string.h>

int main() {
    auto text = xpp::Str::from_utf8("[::1]:8080").unwrap();
    auto address = xpp::net::SocketAddr::parse(text);
    if (address.is_err()) return 1;
    auto formatted = address.unwrap().to_string();
    return formatted.as_str() == text ? 0 : 2;
}
```

## Loopback echo in C++11

Register the accept before driving the connection. This example uses the port assigned by the OS and keeps both streams alive through the echo.

```cpp
#include <utility>

#include <xpp/net/tcp.h>
#include <xpp/panic.h>

int main() {
    using xpp::net::TcpListener;
    using xpp::net::TcpStream;
    xpp::EventLoop loop;
    if (!loop) return 1;
    xpp::WaitScope scope(loop);

    auto bound = TcpListener::bind("127.0.0.1:0").await();
    if (bound.is_err()) return 2;
    auto listener = std::move(bound).unwrap();
    auto address = listener.local_addr();
    if (!address) return 3;
    auto incoming = listener.accept();
    auto connected = TcpStream::connect(address.unwrap()).await();
    if (connected.is_err()) return 4;
    auto client = std::move(connected).unwrap();
    auto accepted = incoming.await();
    if (accepted.is_err()) return 5;
    auto server = std::move(accepted).unwrap().first;

    char byte = 0;
    auto sent = client.write("x", 1).await();
    if (sent.is_err() || sent.unwrap() != 1) return 6;
    auto received = server.read(&byte, 1).await();
    if (received.is_err() || received.unwrap() != 1) return 7;
    auto echoed = server.write(&byte, 1).await();
    if (echoed.is_err() || echoed.unwrap() != 1) return 8;
    char reply = 0;
    auto read = client.read(&reply, 1).await();
    if (read.is_err() || read.unwrap() != 1) return 9;
    XPP_ASSERT(reply == 'x', "unexpected echo");
}
```

Use [exact transfers](../io/utils.md#exact-transfers) for a fixed-size frame. A single `read` or `write` can complete with a short count.

## Scheduling and ownership

A listener and its readiness registration belong to the loop that created them. Keep accepting on that loop. Hand off an accepted `TcpStream` or a bound `UdpSocket` by moving it into a [runtime task](../promise/executor.md#choose-a-submission-api). A task returns a promise or uses `co_await` in C++20. A synchronous caller drives its loop with `.await()` inside a `WaitScope`.

| Operation | How it progresses |
| --- | --- |
| Plain TCP and UDP transfers | Try the nonblocking operation on the current worker. On `EAGAIN`, the owner loop monitors readiness and wakes the task for a retry on any worker. |
| TCP connect | `xTcpConnectManaged` owns the request through resolution, connection and the optional TLS handshake. |
| TCP accept | One waiting promise receives the next connection. Destroying the listener cancels that wait. |
| DNS | `LookupHostAdapter` submits a managed DNS request. Completion or cancellation releases the request. |
| TLS | The owner loop drives the TLS engine, including retries that need readiness in the opposite direction. |

### Ownership and migration

Each socket keeps a single registration on its original loop. It can have one pending reader and one pending writer. A readiness wait occupies the same slot as a transfer. Polling a second operation in that direction is a [contract error](#results-and-cancellation). Keep buffers alive until completion or cancellation. A task can resume on another worker without moving the registration.

Keep the owner loop running while other threads use the socket. On the owner's own thread, enter the original loop before starting I/O. An [`AsyncFd`](../io/async_fd.md) registered directly by application code also requires its original loop.

Explicit close settles pending transfers with `EBADF` and readiness waits with `Ok`. The owner loop releases the descriptor after any active syscall returns. The closing task's `join()` includes that release. A standalone loop processes a remote close the next time it runs or when it is destroyed. Keep driving that loop while awaiting the join, even after the task's Runtime has shut down. Destroying the owner loop cancels outstanding operations. The outer result from `.into_result()` then contains `Err(xpp::AsyncError::Cancelled)`.

## Modules

- [TCP](tcp.md) — `TcpStream` and `TcpListener`: Promise-based async TCP.
- [UDP](udp.md) — `UdpSocket`: async UDP from scratch (libx has no UDP API).
- [DNS](dns.md) — `lookup_host()`: async hostname resolution.
- [URL](url.md) — `Url`: RAII wrapper around `xUrl` with structured errors.
- [TLS](tls.md) — `TlsConfig` and `TlsContext`: RAII TLS configuration.

## Comparison with tokio::net

| Aspect | xpp::net | tokio::net |
| -------- | ---------- | ------------ |
| Async model | Poll-based Promise + `.await()` | `async fn` + `.await` |
| TCP connect | `Promise<io::Result<TcpStream>>` | `Future<Result<TcpStream>>` |
| Readiness | `Promise<io::Result<void>>` via the socket's owner loop | `mio` (edge-triggered) |
| Fast path | Immediate transfer, then readiness on `EAGAIN` | `read` + EAGAIN → readiness |
| TLS | `Option<const TlsContext&>` to `connect()` | `TlsConnector::connect()` |
| DNS | `lookup_host()` → `Promise<io::Result<Vec<SocketAddr>>>` | `lookup_host()` → `Future<impl Iterator>` |
| UDP | `recv_from` → `Promise<io::Result<std::pair<size_t, SocketAddr>>>` | `recv_from` → `Future<Result<(usize, SocketAddr)>>` |
| Bind | Async (`Promise<io::Result<T>>`, DNS for hostnames) | Async (`ToSocketAddrs` may resolve) |
| Error type | `io::Error` (4 bytes, niche-optimized) | `std::io::Error` (heap-allocated) |
| Threading | Migratable tasks and one owner per registration | Multi-threaded runtime |
