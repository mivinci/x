# UDP

## Introduction

`xpp::net::UdpSocket` is a move-only, header-only C++11 wrapper around a non-blocking UDP descriptor. libx has no public UDP socket API, so this class uses POSIX `socket(2)`, `bind(2)`, `recvfrom(2)`, `sendto(2)`, and a single readiness registration. Bind on an entered `xpp::EventLoop`. The socket then supports [worker migration](./#ownership-and-migration).

Every asynchronous method returns `Promise<io::Result<T>>`. Check `is_err()` before accessing the value with `unwrap()`. Move a bound socket out with `std::move(result).unwrap()`. For a failed call, `unwrap_err().raw_os_error()` gives the saved syscall error. Use `raw_xerrno()` to inspect a libx error from registration or hostname resolution.

## API reference

| Method | Returns | Description |
| --- | --- | --- |
| `bind(SocketAddr)` | `Promise<io::Result<UdpSocket>>` | Create a nonblocking IPv4 or IPv6 socket, bind and register it on the current loop. |
| `bind(const char*)` | `Promise<io::Result<UdpSocket>>` | Parse an IP literal; otherwise resolve `host:port` asynchronously and bind the first result. The parsed port is preserved for `localhost` and hostname results. |
| `recv_from(buf, len)` | `Promise<io::Result<std::pair<size_t, SocketAddr>>>` | Receive the byte count and sender address of one datagram. |
| `send_to(buf, len, target)` | `Promise<io::Result<size_t>>` | Send a datagram to `target` and return the byte count. |
| `connect(SocketAddr)` | `xErrno` | Call `connect(2)` on the UDP fd and, on success, store the peer for `peer_addr()`. |
| `recv(buf, len)` / `send(buf, len)` | `Promise<io::Result<size_t>>` | Receive or send data on a connected socket. |
| `try_recv(buf, len)` / `try_send(buf, len)` | `ssize_t` | Non-blocking connected-mode operations. |
| `try_recv_from(buf, len)` | `std::pair<ssize_t, Option<SocketAddr>>` | Non-blocking receive; `(-1, none)` if no datagram or closed. |
| `try_send_to(buf, len, target)` | `ssize_t` | Non-blocking datagram send. |
| `peek_from(buf, len)` | `Promise<io::Result<std::pair<size_t, SocketAddr>>>` | Return the count and sender while leaving the datagram queued. |
| `peek(buf, len)` | `Promise<io::Result<size_t>>` | `recv(..., MSG_PEEK)` for connected mode without consuming. |
| `readable()` / `writable()` | `Promise<io::Result<void>>` | Wait for one readiness event in that direction or explicit close. |
| `take_error()` | `int` | Read and clear `SO_ERROR`; `-1` when closed. |
| `broadcast()` / `set_broadcast(bool)` | `io::Result<bool>` | Read or change `SO_BROADCAST`. |
| `ttl()` / `set_ttl(uint32_t)` | `io::Result<uint32_t>` / `io::Result<bool>` | Read or change `IP_TTL`. |
| `peer_addr()` | `Option<SocketAddr>` | Peer recorded by `connect()`, or `none` when unconnected/closed/moved-from. |
| `local_addr()` | `Option<SocketAddr>` | Bound local address, or `none` when closed/unavailable. |
| `close()` | `void` | Clear the peer and release/deregister the socket. |
| `fd()` / `is_open()` | `int` / `bool` | Non-blocking descriptor and liveness. |

A zero-byte datagram succeeds with `Ok(0)` for `recv` and `peek`. The address variants also return the sender. Synchronous `try_*` methods keep their POSIX signatures. Inspect `errno` immediately after a failed syscall. A closed socket reports `EBADF`.

## Read, write, and peek behavior

A null buffer with nonzero length returns `InvalidInput`. Each valid transfer tries the syscall immediately, including a zero-length send. `EINTR` triggers an immediate retry. `EAGAIN` or `EWOULDBLOCK` arms the corresponding direction on the owner loop. The worker polling the task retries after notification. Keep `buf` valid until completion or until you drop the promise.

Read and write each allow one pending waiter or transfer. A duplicate in the same direction rejects with `std::logic_error`. A synchronous `try_*` call on a busy direction reports `EBUSY`. Dropping a pending promise frees its slot. A read and a write can run concurrently.

`connect()` records a new peer only after `::connect` succeeds. A closed socket returns `xErrno_InvalidState`. A syscall failure returns `xErrno_SysError` and preserves the previously recorded peer. Check the return code before relying on `peer_addr()`.

Once `connect()` succeeds, the kernel selects the peer for sends and filters received datagrams to that peer. Use `send()` or `try_send()` on a connected socket. Use `send_to()` or `try_send_to()` on an unconnected socket when supplying a destination. Some systems reject an explicit destination on a connected socket.

Moving a socket preserves pending operations. Replacing it closes the old registration. Pending retries check that original registration before touching the descriptor, even if the OS has reused its number.

Explicit `close()` settles pending and future transfers with `Err` carrying `EBADF`. Readiness waits succeed on close. Destroying the owning event loop cancels outstanding operations with `xpp::TaskCancelled`, including transfers between notification and retry.

## Complete C++11 example

This program binds two loopback sockets on OS-assigned ports. It reads a datagram, peeks at the next one and then exchanges data with a connected peer.

```cpp
#include <cassert>
#include <cstddef>
#include <cstring>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/net/udp.h>

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  auto server_result = xpp::net::UdpSocket::bind("127.0.0.1:0").await();
  if (server_result.is_err()) return 2;
  xpp::net::UdpSocket server = std::move(server_result).unwrap();
  auto client_result = xpp::net::UdpSocket::bind("127.0.0.1:0").await();
  if (client_result.is_err()) return 3;
  xpp::net::UdpSocket client = std::move(client_result).unwrap();

  const xpp::net::SocketAddr server_addr = server.local_addr().unwrap();
  const xpp::net::SocketAddr client_addr = client.local_addr().unwrap();
  assert(server_addr.port() != 0 && client_addr.port() != 0);

  const auto first = xpp::Bytes::from("first");
  auto sent = client.send_to(first.data(), first.size(), server_addr).await();
  if (sent.is_err() || sent.unwrap() != first.size()) return 4;
  char buffer[64];
  auto received = server.recv_from(buffer, sizeof(buffer)).await();
  if (received.is_err() || received.unwrap().first != first.size()) return 5;
  assert(std::memcmp(buffer, first.data(), first.size()) == 0);
  assert(received.unwrap().second == client_addr);

  // peek_from leaves the datagram queued for recv_from.
  const auto second = xpp::Bytes::from("second");
  sent = client.send_to(second.data(), second.size(), server_addr).await();
  if (sent.is_err() || sent.unwrap() != second.size()) return 6;
  auto peeked = server.peek_from(buffer, sizeof(buffer)).await();
  if (peeked.is_err() || peeked.unwrap().first != second.size()) return 7;
  assert(peeked.unwrap().second == client_addr);
  assert(std::memcmp(buffer, second.data(), second.size()) == 0);
  received = server.recv_from(buffer, sizeof(buffer)).await();
  if (received.is_err() || received.unwrap() != peeked.unwrap()) return 8;
  assert(std::memcmp(buffer, second.data(), second.size()) == 0);

  if (client.connect(server_addr) != xErrno_Ok) return 9;
  assert(client.peer_addr().unwrap() == server_addr);
  sent = client.send("third", 5).await();
  if (sent.is_err() || sent.unwrap() != 5) return 10;
  received = server.recv_from(buffer, sizeof(buffer)).await();
  if (received.is_err() || received.unwrap().first != 5) return 11;
  assert(std::memcmp(buffer, "third", 5) == 0);

  // The synchronous methods use signed counts.
  if (client.try_send("try", 3) != 3) return 12;
  if (server.readable().await().is_err()) return 13;
  auto direct = server.try_recv_from(buffer, sizeof(buffer));
  if (direct.first != 3) return 14;
  assert(std::memcmp(buffer, "try", 3) == 0);
  if (server.try_send_to("loop", 4, client_addr) != 4) return 15;
  if (client.readable().await().is_err()) return 16;
  if (client.try_recv(buffer, sizeof(buffer)) != 4) return 17;
  assert(std::memcmp(buffer, "loop", 4) == 0);

  client.close();
  assert(!client.is_open());
  assert(client.peer_addr().is_none());
  server.close();
  return 0;
}
```

## Coroutine example (C++20)

This coroutine echoes a datagram, including an empty one. The frame owns the buffer through both awaits. Keep the socket alive while the coroutine runs.

```cpp
#include <xpp/net/udp.h>

xpp::Promise<xpp::io::Result<size_t>> echo_one(xpp::net::UdpSocket &socket) {
  char buffer[64];
  auto result = co_await socket.recv_from(buffer, sizeof(buffer));
  if (result.is_err()) co_return xpp::err(result.unwrap_err());
  const auto &[count, sender] = result.unwrap();
  co_return co_await socket.send_to(buffer, count, sender);
}
```

## Implementation notes

- `bind()` creates a nonblocking `SOCK_DGRAM` socket for the IPv4 or IPv6 address, sets close-on-exec and registers it on the current loop.
- `bind("host:port")` tries `SocketAddr::parse()` first. For a hostname, `lookup_host_port()` applies the requested port to every candidate. Binding uses the first candidate and propagates resolver errors.
