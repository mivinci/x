# DNS

## Introduction

`xpp::net::lookup_host()` wraps libx's asynchronous DNS resolver and returns a `Promise<Vec<SocketAddr>>`. It resolves to an empty `Vec` on lookup errors or when the hostname cannot be submitted.

Include `<xpp/net/dns.h>` and `<xpp/event.h>`. The promise is C++11-compatible; `co_await` requires C++20. Call `.await()` only from synchronous top-level code on an entered loop or from a separate `xpp::fiber`.

## Example — `.await()` (C++11)

```cpp
#include <cstdio>

#include <xpp/event.h>
#include <xpp/net/dns.h>

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  auto addrs = xpp::net::lookup_host("127.0.0.1").await();
  for (const auto &addr : addrs) {
    std::printf("%s\n", addr.to_string().c_str());
  }
  return 0;
}
```

## Example — `co_await` (C++20)

```cpp
#include <cstdio>

#include <xpp/event.h>
#include <xpp/net/dns.h>

xpp::Promise<void> resolve_print(const char *hostname) {
  auto addrs = co_await xpp::net::lookup_host(hostname);
  for (const auto &addr : addrs) {
    std::printf("%s\n", addr.to_string().c_str());
  }
}

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);
  resolve_print("127.0.0.1").await();
  return 0;
}
```

## API Reference

| Function | Returns | Description |
| --- | --- | --- |
| `lookup_host(const char *hostname)` | `Promise<Vec<SocketAddr>>` | Async DNS resolution |

The resolved `Vec` is empty on failure (invalid hostname, DNS error, allocation failure, cancellation, or loop shutdown).

## How it works

`lookup_host()` creates a loop-bound promise with `LookupHostAdapter`. The adapter submits `xDnsResolveManaged()` in its constructor and calls `xDnsCancel()` when the promise is dropped on the owning loop while the query is still pending. If submission fails, the promise settles immediately with an empty `Vec`. Otherwise, the loop retains the pending request and cancellation callback until completion, cancellation, or loop destruction, so the returned promise may be dropped independently of the loop. A completion or cancellation resolves the promise with an empty `Vec` if no addresses are available.

## Usage Examples

`lookup_host()` resolves a host without a service, so each address has port zero. Set the service port before connecting. These examples bind an IPv4 listener to an available local port and use that port on the resolved address. For an address that already includes a port, `TcpStream::connect("host:port")` handles resolution and port assignment.

### Resolve and connect — `.await()` (C++11)

```cpp
#include <xpp/event.h>
#include <xpp/net/dns.h>
#include <xpp/net/tcp.h>

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  auto bound = xpp::net::TcpListener::bind("127.0.0.1:0").await();
  if (bound.is_err()) return 2;
  auto listener = std::move(bound).unwrap();
  auto addrs = xpp::net::lookup_host("127.0.0.1").await();
  if (addrs.empty() || !addrs[0].is_ipv4()) return 3;
  addrs[0].as_v4().set_port(listener.local_addr().unwrap().port());
  auto incoming = listener.accept();
  auto conn_r = xpp::net::TcpStream::connect(addrs[0]).await();
  if (conn_r.is_err()) return 4;
  incoming.await();
  return 0;
}
```

`TcpStream::connect()` returns `Promise<io::Result<TcpStream>>`; check `conn_r.is_err()` or unwrap a successful `io::Result`.

### Resolve and connect — `co_await` (C++20)

```cpp
#include <cstdio>

#include <xpp/event.h>
#include <xpp/net/dns.h>
#include <xpp/net/tcp.h>

xpp::Promise<bool> connect_local() {
  auto bound = co_await xpp::net::TcpListener::bind("127.0.0.1:0");
  if (bound.is_err()) co_return false;
  auto listener = std::move(bound).unwrap();
  auto addrs = co_await xpp::net::lookup_host("127.0.0.1");
  if (addrs.empty() || !addrs[0].is_ipv4()) co_return false;
  addrs[0].as_v4().set_port(listener.local_addr().unwrap().port());
  auto incoming = listener.accept();
  auto conn_r = co_await xpp::net::TcpStream::connect(addrs[0]);
  if (conn_r.is_err()) co_return false;
  co_await std::move(incoming);
  co_return true;
}

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);
  if (!connect_local().await()) return 2;
  std::printf("connect finished\n");
  return 0;
}
```

Drive the coroutine with `.await()` at synchronous top level inside a `WaitScope`, or from a separate `xpp::fiber`.

### Chain a connection after resolution in C++11

```cpp
#include <xpp/event.h>
#include <xpp/net/dns.h>
#include <xpp/net/tcp.h>

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  auto bound = xpp::net::TcpListener::bind("127.0.0.1:0").await();
  if (bound.is_err()) return 2;
  auto listener = std::move(bound).unwrap();
  auto port = listener.local_addr().unwrap().port();
  auto incoming = listener.accept();
  auto conn_p =
      xpp::net::lookup_host("127.0.0.1")
          .then([port](xpp::Vec<xpp::net::SocketAddr> addrs) {
            if (addrs.empty() || !addrs[0].is_ipv4()) {
              return xpp::resolve(
                  xpp::io::Result<xpp::net::TcpStream>(
                      xpp::err,
                      xpp::io::Error::from_kind(xpp::io::ErrorKind::HostNotFound)));
            }
            addrs[0].as_v4().set_port(port);
            return xpp::net::TcpStream::connect(addrs[0]);
          });
  auto conn_r = conn_p.await();
  if (conn_r.is_err()) return 3;
  incoming.await();
  return 0;
}
```

### Concurrent multi-host resolution — `co_await` with `xpp::all` (C++20)

```cpp
#include <cstdio>
#include <tuple>

#include <xpp/event.h>
#include <xpp/net/dns.h>
#include <xpp/promise_combinators.h>

xpp::Promise<void> resolve_pair() {
  auto a = xpp::net::lookup_host("127.0.0.1");
  auto b = xpp::net::lookup_host("::1");
  auto pair = co_await xpp::all(std::move(a), std::move(b));
  std::printf("127.0.0.1: %zu addrs, ::1: %zu addrs\n",
              std::get<0>(pair).size(), std::get<1>(pair).size());
}

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);
  resolve_pair().await();
  std::printf("resolution finished\n");
  return 0;
}
```

Drive the coroutine with `.await()` at synchronous top level inside a `WaitScope`, or from a separate `xpp::fiber`.

`xpp::all()` collects heterogeneous results into a `std::tuple`; use `std::get` (or C++17 structured bindings).

## Implementation Notes

- **Empty vector on error** — `LookupHostAdapter` consumes `xDnsResult` and resolves with an empty `Vec` unless `result->error == xErrno_Ok`. It never rejects for lookup errors.
- **Explicit lifetime** — `xDnsResolveManaged()` guarantees one completion or cancellation path. Dropping the `Promise` attempts to cancel the query when its owning loop is current; dropping it from another loop is safe, and the original loop still owns the request until completion, cancellation, or destruction.
- **Loop binding** — construct `WaitScope` before calling `lookup_host`, and let it leave before destroying the loop. Use `.await()` only at synchronous top level or in a separate `xpp::fiber`, never in an event-loop callback or promise continuation.
- **No `std::vector`** — `lookup_host()` resolves to `xpp::Vec<xpp::net::SocketAddr>`, not `std::vector`.
