# Reverse proxy

`xpp::http::ReverseProxy` accepts an HTTP request and returns a
`Promise<http::Result<Response>>`. A copy shares the upstream connection pool,
the load-balancing state and the in-flight counters. Build it once outside
the router factory to share those resources across workers.

## Serve a pool of origins

This C++11 function takes a bound listener and the caller's shutdown signal.
Call it on the loop that bound the listener. Each worker creates its own router.
The health route responds locally. The fallback shares one concurrency limit
across both origins.

```cpp
#include <utility>

#include <xpp/http/client.h>
#include <xpp/http/proxy.h>
#include <xpp/http/server.h>
#include <xpp/http/service.h>
#include <xpp/service.h>

xpp::Promise<xpp::http::Result<void>> serve_proxy(
    xpp::net::TcpListener listener, xpp::http::ServeOptions options) {
  namespace http = xpp::http;
  auto client = http::Client::builder()
      .proxy("")
      .timeout(30000)
      .max_connections(256)
      .max_connections_per_origin(128)
      .build();
  if (!client)
    return xpp::resolve(http::Result<void>(xpp::err, std::move(client).unwrap_err()));

  auto built = http::ReverseProxy::builder()
      .upstream("http://127.0.0.1:8001")
      .upstream("http://127.0.0.1:8002")
      .balance(http::Balance::LeastRequests)
      .client(std::move(client).unwrap())
      .build();
  if (!built)
    return xpp::resolve(http::Result<void>(xpp::err, std::move(built).unwrap_err()));

  auto endpoint = xpp::service(std::move(built).unwrap())
      .concurrency_limit(128).buffer(256).timeout(30000);
  auto forward = http::streaming_service_handler(std::move(endpoint));
  return http::serve(std::move(listener), [forward] {
    return http::Router()
        .route("GET /health", [](http::Request) { return http::Response::ok("ok"); })
        .fallback(forward);
  }, std::move(options));
}
```

Supply an HTTP or HTTPS origin with an optional trailing slash. The incoming
request provides the path and query. The builder rejects credentials, path
prefixes, queries, fragments, invalid ports, zero weights and an empty pool.
The default client connects directly. Supply a [Client](client.md) to configure
outbound TLS, connection limits, timeouts and default headers. Configure
inbound TLS and [HTTP/3](server.md#http3) in `ServeOptions`.

## Load balancing

| Policy | Selection |
| --- | --- |
| `LeastRequests` (default) | Sample two distinct origins uniformly and use the one with fewer outstanding requests. Ties favor the first draw. |
| `RoundRobin` | Advance one shared cursor through the origins in order. |
| `WeightedRoundRobin` | Advance through a precomputed cycle. Pass a positive integer as the second argument of `upstream`. |

Weighted selection reduces weights by their greatest common divisor and
interleaves each origin's turns. Weights of 2 and 1 give A, B, A per cycle.
A cycle can contain up to 65,536 turns. Each policy takes constant time to
choose an origin after construction.

An outstanding request counts from submission until the response body is
consumed, fails or is dropped. This keeps a slow download visible to the next
load sample. The [streaming service adapter](../service.md#http) also keeps
the concurrency permit while the response streams. In this example 128 calls
can run, another 256 can wait, and the next receives 503. The service deadline
covers the queue and handler. The client timeout also covers the upstream
transfer. A caller dropping the send or unread body requests cancellation
on the upstream loop.

## Forwarding behavior

- The proxy forwards the method and original path, including escapes, dot
  segments, repeated slashes and query order. It accepts origin-form targets
  beginning with `/`. Invalid targets receive 400 and CONNECT receives 405.
- Each hop chooses its own authority and message framing. The proxy removes
  connection-specific headers, fields named by any `Connection` header,
  proxy authentication headers and `Alt-Svc`. Repeated end-to-end fields
  such as `Set-Cookie` retain their order. HTTP/2 clients also receive the
  upstream HTTP/2 [response trailers](server.md#response-trailers). For other
  downstream protocols the proxy forwards the body and omits the final fields.
- With [distributed tracing](server.md#tracing), the [upstream client](client.md#tracing)
  replaces incoming and default trace headers with its own child span's
  context. Use `xpp::tracing::RemoteParent::Restart` at a public proxy to
  start a fresh trace for each request.
- A single complete chunk can pass directly as a buffered body. Live uploads
  and downloads retain [streaming backpressure](body.md#streaming-response-bodies).
  A slow downstream writer stops pulling chunks and the bounded upstream
  reader eventually pauses its transport.
- The downstream client receives upstream statuses, redirects and response
  bodies. A submission failure yields 502 and a timeout before headers yields
  504. The router sees these gateway responses as completed HTTP calls.
  A transfer error after writing begins [aborts the affected stream](server.md#streaming-responses).

## Run the example

Build the example at the repository root. Supply the first origin and the
listening port before any optional arguments. The first origin may also be a
loopback port number. Port zero asks the OS for a free port.

```sh
cmake --build build --target xpp_stream_proxy
build/libxpp/xpp_stream_proxy 8001 8080 --workers 4 --upstream http://127.0.0.1:8002
```

Use `--cert cert.pem --key key.pem` for HTTPS and add `--http3` for HTTP/3
on the same port. Use `--ca ca.pem` to trust an upstream CA. SIGINT and
SIGTERM stop admission and start [graceful shutdown](server.md#graceful-shutdown).
