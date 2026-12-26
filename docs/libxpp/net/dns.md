# DNS

## Introduction

`xpp::net::lookup_host()` wraps libx's asynchronous DNS resolver and returns a `Promise<io::Result<Vec<SocketAddr>>>`. A successful lookup contains at least one IPv4 or IPv6 address. Each address has port zero.

Include `<xpp/net/dns.h>` and `<xpp/event.h>`. The promise is C++11-compatible; `co_await` requires C++20. Call `.await()` only from synchronous top-level code on an entered loop or from a separate `xpp::fiber`.

## Hostnames and ports

`lookup_host(const char *)` takes a NUL-terminated hostname. The resolver copies it during submission. For a numeric address with a port, try [`SocketAddr::parse()`](./#address-input) first.

`xpp::net::parse_host_port("example.com:443")` splits at the last colon and returns `io::Result<HostPort>`. For a successful value `hp`, `hp.first` owns the original hostname bytes in an `xpp::CString` and `hp.second` holds the `uint16_t` port. Pass `hp.first.c_str()` to `lookup_host()` while `hp` is alive. The parser requires a nonempty host and a decimal port from 0 through 65535. Invalid input yields `ErrorKind::InvalidInput`.

## Example — `.await()` (C++11)

```cpp
#include <cstdio>

#include <xpp/event.h>
#include <xpp/net/dns.h>

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  auto result = xpp::net::lookup_host("127.0.0.1").await();
  if (result.is_err()) {
    std::fprintf(stderr, "%s\n", result.unwrap_err().message());
    return 2;
  }
  for (const auto &addr : result.unwrap()) {
    auto text = addr.to_string();
    std::fwrite(text.as_bytes().data(), 1, text.len(), stdout);
    std::putchar('\n');
  }
  return 0;
}
```

## Example — `co_await` (C++20)

```cpp
#include <cstdio>

#include <xpp/event.h>
#include <xpp/net/dns.h>

xpp::Promise<xpp::io::Result<void>> resolve_print(const char *hostname) {
  auto result = co_await xpp::net::lookup_host(hostname);
  if (result.is_err()) co_return xpp::err(result.unwrap_err());
  for (const auto &addr : result.unwrap()) {
    auto text = addr.to_string();
    std::fwrite(text.as_bytes().data(), 1, text.len(), stdout);
    std::putchar('\n');
  }
  co_return xpp::ok;
}

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);
  return resolve_print("127.0.0.1").await().is_ok() ? 0 : 2;
}
```

## Results and cancellation

| Condition | Outcome |
| --- | --- |
| Successful resolution | `Ok(Vec<SocketAddr>)` with at least one address |
| Null or empty hostname | `Err` with `ErrorKind::InvalidInput` |
| Missing current event loop | `Err` with `raw_xerrno() == xErrno_InvalidContext` |
| libx declines submission after validation | `Err` with `raw_xerrno() == xErrno_SysError` |
| Resolver reports an error | `Err` preserving the libx code in `raw_xerrno()` |
| Resolver returns no usable IP addresses | `Err` with `ErrorKind::HostNotFound` |
| Owning loop destroyed during lookup | `.into_result()` reports `Err(xpp::AsyncError::Cancelled)` |

`xErrno_DnsNotFound`, `xErrno_DnsTempFail` and `xErrno_DnsError` map to `ErrorKind::HostNotFound`. Use `raw_xerrno()` to distinguish them. Hostname binds on `TcpListener` and `UdpSocket` propagate the lookup error and apply the requested port to every successful candidate.

Use [`.into_result()`](../promise/error.md#handle-a-runtime-failure) before awaiting if cancellation is expected. The outer result reports runtime failures. A DNS error such as `HostNotFound` stays in the inner `io::Result<Vec<SocketAddr>>`. A direct `.await()` on a cancelled lookup is fatal by default and throws `xpp::TaskCancelled` with xpp exceptions enabled.

This C++11 caller treats cancellation as a normal shutdown.

```cpp
#include <xpp/event.h>
#include <xpp/net/dns.h>
#include <xpp/promise/error.h>

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);
  auto outcome = xpp::net::lookup_host("127.0.0.1").into_result().await();
  if (outcome.is_err())
    return outcome.unwrap_err() == xpp::AsyncError::Cancelled ? 0 : 2;
  return outcome.unwrap().is_ok() ? 0 : 3;
}
```

## Usage Examples

Set the service port before connecting. These examples bind an IPv4 listener to an available local port and use that port on the resolved address. For an address that already includes a port, `TcpStream::connect("host:port")` handles resolution and port assignment.

### Resolve and connect — `.await()` (C++11)

```cpp
#include <utility>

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
  auto result = xpp::net::lookup_host("127.0.0.1").await();
  if (result.is_err()) return 3;
  auto &addrs = result.unwrap();
  if (!addrs[0].is_ipv4()) return 3;
  addrs[0].as_v4().set_port(listener.local_addr().unwrap().port());
  auto incoming = listener.accept();
  auto conn_r = xpp::net::TcpStream::connect(addrs[0]).await();
  if (conn_r.is_err()) return 4;
  return incoming.await().is_ok() ? 0 : 5;
}
```

`TcpStream::connect()` returns `Promise<io::Result<TcpStream>>`; check `conn_r.is_err()` or unwrap a successful `io::Result`.

### Resolve and connect — `co_await` (C++20)

```cpp
#include <cstdio>
#include <utility>

#include <xpp/event.h>
#include <xpp/net/dns.h>
#include <xpp/net/tcp.h>

xpp::Promise<xpp::io::Result<void>> connect_local() {
  auto bound = co_await xpp::net::TcpListener::bind("127.0.0.1:0");
  if (bound.is_err()) co_return xpp::err(bound.unwrap_err());
  auto listener = std::move(bound).unwrap();
  auto result = co_await xpp::net::lookup_host("127.0.0.1");
  if (result.is_err()) co_return xpp::err(result.unwrap_err());
  auto &addrs = result.unwrap();
  if (!addrs[0].is_ipv4())
    co_return xpp::err(xpp::io::Error(xpp::io::ErrorKind::HostNotFound));
  addrs[0].as_v4().set_port(listener.local_addr().unwrap().port());
  auto incoming = listener.accept();
  auto conn_r = co_await xpp::net::TcpStream::connect(addrs[0]);
  if (conn_r.is_err()) co_return xpp::err(conn_r.unwrap_err());
  auto accepted = co_await std::move(incoming);
  if (accepted.is_err()) co_return xpp::err(accepted.unwrap_err());
  co_return xpp::ok;
}

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);
  if (connect_local().await().is_err()) return 2;
  std::printf("connect finished\n");
  return 0;
}
```

Drive the coroutine with `.await()` at synchronous top level inside a `WaitScope`, or from a separate `xpp::fiber`.

### Chain a connection after resolution in C++11

`and_then` calls the continuation with the addresses on success. On failure the chain forwards the DNS error to `conn_p`.

```cpp
#include <utility>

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
          .and_then([port](xpp::Vec<xpp::net::SocketAddr> addrs) {
            if (!addrs[0].is_ipv4()) {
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
  return incoming.await().is_ok() ? 0 : 5;
}
```

### Concurrent multi-host resolution — `co_await` with `xpp::all` (C++20)

```cpp
#include <cstdio>
#include <utility>

#include <xpp/event.h>
#include <xpp/net/dns.h>
#include <xpp/promise.h>
#include <xpp/tuple.h>

xpp::Promise<xpp::io::Result<void>> resolve_pair() {
  auto a = xpp::net::lookup_host("127.0.0.1");
  auto b = xpp::net::lookup_host("::1");
  auto pair = co_await xpp::all(std::move(a), std::move(b));
  const auto &[v4, v6] = pair;
  if (v4.is_err()) co_return xpp::err(v4.unwrap_err());
  if (v6.is_err()) co_return xpp::err(v6.unwrap_err());
  std::printf("IPv4 addresses %zu, IPv6 addresses %zu\n",
              v4.unwrap().size(), v6.unwrap().size());
  co_return xpp::ok;
}

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);
  return resolve_pair().await().is_ok() ? 0 : 2;
}
```

Drive the coroutine with `.await()` at synchronous top level inside a `WaitScope`, or from a separate `xpp::fiber`.

`xpp::all()` collects each lookup result in a `xpp::Tuple`. Check both results before accessing their vectors.

## Request lifetime

`LookupHostAdapter` submits `xDnsResolveManaged()` immediately. After successful submission, the owning loop retains a reference to the request until completion or cancellation. Both callbacks clear the borrowed query handle before libx releases it.

Dropping a pending promise on its owning loop requests cancellation through `xDnsCancel()`. Dropping it on another loop is safe because the original loop retains the request and the resolver holds a weak reference to the consumer. The completion callback releases the C result even when the consumer has gone away.
