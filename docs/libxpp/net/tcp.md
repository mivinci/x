# TCP

## Introduction

`xpp::net::TcpStream` and `xpp::net::TcpListener` are move-only, header-only C++11 wrappers over libx's `xTcpConn` and `xTcpListener`. Bind and connect on an entered `xpp::EventLoop`. A connected stream supports [worker migration](./#ownership-and-migration).

## Result unwrapping

All asynchronous TCP methods return `Promise<io::Result<T>>`. Awaiting yields `xpp::Result<T, xpp::io::Error>`. Check the result before accessing the stream, peer address or count.

- `is_ok()` and `is_err()` work for both byte counts and readiness waits.
- `std::move(result).unwrap()` moves a successful stream, listener or accepted pair out of the result. Use `is_ok()` directly for `io::Result<void>`.
- `unwrap_err()` gives access to `kind()`, `raw_os_error()`, `raw_xerrno()` and `message()`. Calling either unwrap method on the wrong branch aborts the program.

To handle [cancellation](./#results-and-cancellation), use `.into_result()` before awaiting. For example, `listener.accept().into_result().await()` reports `Err(xpp::AsyncError::Cancelled)` if the listener is destroyed while the accept is pending. A socket error stays in the inner `io::Result`. Calling `.await()` directly on a cancelled promise is fatal by default and throws `xpp::TaskCancelled` with xpp exceptions enabled.

## TcpStream

`TcpStream` owns an `xTcpConn` and adopts the connection's existing socket registration.

| Method | Returns | Description |
| --- | --- | --- |
| `connect(const char*, tls = none)` | `Promise<io::Result<TcpStream>>` | Parse an IP literal or let the C connector resolve a hostname and try the addresses in order. |
| `connect(SocketAddr, tls = none)` | `Promise<io::Result<TcpStream>>` | Connect to the numeric address. IPv4 and IPv6 are supported by libx. |
| `read(buf, len)` | `Promise<io::Result<size_t>>` | Read through `xTcpConnRecv()`. A nonempty read yields `Ok(0)` at EOF. |
| `write(buf, len)` | `Promise<io::Result<size_t>>` | Write through `xTcpConnSend()`. May complete with a short count. Use [write_all](../io/utils.md#exact-transfers) to send a full buffer. |
| `try_read(buf, len)` | `ssize_t` | Non-blocking `xTcpConnRecv()`; `-1`/`EAGAIN` when no data is ready. |
| `try_write(buf, len)` | `ssize_t` | Non-blocking `xTcpConnSend()`; `-1`/`EAGAIN` when the send buffer is full. |
| `peek(buf, len)` | `Promise<io::Result<size_t>>` | Read plain TCP bytes with `MSG_PEEK`, leaving them queued. TLS returns `Err` with `EOPNOTSUPP`. |
| `readable()` / `writable()` | `Promise<io::Result<void>>` | Wait for readiness or explicit close. Backend errors carry the libx code. |
| `take_error()` | `int` | Read and clear `SO_ERROR`; `0` if none, `-1` when closed. |
| `nodelay()` / `set_nodelay(bool)` | `io::Result<bool>` | Read or change `TCP_NODELAY`. `set_nodelay()` returns `Ok(true)` on success. |
| `ttl()` / `set_ttl(uint32_t)` | `io::Result<uint32_t>` / `io::Result<bool>` | Read or change `IP_TTL`. |
| `linger()` / `set_linger(int32_t)` | `io::Result<int32_t>` / `io::Result<bool>` | Read or change `SO_LINGER`; `-1` disables it. |
| `peer_addr()` / `local_addr()` | `Option<SocketAddr>` | Peer/local socket address; `none` when closed or unavailable. |
| `close()` | `void` | Release the connection and deregister its socket. |
| `fd()` / `is_open()` | `int` / `bool` | Raw descriptor, or `-1` after close/move; whether this wrapper still owns a connection. |

### I/O and readiness retries

`read()`, `write()` and `peek()` return `InvalidInput` for a null buffer with a nonzero length. Plain TCP calls `xTcpConnRecv()` and `xTcpConnSend()` immediately and retries `EINTR` in place. On `EAGAIN` or `EWOULDBLOCK`, the owner loop arms the corresponding direction. The next worker to poll the task retries the syscall after notification. Keep the buffer valid until the operation completes or you drop the promise.

A syscall failure carries its original code in `unwrap_err().raw_os_error()`. Use that saved code after awaiting. The synchronous `try_read` and `try_write` methods return POSIX counts. Check `errno` immediately when they return `-1`. A closed stream sets `errno` to `EBADF`.

Explicit close settles pending and future transfers with `EBADF` and readiness waits with `Ok`. A completed transfer keeps its result. Destroying the owning loop cancels pending operations, including a transfer awaiting its retry after notification.

Each direction permits one pending wait or transfer. Polling a second operation in that direction is a [contract error](./#results-and-cancellation). A synchronous `try_*` call on a busy direction reports `EBUSY`. Dropping a pending operation releases its slot. A read and a write can run concurrently.

Passing a `TlsContext` enables encryption and decryption through the libx transport. A TLS `peek()` returns `Err` with `raw_os_error() == EOPNOTSUPP`. The owner loop follows the TLS backend's readiness request. A read may need a writable socket and a write may need a readable one. Asynchronous operations can run from other workers. Synchronous `try_read()` and `try_write()` on a TLS connection report `EOPNOTSUPP` away from the owner loop.

TLS keeps up to 16 KiB per direction in connection-owned buffers. After a cancelled read, the next reader can collect any decrypted bytes. A write that has reached the TLS engine can still complete after its promise is dropped. If `try_write()` reports `EAGAIN`, retry with the same prefix. A different prefix reports `EBUSY`.

### Connection and lifetime

Pass a [`SocketAddr`](./#address-input) or a NUL-terminated `host:port` to `TcpStream::connect()`. For text input, `connect()` first tries a numeric address, then [`parse_host_port()`](dns.md#hostnames-and-ports). The C connector `xTcpConnectManaged()` copies the host during submission, resolves it, tries candidate addresses and keeps the original host for TLS verification.

Synchronous validation and submission failures resolve the `Promise<io::Result<TcpStream>>` with `Err`. Loop shutdown cancels an outstanding connect. Dropping the promise releases its consumer. The connector retains its resolver through completion, shutdown or the default 10-second timeout.

`TcpStream` is move-only. The shared registration follows the move, a moved-from stream is closed (`is_open() == false`, `fd() == -1`), and a pending peek/read remains associated with the original socket. Closing the stream schedules deregistration on its owner loop. See [ownership and migration](./#ownership-and-migration) for when the descriptor is released.

If the OS reports a connection failure, `raw_os_error()` preserves its code through asynchronous completion. For example, `ECONNREFUSED` maps to `ConnectionRefused`. Binding a second listener to the same address can return `AddrInUse` with `EADDRINUSE`. Inspect `raw_xerrno()` for failures reported directly by libx, including DNS or timeout errors.

### TLS

The following fragment runs inside a synchronous caller with a bound `WaitScope`. Pass a `host:port` string as `address` and the path to a trusted CA file as `ca_file`. See [TLS](tls.md) for a complete program.

```cpp
#include <xpp/net/tcp.h>
#include <xpp/net/tls.h>

int send_byte(const char *address, const char *ca_file) {
  xpp::net::TlsContext tls(xpp::net::TlsConfig::client().with_ca(ca_file));
  if (!tls.is_valid()) return 1;
  auto connected = xpp::net::TcpStream::connect(address, tls).await();
  if (connected.is_err()) return 2;
  auto sent = connected.unwrap().write("x", 1).await();
  return sent.is_ok() && sent.unwrap() == 1 ? 0 : 3;
}
```

The optional `TlsContext` is borrowed for the call to `connect()`. The connector and TLS transport retain the underlying context, so the C++ wrapper can go out of scope after submission. Pass the hostname used by the certificate when connecting by name.

## TcpListener

`TcpListener` is a move-only **IPv4** listener. `bind(SocketAddr)` returns `InvalidInput` for IPv6 addresses and `xErrno_InvalidContext` if the thread has no current loop. A hostname bind uses the first IPv4 address and propagates lookup errors.

| Method | Returns | Description |
| --- | --- | --- |
| `bind(SocketAddr)` | `Promise<io::Result<TcpListener>>` | Bind an IPv4 `SocketAddr`; synchronous implementation wrapped in a Promise. |
| `bind(const char*)` | `Promise<io::Result<TcpListener>>` | Bind an IPv4 literal or the first IPv4 address of a hostname. |
| `accept()` | `Promise<io::Result<xpp::Pair<TcpStream, SocketAddr>>>` | Receive a stream and peer address. A closed or moved-from listener returns `EBADF`. |
| `local_addr()` | `Option<SocketAddr>` | Bound local address, or `none` when closed/unavailable. |
| `is_open()` | `bool` | Whether this wrapper still owns a live listener. |
| `std::move(listener).into_raw()` | `xTcpListener` | Transfer a paused listener to libx on its owning loop. Returns null on failure. |

Release a listener by assignment (`listener = TcpListener()`) or let it go out of scope. Destroying the listener or its owning loop cancels a pending accept.

### One pending accept and moves

Binding creates a listening socket with acceptance paused. The kernel queues incoming connections up to the listen backlog. Calling `accept()` arms the listener immediately. The first accepted connection completes that promise with the stream and its peer address, then acceptance pauses again. Dropping a pending accept on its owning thread also pauses acceptance. A later call can take the next queued connection.

Call `accept()` on the owning loop with at most one accept pending. A duplicate accept or a call on another loop returns a promise that reports a [contract error](./#results-and-cancellation) when polled. Moving a listener preserves the pending operation. Keep the new owner alive until completion or cancellation. The moved-from listener reports `is_open() == false`.

### Incoming connections

`xpp::net::incoming(std::move(listener))` in `<xpp/net/tcp.h>` produces a
[Stream](../stream.md) of `io::Result<xpp::Pair<TcpStream, SocketAddr>>`.
Move the listener on its owner loop after finishing any direct `accept()`.
An active accept or the wrong loop triggers a contract error before transfer.

The first poll of a pull arms acceptance. Cancelling the wait pauses an armed
listener. If the callback already accepted a peer, the stream keeps that
connection for the next pull. An accept error ends the stream after one
`Err`. Dropping the stream and its outstanding requests closes the listener.
See the [framed echo server](../#build-the-example-applications) for how to
stop admission and drain active sessions separately.

### Length-prefixed frames

`xpp::io::length_delimited(std::move(socket), max_frame_bytes)` in
`<xpp/io/length_delimited.h>` takes ownership of an idle `TcpStream`.
It returns `xpp::Stream<xpp::io::Result<xpp::Bytes>>`. Each four-byte
unsigned big-endian header counts payload bytes. The limit excludes the
header. A zero limit accepts only empty frames.

The decoder checks the limit before allocating the payload. A cancelled
pull preserves partial header and payload bytes. The next pull resumes at
the first missing byte. Each successful frame owns its payload.

| Wire input | Result of `next_result()` |
| --- | --- |
| A complete frame, including length zero | `Ok(Some(bytes))` |
| EOF between frames | `Ok(None)` |
| EOF inside the header or payload | `Err(UnexpectedEof)` |
| Length above the configured maximum | `Err(LimitExceeded)` |
| Payload buffer allocation fails | `Err(OutOfMemory)` |

A framing or transport error closes the connection and is delivered once.
Later pulls see EOF. Closing the owner loop cancels pending TCP operations.
See [pulling a frame](../stream.md#errors-and-end-of-stream).

### Handing a listener to HTTP

Pass the bound listener directly to [`xpp::http::serve`](../http/server.md). The service takes ownership at the call and installs its own accept callback on first poll. Use `local_addr()` before the move to read a kernel-assigned port.

For C interop, `std::move(listener).into_raw()` transfers an idle listener and leaves the wrapper empty. A closed listener, a different current loop or a pending accept returns null and leaves the wrapper in its prior state. On success, the caller owns the raw handle. Install a callback with [`xTcpListenerSetCallback`](../../libx/net/tcp.md#xtcplistener--async-listener) and eventually call `xTcpListenerDestroy`, or transfer the handle to `xHttpServerListenOn`.

## Complete C++11 example

This program binds loopback port `0`, accepts a client from the same event loop and demonstrates `peek`, `try_read`, exact transfers and listener destruction.

```cpp
#include <utility>

#include <xpp/event.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/span.h>

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  auto bound = xpp::net::TcpListener::bind("127.0.0.1:0").await();
  if (bound.is_err()) return 2;
  xpp::net::TcpListener listener = std::move(bound).unwrap();
  const auto port = listener.local_addr().unwrap().port();
  XPP_ASSERT(port != 0, "listener has no assigned port");

  auto pending_accept = listener.accept();
  auto connecting = xpp::net::TcpStream::connect(listener.local_addr().unwrap());
  auto client_result = connecting.await();
  if (client_result.is_err()) return 3;
  xpp::net::TcpStream client = std::move(client_result).unwrap();
  auto accepted = pending_accept.await();
  if (accepted.is_err()) return 4;
  auto peer = std::move(accepted).unwrap();
  auto server = std::move(peer.first);
  XPP_ASSERT(peer.second == client.local_addr().unwrap(), "unexpected peer address");

  // peek leaves the byte queued for try_read.
  auto sent = client.write("q", 1).await();
  if (sent.is_err() || sent.unwrap() != 1) return 5;
  char byte = '\0';
  auto peeked = server.peek(&byte, 1).await();
  if (peeked.is_err() || peeked.unwrap() != 1 || byte != 'q') return 6;
  if (server.try_read(&byte, 1) != 1 || byte != 'q') return 7;

  const char message[] = "tcp-loopback";
  constexpr auto len = sizeof(message) - 1;
  char received[len];
  if (xpp::io::write_all(client, message, len).await().is_err()) return 8;
  if (xpp::io::read_exact(server, received, len).await().is_err()) return 9;
  XPP_ASSERT(xpp::Span<const char>(received) == xpp::Span<const char>(message, len),
             "TCP payload mismatch");
  XPP_ASSERT(client.local_addr().unwrap().port() != 0, "client has no assigned port");
  XPP_ASSERT(server.peer_addr().unwrap().port() == client.local_addr().unwrap().port(),
             "unexpected peer port");

  // Release the listener while the streams are still open.
  listener = xpp::net::TcpListener();
  XPP_ASSERT(!listener.is_open(), "listener still open");
  client.close();
  server.close();
  return 0;
}
```

## Coroutine examples (C++20)

```cpp
#include <utility>

#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>

xpp::Promise<xpp::io::Result<void>> echo_one(xpp::net::TcpListener &listener) {
  auto accepted = co_await listener.accept();
  if (accepted.is_err()) co_return xpp::err(accepted.unwrap_err());
  auto server = std::move(accepted).unwrap().first;
  char buffer[64];
  auto input = co_await xpp::io::read_exact(server, buffer, sizeof(buffer));
  if (input.is_err()) co_return input;
  co_return co_await xpp::io::write_all(server, buffer, sizeof(buffer));
}
```

This coroutine echoes one 64-byte frame. `co_await` yields `io::Result<T>` for each fallible operation. Check the result before accessing its value. A short frame followed by EOF yields `UnexpectedEof`.
