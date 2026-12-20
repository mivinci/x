# TCP

## Introduction

`xpp::net::TcpStream` and `xpp::net::TcpListener` are move-only, header-only C++11 wrappers over libx's `xTcpConn` and `xTcpListener`. Both are Promise-based and require an entered `xpp::EventLoop`.

## Result unwrapping

`TcpStream::connect()` and `TcpListener::bind()` return `Promise<io::Result<T>>`. `io::Result<T>` is `xpp::Result<T, xpp::io::Error>`:

- `is_ok()` / `is_err()` inspect the result; `unwrap()` panics on `Err`, and `unwrap_err()` panics on `Ok`.
- `unwrap() &&` moves `TcpStream` or `TcpListener` out; a moved-from `Result` must not be reused.
- `unwrap_err()` returns an `io::Error`; `kind()`, `raw_os_error()`, `raw_xerrno()`, and `message()` are available.

Check an `Err` before calling `unwrap()` in retryable code. Coroutine examples below use `co_await`, which needs C++20.

## TcpStream

`TcpStream` wraps an `xTcpConn` and a non-blocking `io::AsyncFd` that adopts the connection's existing socket registration.

| Method | Returns | Description |
| --- | --- | --- |
| `connect(const char*, tls = none)` | `Promise<io::Result<TcpStream>>` | Parse an IP literal or let the C connector resolve a hostname and try the addresses in order. |
| `connect(SocketAddr, tls = none)` | `Promise<io::Result<TcpStream>>` | Connect by address without another DNS lookup. IPv4 and IPv6 are supported by libx. |
| `read(buf, len)` | `Promise<ssize_t>` | Wait on the read direction and call `xTcpConnRecv()`. Returns bytes, `0` on EOF, or `-1` on failure. |
| `write(buf, len)` | `Promise<ssize_t>` | Wait on the write direction and call `xTcpConnSend()`. May return a short write; callers requiring all bytes must loop. |
| `try_read(buf, len)` | `ssize_t` | Non-blocking `xTcpConnRecv()`; `-1`/`EAGAIN` when no data is ready. |
| `try_write(buf, len)` | `ssize_t` | Non-blocking `xTcpConnSend()`; `-1`/`EAGAIN` when the send buffer is full. |
| `peek(buf, len)` | `Promise<ssize_t>` | Plain TCP only: wait on readability and call `recv(fd, ..., MSG_PEEK)`. TLS transports report `-1` with `EOPNOTSUPP`. |
| `readable()` / `writable()` | `Promise<void>` | Wait on that direction's `AsyncFd` readiness slot. |
| `take_error()` | `int` | Read and clear `SO_ERROR`; `0` if none, `-1` when closed. |
| `nodelay()` / `set_nodelay(bool)` | `io::Result<bool>` | Read or change `TCP_NODELAY`. `set_nodelay()` returns `Ok(true)` on success. |
| `ttl()` / `set_ttl(uint32_t)` | `io::Result<uint32_t>` / `io::Result<bool>` | Read or change `IP_TTL`. |
| `linger()` / `set_linger(int32_t)` | `io::Result<int32_t>` / `io::Result<bool>` | Read or change `SO_LINGER`; `-1` disables it. |
| `peer_addr()` / `local_addr()` | `Option<SocketAddr>` | Peer/local socket address; `none` when closed or unavailable. |
| `close()` | `void` | Release the connection and deregister its socket. |
| `fd()` / `is_open()` | `int` / `bool` | Raw descriptor, or `-1` after close/move; whether this wrapper still owns a connection. |

There are no `TcpStream::recv()` or `TcpStream::send()` methods. Use `read()` / `write()` (or the `try_*` variants).

### I/O and `AsyncFd` retries

`read()` and `write()` first attempt `xTcpConnRecv()` / `xTcpConnSend()` immediately. A `-1` result with `EAGAIN` or `EWOULDBLOCK` arms the corresponding `AsyncFd` direction; an `EINTR` result is retried immediately. After readiness, the adapter retries the same `xTcpConn` while the original registration is open. If the registration closed before the retry, the operation settles with `-1` and does not touch a potentially reused descriptor number. Closing the owning loop instead rejects a pending operation with `xpp::TaskCancelled` after readiness has been delivered.

The read and write directions are independent, but each permits only one pending waiter or direct operation. A duplicate in the same direction rejects with `std::logic_error` without replacing the first; another direction can proceed. Dropping a pending operation releases its slot. Reads and writes on the same connection can therefore be in flight together, while two concurrent reads cannot.

Passing a TLS `TlsContext` makes `read()`/`write()` use the transport's decryption/encryption automatically. `peek()` intentionally has no TLS equivalent and returns `-1`/`EOPNOTSUPP`. A pending TLS operation may need either socket direction: libx's TLS transport reports `EAGAIN` for both `SSL_ERROR_WANT_READ` and `SSL_ERROR_WANT_WRITE`, while `TcpStream::write()` waits only on the write direction and `read()` only on the read direction.

### Connection and lifetime

`TcpStream::connect()` passes the original hostname or the IP from a `SocketAddr` to `xTcpConnectManaged()`. The C connector handles resolution, tries candidate addresses and keeps the original host for TLS verification. Synchronous validation and submission failures resolve the `Promise<io::Result<TcpStream>>` with `Err`. Loop shutdown rejects an outstanding connect with `TaskCancelled`. Dropping the promise releases its consumer. The connector retains its resolver through completion, shutdown or the default 10-second timeout.

`TcpStream` is move-only. The shared registration follows the move, a moved-from stream is closed (`is_open() == false`, `fd() == -1`), and a pending peek/read remains associated with the original socket. Destroying or explicitly closing a stream releases its socket; destroying its owning event loop also closes streams and rejects pending operations. Construct, use, and destroy stream operations on the owner loop's thread.

### TLS

The following fragment runs inside a synchronous caller with a bound `WaitScope`. Pass a `host:port` string as `address` and the path to a trusted CA file as `ca_file`. See [TLS](tls.md) for a complete program.

```cpp
#include <xpp/net/tcp.h>
#include <xpp/net/tls.h>

xpp::net::TlsContext tls(xpp::net::TlsConfig::client().with_ca(ca_file));
if (!tls.is_valid()) {
  return 1;
}
auto connect_result = xpp::net::TcpStream::connect(address, tls).await();
if (connect_result.is_err()) return 2;
xpp::net::TcpStream conn = std::move(connect_result).unwrap();
// conn.read() and conn.write() use TLS. conn.peek() returns -1/EOPNOTSUPP.
```

The optional `TlsContext` is borrowed for the call to `connect()`. The connector and TLS transport retain the underlying context, so the C++ wrapper can go out of scope after submission. Pass the hostname used by the certificate when connecting by name.

## TcpListener

`TcpListener` is a move-only **IPv4** listener. `bind(SocketAddr)` rejects IPv6 addresses and requires the current thread to have entered the owner loop. `bind("host:port")` parses an IPv4 literal first; for hostnames it resolves addresses and binds the first IPv4 result.

| Method | Returns | Description |
| --- | --- | --- |
| `bind(SocketAddr)` | `Promise<io::Result<TcpListener>>` | Bind an IPv4 `SocketAddr`; synchronous implementation wrapped in a Promise. |
| `bind(const char*)` | `Promise<io::Result<TcpListener>>` | Bind an IPv4 literal or the first IPv4 address of a hostname. |
| `accept()` | `Promise<std::pair<TcpStream, SocketAddr>>` | One outstanding accept: next accepted stream plus peer address. |
| `local_addr()` | `Option<SocketAddr>` | Bound local address, or `none` when closed/unavailable. |
| `is_open()` | `bool` | Whether this wrapper still owns a live listener. |
| `std::move(listener).into_raw()` | `xTcpListener` | Transfer a paused listener to libx on its owning loop. Returns null on failure. |

Release a listener by assignment (`listener = TcpListener()`) or let it go out of scope. Destruction or closing the owning loop cancels a pending accept with `xpp::TaskCancelled`. An accept issued on a different event loop than the listener's owner rejects with `std::logic_error`.

### One pending accept and moves

Binding creates a listening socket with acceptance paused. The kernel queues incoming connections up to the listen backlog. Calling `accept()` arms the listener immediately. The first accepted connection completes that promise with the stream and its peer address, then acceptance pauses again. Dropping a pending accept on its owning thread also pauses acceptance. A later call can take the next queued connection.

One accept may be pending at a time. A second call rejects with `std::logic_error`. Moving a listener preserves the pending operation. Keep the new owner alive until completion or cancellation. The moved-from listener reports `is_open() == false`.

### Handing a listener to HTTP

Pass the bound listener directly to [`xpp::http::serve`](../http/server.md). The service takes ownership at the call and installs its own accept callback on first poll. Use `local_addr()` before the move to read a kernel-assigned port.

For C interop, `std::move(listener).into_raw()` transfers an idle listener and leaves the wrapper empty. A closed listener, a different current loop or a pending accept returns null and leaves the wrapper in its prior state. On success, the caller owns the raw handle. Install a callback with [`xTcpListenerSetCallback`](../../libx/net/tcp.md#xtcplistener--async-listener) and eventually call `xTcpListenerDestroy`, or transfer the handle to `xHttpServerListenOn`.

## Complete C++11 example

This standalone program binds loopback port `0` (the OS chooses a free port), accepts a client from the same event loop, demonstrates `peek`, `try_*`, partial-write handling, result unwrapping, and listener destruction. It does not use TLS.

```cpp
#include <cassert>
#include <cstddef>
#include <string>
#include <utility>

#include <xpp/event.h>
#include <xpp/net/tcp.h>
#include <xpp/promise.h>
#include <xpp/result.h>

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  auto bound = xpp::net::TcpListener::bind("127.0.0.1:0").await();
  if (bound.is_err()) return 2;
  xpp::net::TcpListener listener = std::move(bound).unwrap();
  const auto port = listener.local_addr().unwrap().port();
  assert(port != 0);

  xpp::Promise<std::pair<xpp::net::TcpStream, xpp::net::SocketAddr>> pending_accept =
      listener.accept();
  auto connecting = xpp::net::TcpStream::connect(listener.local_addr().unwrap());
  auto client_result = connecting.await();
  if (client_result.is_err()) return 3;
  xpp::net::TcpStream client = std::move(client_result).unwrap();
  auto accepted = pending_accept.await();
  xpp::net::TcpStream server = std::move(accepted.first);

  // peek leaves the byte queued; try_read consumes it.
  if (client.write("q", 1).await() != 1) return 4;
  char byte = '\0';
  if (server.peek(&byte, 1).await() != 1 || byte != 'q') return 5;
  if (server.try_read(&byte, 1) != 1 || byte != 'q') return 6;

  // A send loop handles short writes.
  std::string message = "tcp-loopback";
  std::size_t sent = 0;
  while (sent < message.size()) {
    ssize_t n = client.write(message.data() + sent, message.size() - sent).await();
    if (n <= 0) return 7;
    sent += static_cast<std::size_t>(n);
  }

  std::string received;
  char buffer[64];
  while (received.size() < message.size()) {
    ssize_t n = server.read(buffer, sizeof(buffer)).await();
    if (n <= 0) return 8;
    received.append(buffer, static_cast<std::size_t>(n));
  }
  assert(received == message);
  assert(client.local_addr().unwrap().port() != 0);
  assert(server.peer_addr().unwrap().port() == client.local_addr().unwrap().port());

  // There is no public TcpListener::close(): replace it to destroy the listener.
  listener = xpp::net::TcpListener();
  assert(!listener.is_open());
  client.close();
  server.close();
  return 0;
}
```

## Coroutine examples (C++20)

```cpp
#include <xpp/net/tcp.h>

xpp::Promise<void> echo_one(xpp::net::TcpListener& listener) {
  auto accepted = co_await listener.accept();
  xpp::net::TcpStream server = std::move(accepted.first);
  char buffer[64];
  ssize_t n = co_await server.read(buffer, sizeof(buffer));
  if (n <= 0) co_return;
  std::size_t sent = 0;
  while (sent < static_cast<std::size_t>(n)) {
    ssize_t written = co_await server.write(buffer + sent, static_cast<std::size_t>(n) - sent);
    if (written <= 0) co_return;
    sent += static_cast<std::size_t>(written);
  }
}
```

`co_await` on a `Promise<io::Result<T>>` yields the `Result`, not `T`; unwrap it explicitly. Asynchronous contexts must not call blocking `.await()`; use `co_await` in a C++20 coroutine, or schedule an `xpp::fiber` where an independent stack is appropriate.

## Implementation notes

- **Transport I/O** — `read`/`write` stay on `xTcpConnRecv`/`xTcpConnSend` after readiness, preserving TLS transport semantics. `try_read`/`try_write` expose the same non-blocking calls directly.
- **Single slot per direction** — `AsyncFd` owns one pending operation per direction and rejects duplicate operations in that direction without replacing the first. A dropped Promise frees its slot.
- **Error observability** — `connect`/`bind` return `Promise<io::Result<T>>`; I/O methods return `Promise<ssize_t>` and report failures as negative values rather than a `Result`.
- **Lifetime** — `TcpStream` and `TcpListener` are move-only. Operations retain the shared registration or listener state across moves. Keep borrowed buffers, the listener and the owning event loop alive through pending work.
