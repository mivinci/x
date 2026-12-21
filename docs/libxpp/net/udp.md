# UDP

## Introduction

`xpp::net::UdpSocket` is a move-only, header-only C++11 wrapper around a non-blocking UDP descriptor. libx has no public UDP socket API, so this class uses POSIX `socket(2)`, `bind(2)`, `recvfrom(2)`, `sendto(2)`, and `xpp::io::AsyncFd` directly. All asynchronous methods need a currently entered `xpp::EventLoop`.

`UdpSocket::bind()` returns `Promise<io::Result<UdpSocket>>`. `io::Result<T>` is `xpp::Result<T, xpp::io::Error>`: inspect it with `is_ok()` / `is_err()`, move the socket out with `std::move(result).unwrap()`, or inspect an error with `unwrap_err()` (`kind()`, `raw_os_error()`, `raw_xerrno()`, `message()`). As with `TcpStream`, do not call `unwrap()` on an error unless you intend to abort.

## API reference

| Method | Returns | Description |
| --- | --- | --- |
| `bind(SocketAddr)` | `Promise<io::Result<UdpSocket>>` | Non-blocking socket, `bind`, and `AsyncFd` registration in one call; IPv4 or IPv6. |
| `bind(const char*)` | `Promise<io::Result<UdpSocket>>` | Parse an IP literal; otherwise resolve `host:port` asynchronously and bind the first result. The parsed port is preserved for `localhost` and hostname results. |
| `recv_from(buf, len)` | `Promise<std::pair<ssize_t, SocketAddr>>` | Receive one datagram and its sender address. I/O failure or explicit close returns `(-1, SocketAddr::unspecified())`. Owner-loop shutdown rejects a pending receive with `TaskCancelled`. |
| `send_to(buf, len, target)` | `Promise<ssize_t>` | Send one datagram to `target`; `-1` on failure/close. |
| `connect(SocketAddr)` | `xErrno` | Call `connect(2)` on the UDP fd and, on success, store the peer for `peer_addr()`. |
| `recv(buf, len)` / `send(buf, len)` | `Promise<ssize_t>` | Use `recv(2)` / `send(2)` on the socket; they are meaningful only after a successful `connect()`. |
| `try_recv(buf, len)` / `try_send(buf, len)` | `ssize_t` | Non-blocking connected-mode operations. |
| `try_recv_from(buf, len)` | `std::pair<ssize_t, Option<SocketAddr>>` | Non-blocking receive; `(-1, none)` if no datagram or closed. |
| `try_send_to(buf, len, target)` | `ssize_t` | Non-blocking datagram send. |
| `peek_from(buf, len)` | `Promise<std::pair<ssize_t, SocketAddr>>` | `recvfrom(..., MSG_PEEK)` without consuming the datagram. |
| `peek(buf, len)` | `Promise<ssize_t>` | `recv(..., MSG_PEEK)` for connected mode without consuming. |
| `readable()` / `writable()` | `Promise<void>` | Wait for one readiness event in that direction. |
| `take_error()` | `int` | Read and clear `SO_ERROR`; `-1` when closed. |
| `broadcast()` / `set_broadcast(bool)` | `io::Result<bool>` | Read or change `SO_BROADCAST`. |
| `ttl()` / `set_ttl(uint32_t)` | `io::Result<uint32_t>` / `io::Result<bool>` | Read or change `IP_TTL`. |
| `peer_addr()` | `Option<SocketAddr>` | Peer recorded by `connect()`, or `none` when unconnected/closed/moved-from. |
| `local_addr()` | `Option<SocketAddr>` | Bound local address, or `none` when closed/unavailable. |
| `close()` | `void` | Clear the peer and release/deregister the socket. |
| `fd()` / `is_open()` | `int` / `bool` | Non-blocking descriptor and liveness. |

This interface has no `Recv`/`Send` spelling with capital letters; use the lowercase `recv`/`recv_from`/`send`/`send_to` methods listed above. Socket option getters/setters return `io::Result`, while send/receive calls return a byte count or `-1` in `errno`.

## Read, write, and peek behavior

`recv_from`, `recv`, `send_to`, `send`, `peek_from`, and `peek` use the same fast path: try the syscall immediately. `-1` with `EAGAIN` or `EWOULDBLOCK` waits for `xEvent_Read` or `xEvent_Write` through `AsyncFd`, then retries; `EINTR` is retried immediately. The `buf` pointer is borrowed, not copied, and must stay valid until the returned Promise settles.

`send_to` and `send` provide limited write readiness through `AsyncFd`; read and write directions each allow only one pending waiter or direct operation. A duplicate in the same direction rejects with `std::logic_error` without replacing the first pending request. Dropping a pending Promise frees its slot. The two directions are independent, so one read and one write may be pending simultaneously.

`connect()` calls `::connect(fd(), ...)` and stores `m_peer = some(addr)` only after the syscall succeeds. If the wrapper is closed, it returns `xErrno_InvalidState` without changing the peer; if the syscall fails (for example because the address family does not match the socket), it returns `xErrno_SysError` and leaves any previously stored peer unchanged. In that failure case, `peer_addr()` can therefore still report the old peer even though the new connection attempt failed. A successful `connect()` replaces the recorded peer; `close()` clears it, while move construction/assignment transfers it to the destination and leaves the source with `none`.

Once `connect()` succeeds, the kernel selects the peer for sends and filters received datagrams to that peer. Use `send()` or `try_send()` on a connected socket. Use `send_to()` or `try_send_to()` on an unconnected socket when supplying a destination. Some systems reject an explicit destination on a connected socket. Check the return of `connect()` before relying on `peer_addr()`.

Events from another socket cannot be redirected by replacing a wrapper: pending operations retain the shared registration, and after readiness the adapter checks the original registration before retrying. Explicit `close()` settles pending `ssize_t` operations with `-1` and `recv_from`-style results with `(-1, unspecified)`; it does not cancel them with `xpp::TaskCancelled`. Destroying the owning event loop closes the socket and rejects pending operations with `xpp::TaskCancelled`. Closure of a live socket while a pending operation exists is therefore distinguishable from loop shutdown.

## Complete C++11 example

This standalone program binds two loopback port-0 UDP sockets, exercises `send_to`, `recv_from`, `peek_from` (followed by consuming `recv_from`), `connect` + `send`/`recv`, and the wrapper's recorded `peer_addr`. It does not need a fixed port.

```cpp
#include <cassert>
#include <cstddef>
#include <cstring>
#include <utility>
#include <xpp/bytes.h>

#include <xpp/event.h>
#include <xpp/net/udp.h>
#include <xpp/promise.h>
#include <xpp/result.h>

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

  // send_to/recv_from deliver a datagram and its sender address.
  const auto first = xpp::Bytes::from("first");
  if (client.send_to(first.data(), first.size(), server_addr).await() !=
      static_cast<ssize_t>(first.size())) return 4;
  char buffer[64];
  auto received = server.recv_from(buffer, sizeof(buffer)).await();
  if (received.first != static_cast<ssize_t>(first.size())) return 5;
  assert(std::memcmp(buffer, first.data(), first.size()) == 0);
  assert(received.second == client_addr);

  // peek_from leaves the datagram queued; a following recv_from consumes it.
  const auto second = xpp::Bytes::from("second");
  if (client.send_to(second.data(), second.size(), server_addr).await() !=
      static_cast<ssize_t>(second.size())) return 6;
  auto peeked = server.peek_from(buffer, sizeof(buffer)).await();
  if (peeked.first != static_cast<ssize_t>(second.size())) return 7;
  assert(peeked.second == client_addr);
  assert(std::memcmp(buffer, second.data(), second.size()) == 0);
  received = server.recv_from(buffer, sizeof(buffer)).await();
  if (received.first != static_cast<ssize_t>(second.size())) return 8;
  assert(std::memcmp(buffer, second.data(), second.size()) == 0);

  // A successful connect records a peer and enables connected recv/send.
  if (client.connect(server_addr) != xErrno_Ok) return 9;
  assert(client.peer_addr().is_some());
  assert(client.peer_addr().unwrap() == server_addr);
  const auto third = xpp::Bytes::from("third");
  if (client.send(third.data(), third.size()).await() !=
      static_cast<ssize_t>(third.size())) return 10;
  received = server.recv_from(buffer, sizeof(buffer)).await();
  if (received.first != static_cast<ssize_t>(third.size())) return 11;
  assert(std::memcmp(buffer, third.data(), third.size()) == 0);

  // Send directly to the connected peer, then reply from the unconnected server.
  if (client.try_send("try", 3) != 3) return 12;
  server.readable().await();
  auto direct = server.try_recv_from(buffer, sizeof(buffer));
  if (direct.first != 3) return 13;
  assert(std::memcmp(buffer, "try", 3) == 0);
  if (server.try_send_to("loop", 4, client_addr) != 4) return 14;
  client.readable().await();
  if (client.try_recv(buffer, sizeof(buffer)) != 4) return 15;
  assert(std::memcmp(buffer, "loop", 4) == 0);

  client.close();
  assert(!client.is_open());
  assert(client.peer_addr().is_none());
  server.close();
  return 0;
}
```

## Coroutine example (C++20)

```cpp
#include <xpp/net/udp.h>

xpp::Promise<void> receive_one(xpp::net::UdpSocket& socket) {
  char buffer[64];
  auto result = co_await socket.recv_from(buffer, sizeof(buffer));
  if (result.first > 0) {
    co_await socket.send_to(buffer, static_cast<std::size_t>(result.first), result.second);
  }
}
```

`co_await` on a Promise yields the Promise's value (`std::pair<ssize_t, SocketAddr>` here), not an unwrapped socket/result.

## Implementation notes

- **POSIX socket creation** — `bind()` creates `SOCK_DGRAM`, sets non-blocking and close-on-exec flags, calls `bind()` with the address family from `SocketAddr`, and registers with `AsyncFd`. Concrete families are IPv4 and IPv6; do not assume `AF_INET` for every `SocketAddr`.
- **DNS bind** — `bind("host:port")` first attempts `SocketAddr::parse()`. If that fails, `parse_host_port()` splits host and port before `lookup_host_port()`, which resolves the hostname and applies the requested port to every returned address. The first resulting address is bound.
- **Move, replacement, and close** — the registration lives in shared state; moving a socket leaves the source `is_open() == false`, `peer_addr() == none`, and preserves any pending operation on the destination/original state. Assigning a new `UdpSocket` closes the old registration; it cannot redirect an already-pending read. `close()` resolves pending waits with failure values rather than throwing. Moving or destroying the event loop closes registrations and rejects pending waits with `TaskCancelled`.
- **Connect success and peer retention** — `connect(SocketAddr)` performs a real `::connect()` and updates `m_peer` only on `xErrno_Ok`. A failed call returns `xErrno_SysError` and does **not** clear a peer recorded by an earlier successful call; check the return code rather than inferring success from `peer_addr().is_some()`.
