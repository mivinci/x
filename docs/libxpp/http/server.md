# Server

[← HTTP](./)

`xpp::http::serve` takes a bound [TCP listener](../net/tcp.md#tcplistener) and returns one `xpp::Promise<xpp::http::Result<void>>` for the service lifetime. Pass a `Router` to serve HTTP/1.1 and cleartext HTTP/2 on the listener's loop. Pass a router factory to use [all runtime workers](#running-on-a-runtime), or supply a set of executors to [choose the workers](#one-port-on-several-workers).

The examples use `<xpp/http/server.h>` and `<utility>`. Include `<xpp/runtime.h>` to create a runtime and `<xpp/http/client.h>` to send requests from the same file.

## Starting a service

Bind on the loop that will run the server. The C++ listener serves plain TCP over IPv4. An IPv4 literal binds immediately. A hostname requires a lookup first. Port zero asks the kernel to choose a port, which you can read from `listener.local_addr().unwrap().port()` before moving the listener. The kernel can queue connections while the listener is paused.

For HTTPS and secure WebSockets, use `ServeOptions::tls` with the worker overload or [`ServerBuilder::tls`](#server-handle-api) with the handle API. A router can serve ordinary HTTP requests, [WebSocket upgrades](websocket.md) and [server-sent events](sse.md) on the same port.

The following functions serve one route until cancellation. They convert a bind failure from `io::Error` to `xpp::http::Error` at the boundary so callers have one result type.

### C++11

```cpp
xpp::Promise<xpp::http::Result<void>> run_server() {
    return xpp::net::TcpListener::bind("127.0.0.1:8080").then(
        [](xpp::io::Result<xpp::net::TcpListener> bound)
            -> xpp::Promise<xpp::http::Result<void>> {
            if (bound.is_err()) {
                auto msg = xpp::String::from_utf8(bound.unwrap_err().message()).unwrap();
                return xpp::resolve(xpp::http::Result<void>(
                    xpp::err, xpp::http::Error(xpp::http::Error::Kind::Io, std::move(msg))));
            }
            auto app = xpp::http::Router().route("GET /health", [](xpp::http::Request) {
                return xpp::http::Response::ok("ok");
            });
            return xpp::http::serve(std::move(bound).unwrap(), std::move(app));
        });
}
```

### C++20

```cpp
xpp::Promise<xpp::http::Result<void>> run_server() {
    auto bound = co_await xpp::net::TcpListener::bind("127.0.0.1:8080");
    if (bound.is_err()) {
        auto msg = xpp::String::from_utf8(bound.unwrap_err().message()).unwrap();
        co_return xpp::http::Result<void>(
            xpp::err, xpp::http::Error(xpp::http::Error::Kind::Io, std::move(msg)));
    }
    auto app = xpp::http::Router().route("GET /health", [](xpp::http::Request) {
        return xpp::http::Response::ok("ok");
    });
    co_return co_await xpp::http::serve(std::move(bound).unwrap(), std::move(app));
}
```

At a synchronous entry point, create an `xpp::EventLoop` and an `xpp::WaitScope` and call `run_server().await()`. The C++11 version calls `bind` while building the chain. The coroutine calls it on its first poll. Both transfer the already bound socket to HTTP on the first poll of `serve`.

## Graceful shutdown

Pass a third argument of type `xpp::Promise<void>` to choose when to stop. The [complete loopback example](./#one-request-two-ways-to-read-it) sends a request and waits for the server to drain.

1. Calling `serve` moves the listener, router and optional shutdown promise into the operation. Pass an idle listener. A closed listener, an outstanding `accept()` or a first poll on the wrong loop yields an HTTP I/O error. Releasing the listener cancels a pending accept.
2. The first poll installs the router on the bound port. The same task polls the shutdown signal. A signal that is already ready can shut down the service immediately.
3. When the signal resolves, the server releases the port and closes idle connections. HTTP/1.1 finishes the admitted request and closes the connection. HTTP/2 sends GOAWAY and drains the admitted streams. A client can still finish an in-progress upload.
4. The server initiates a 1001 close on upgraded WebSockets. A pending route that attempts an upgrade during the drain receives HTTP 503. Streaming responses marked with `Response::builder().end_on_shutdown()` finish at shutdown. [SSE channels](sse.md#publishing-to-a-live-response) set this flag automatically. Ordinary response streams can keep the drain pending until their producers close.
5. The service returns `Ok` after the last HTTP connection closes, buffered writes finish and WebSocket sessions exit. Each WebSocket has its own close deadline. Use [`timeout`](../promise/timers.md) around the service for an overall deadline.

Dropping the service promise directly closes its listener and connections. This also applies before the first poll and when the operation loses a `race`. A rejected shutdown signal cancels the service and propagates its failure. A closed stream wakes its pending handler or response writer for cancellation on the owner loop. While the service is alive, a suspended handler gets a final poll to observe an interrupted upload. Once the service is cancelled, pending handlers release their operations on the next poll.

## Running on a Runtime

After [starting the runtime](../promise/executor.md#start-a-runtime), use `runtime->block_on` to bind and serve on the same loop. Passing a router factory selects the workers of the runtime driving the listener. Each worker calls the factory once and owns its router. In this C++11 example another thread holds a copy of the cancellation token and can call `stop.cancel()` to drain the server.

```cpp
#include <utility>

#include <xpp/http/error.h>
#include <xpp/http/server.h>
#include <xpp/runtime.h>
#include <xpp/string.h>

xpp::http::Result<void> server_error(const char *message) {
    auto msg = xpp::String::from_utf8(message).unwrap();
    return xpp::err(xpp::http::Error(xpp::http::Error::Kind::Io, std::move(msg)));
}

xpp::http::Result<void> run_until_stopped(xpp::sync::CancellationToken stop) {
    auto runtime = xpp::Runtime::builder().workers(2).build();
    if (!runtime) return server_error(xpp::runtime_error_message(runtime.unwrap_err()));
    return runtime->block_on([stop] {
        return xpp::net::TcpListener::bind("127.0.0.1:8080").then(
            [stop](xpp::io::Result<xpp::net::TcpListener> bound)
                -> xpp::Promise<xpp::http::Result<void>> {
                if (!bound) return xpp::resolve(server_error(bound.unwrap_err().message()));
                xpp::http::ServeOptions options;
                options.shutdown = stop.cancelled();
                return xpp::http::serve(std::move(bound).unwrap(), [] {
                    return xpp::http::Router().route("/", [](xpp::http::Request) {
                        return xpp::http::Response::ok("ready");
                    });
                }, std::move(options));
            });
    });
}
```

On a caller-driven runtime or standalone event loop the factory runs once. Passing a constructed `Router` keeps the listener, connections and handlers on the listener's loop. To control a service from a handle, use `owner.spawn(run_server)` on a selected executor. Calling `abort()` requests termination and `join()` waits for cleanup. An independent service keeps running when you drop its handle.

## One port on several workers

This C++11 function runs on a synchronous thread. It accepts connections on one loop and gives each new socket to one of four workers. The worker registers the socket, performs the TLS handshake and runs the router. Each keep-alive connection, including all its HTTP/2 streams, stays on the chosen worker. The factory builds a separate router on each worker, so a handler may own loop-local state.

```cpp
#include <cstdio>
#include <utility>

#include <xpp/event.h>
#include <xpp/http/server.h>
#include <xpp/runtime.h>

int run_https(const char *cert, const char *key, xpp::Promise<void> stop) {
    xpp::EventLoop loop;
    if (!loop) return 1;
    xpp::WaitScope scope(loop);
    auto bound = xpp::net::TcpListener::bind("127.0.0.1:0").await();
    if (bound.is_err()) return 1;
    auto listener = std::move(bound).unwrap();
    auto port = listener.local_addr().unwrap().port();

    auto runtime = xpp::Runtime::builder().workers(4).build();
    if (!runtime) return 1;
    xpp::http::ServeOptions options;
    options.tls = xpp::net::TlsConfig::server(cert, key).with_skip_verify(true);
    options.shutdown = std::move(stop);
    options.on_ready = [port] {
        std::printf("Listening on https://127.0.0.1:%u\n", static_cast<unsigned>(port));
        std::fflush(stdout);
    };
    auto service = xpp::http::serve(std::move(listener), runtime->executors(), [] {
        return xpp::http::Router().route("/", [](xpp::http::Request) {
            return xpp::http::Response::ok("ready");
        });
    }, std::move(options));
    return service.await().is_ok() ? 0 : 1;
}
```

The server above accepts clients without client certificates. Clients still verify the server certificate. For mutual TLS configure a client CA and keep verification enabled. Omit `options.tls` for cleartext HTTP. Set `options.http3 = true` to serve [HTTP/3](#http3) over UDP on the same port.

The explicit executor list can select a subset of workers or a separate pool. Bind and poll the service on the same loop, which can itself be a selected worker. Each worker gets its own copy of the `xpp::http::Callback<Router()>` factory. These copies can run concurrently. Protect shared mutable captures or exchange messages over a channel.

The listener reserves space in a worker queue before accepting a connection. It rotates among available workers and pauses when every queue is full. The first free slot lets it resume accepting from the kernel backlog. `queue_capacity` defaults to 64 pending sockets per worker and must be positive. Established connections and HTTP/2 streams use separate resources. `idle_timeout_ms` defaults to 60,000 and must fit in an `int`. Zero selects the underlying server default.

The optional `ServeOptions::on_ready` callback (`xpp::http::Callback<void()>`) runs once on the listener loop after every worker has initialized its router and TLS context. A shutdown signal ready on the first poll skips startup. On setup failure the service closes the listener and joins the workers before reporting the error. With [xpp exceptions enabled](../promise/error.md#choose-an-exception-mode), the same cleanup precedes rethrowing an exception from the factory or `on_ready`. Resolving `shutdown` releases the TCP listener, lets workers take queued sockets and [drains admitted requests](#graceful-shutdown). With HTTP/3 enabled, the UDP port stays bound through the drain. Aborting a service task also waits for request cleanup when you join it. Other services sharing the runtime can continue running.

## Routes and path parameters

Use `"METHOD /path"` to match one method or `"/path"` to match any method. Each `:name` segment supplies one `xpp::String` argument after the request. Registration checks the number of arguments. This route returns `"42 / 7"` for `GET /users/42/posts/7`.

```cpp
xpp::http::Router router;
router.route("GET /users/:id/posts/:post",
    [](xpp::http::Request, xpp::String id, xpp::String post) {
        id.push_str(xpp::String::from_utf8(" / ").unwrap());
        id.push_str(post);
        return xpp::http::Response::ok(std::move(id));
    });
```

## Handler signatures

Handlers take ownership of an `xpp::http::Request` and return one of three types.

| Return type | Behavior |
| --- | --- |
| `xpp::http::Response` | Send a response directly |
| `xpp::http::Result<xpp::http::Response>` | Send the response on success or answer 500 on error |
| `xpp::Promise<xpp::http::Result<xpp::http::Response>>` | Wait for the handler to finish, then apply the same result handling |

## Request body

Both versions of `echo` below take ownership of the request body and turn successful bytes into a response. `Result::map` preserves a body error. Register either version with `router.route("POST /echo", echo)`.

### C++11 with `.then()`

```cpp
xpp::Promise<xpp::http::Result<xpp::http::Response>> echo(xpp::http::Request req) {
    return req.into_body().bytes().then([](xpp::http::Result<xpp::Bytes> body) {
        return std::move(body).map([](xpp::Bytes bytes) {
            return xpp::http::Response::ok(std::move(bytes));
        });
    });
}
```

### C++20 with `co_await`

```cpp
xpp::Promise<xpp::http::Result<xpp::http::Response>> echo(xpp::http::Request req) {
    auto body = co_await req.into_body().bytes();
    co_return std::move(body).map([](xpp::Bytes bytes) {
        return xpp::http::Response::ok(std::move(bytes));
    });
}
```

The handler always receives a streaming body, even when the request contains zero bytes. Read it to observe EOF. If the parser finishes with at most one chunk before the handler starts, the body serves those bytes directly. A second chunk or a handler starting before EOF creates a 256-slot queue.

When the queue fills, one pending send keeps the current chunk until the reader frees a slot. HTTP/1.1 suspends reads on the connection. HTTP/2 and HTTP/3 withhold receive credit for the affected stream and keep other streams moving. Bytes already in flight may arrive together when reading resumes. An application that needs a size limit should count bytes as it reads.

Dropping the reader after an early reply lets the server discard the remaining upload and reuse the connection. If the peer disconnects before finishing, the reader reports a body error after it consumes the queued bytes. During graceful shutdown, a handler holding a request body must continue reading it or drop it so the upload can finish. See [Body](body.md) for incremental reads.

## Streaming responses

Return a response containing a channel or a [pull stream](body.md#pull-streams). The [channel examples](body.md#streaming-response-bodies) define `make_stream(group)` for C++11 and C++20. Register either with the same route.

```cpp
xpp::http::Router router;
router.route("GET /stream", [](xpp::http::Request request) {
    return xpp::http::Response::ok(make_stream(request.scope()));
});
```

The server holds the current `Bytes` chunk and passes slices of up to 16 KiB directly to the protocol writer. The writer copies each accepted slice synchronously. When a write reaches the stream or connection threshold, the server keeps the chunk and offset until the writer has room. The next chunk stays with the source. HTTP/3 counts unacknowledged response data toward its 64 KiB stream and 1 MiB connection thresholds. See [the underlying writer](../../libx/http/server.md#response-flow-control).

HTTP/1.1 uses chunked framing, so the same connection can carry later requests when keep-alive is enabled. HTTP/1.0 closes the connection at the end of the response. HTTP/2 and HTTP/3 send DATA frames and end the individual stream. Let the server select framing. An empty channel closed by its producer yields an empty response.

A body error before the first write produces a 500 response. After streaming has started, the server closes the HTTP/1 connection or resets the affected HTTP/2 or HTTP/3 stream. The client can detect an incomplete transfer. A proxy can forward `response.into_body()` directly to preserve this behavior.

### Response trailers

Use `ResponseBuilder::trailers(HeaderMap)` for known final fields, even with an
empty body. Only HTTP/2 can send [response trailers](../../libx/http/server.md#response-trailers).
On a shared route, check `request.version() == xpp::http::Version::H2` first.
The server handles rejected trailers like a body error.

For fields computed while streaming, share an `http::Trailers` handle between
the builder and the producer. Call `publish` with a `HeaderMap` before the
stream returns EOF or the channel closes. The first call succeeds and later
calls return `false`. Copies can cross threads. `get()` returns an empty map
until publication, then borrows the immutable fields.

This C++11 helper publishes the trailer when the writer pulls the last part.

```cpp
#include <utility>

#include <xpp/bytes.h>
#include <xpp/http/body.h>
#include <xpp/http/error.h>
#include <xpp/http/header.h>
#include <xpp/http/response.h>
#include <xpp/http/trailers.h>
#include <xpp/result.h>
#include <xpp/stream.h>

struct ReportPart {
  xpp::Bytes data;
  bool last;
};

xpp::http::Response report(xpp::Stream<ReportPart> parts) {
  namespace http = xpp::http;
  http::Trailers trailers;
  auto chunks = std::move(parts).map([trailers](ReportPart part) {
    if (part.last) {
      http::HeaderMap fields;
      fields.insert("x-report-status", "complete");
      trailers.publish(std::move(fields));
    }
    return http::Result<xpp::Bytes>(xpp::ok, std::move(part.data));
  });
  return http::Response::builder()
      .trailers(std::move(trailers))
      .body(http::Body::from_stream(std::move(chunks)));
}
```

## Router and middleware

An `xpp::http::Router` can dispatch a request directly or move into `xpp::http::serve`. Chaining on a temporary returns an owned router. Chaining on a named router updates it in place. `nest` matches a prefix on segment boundaries and matches the remaining segments against the nested routes. `merge` combines routes at the same level.

```cpp
xpp::http::Router users;
users.route("GET /users/:id", [](xpp::http::Request, xpp::String id) {
    return xpp::http::Response::ok(std::move(id));
});

xpp::http::Router app;
app.nest("/api", std::move(users));
auto request = xpp::http::Request::builder().url("/api/users/42").body().unwrap();
auto response = app(std::move(request)).await().unwrap();
auto text = response.text().await().unwrap();
```

The default response is 404 for a missing route. `fallback(handler)` supplies a custom response for an unmatched path. An existing path with a different method yields 405.

### Middleware

Use [`http::service_layer(policy)`](../service.md#http) to share request limits, deadlines and circuit state across routes. Each HTTP/2 or HTTP/3 request passes through the policy independently.

A layer receives a `Router::HandlerFn` and returns another handler of the same type. The first registered layer is outermost. Matching happens before middleware, so `req.param("id")` is available there. A layer can return an early response or forward the request to `next`.

In `xpp::http`, `Router::HandlerFn` is `Callback<Promise<Result<Response>>(Request)>` and `Router::LayerFn` is `Callback<HandlerFn(HandlerFn)>`. Both accept copyable lambdas and function pointers directly.

`xpp::http::Callback<Signature>` in `<xpp/http/callback.h>` owns its callable. Each copy has its own mutable captures by value. Moving leaves the source empty. Use `reset()` or assign `nullptr` to clear a callback. Check `if (callback)` before invoking an optional callback. Calling an empty one [panics](../panic.md#xpp_panic) in both modes.

These alternative layers count responses with a 200 status. The caller owns `count` and keeps it alive through all requests on the loop. Each layer passes errors through to the caller.

```cpp
xpp::http::Router::LayerFn count_ok(unsigned &count) {
    return [&count](xpp::http::Router::HandlerFn next) -> xpp::http::Router::HandlerFn {
        return [next, &count](xpp::http::Request req) {
            return next(std::move(req)).then(
                [&count](xpp::http::Result<xpp::http::Response> result) {
                    if (result.is_ok() && result.unwrap().status_code() == 200) ++count;
                    return result;
                });
        };
    };
}
```

The C++20 variant uses `co_await` on the same downstream operation.

```cpp
xpp::http::Router::LayerFn count_ok(unsigned &count) {
    return [&count](xpp::http::Router::HandlerFn next) -> xpp::http::Router::HandlerFn {
        return [next, &count](xpp::http::Request req)
            -> xpp::Promise<xpp::http::Result<xpp::http::Response>> {
            auto result = co_await next(std::move(req));
            if (result.is_ok() && result.unwrap().status_code() == 200) ++count;
            co_return result;
        };
    };
}
```

Register the layer with `app.layer(count_ok(count))` before dispatching. A nested router retains its own layers inside those of its parent. The dispatched promise keeps the invoked handler and middleware alive until the child operation completes or is dropped. Capture application data by value when it needs the same lifetime.

## Tracing

Start the server under a [distributed subscriber](../tracing.md#distributed-tracing). Each HTTP request gets its own `http.server` span through response completion or cancellation. The span records the method and matched route pattern, keeping raw paths and queries out of the automatic fields. Requests sent by the handler inherit its context. [gRPC routes](../grpc.md#tracing) use `grpc.server`.

Use the default `xpp::tracing::RemoteParent::Continue` only for trusted callers. A missing, malformed or repeated `traceparent` starts a fresh trace and discards `tracestate`. With one valid parent, the server combines `tracestate` lines in order. It keeps the parent even if the state is invalid or exceeds 512 bytes or 32 members, in which case it drops the state.

At public ingress use `.distributed("gateway", xpp::tracing::RemoteParent::Restart)` to start a new trace and sample locally. The handler still sees the original request headers.

## Handler execution

Unrecognized method tokens and invalid request text produce a 400 response before route dispatch. Each request gets its own [task group](../promise/structured.md#joining-a-subtree) on the server loop. A pending handler lets other requests make progress. Return a promise or use `co_await` inside a handler. A blocking `.await()` there is fatal by default and throws `xpp::BlockingAwaitError` with xpp exceptions enabled.

Call `request.scope()` in the server handler to obtain the request's `xpp::task::Scope`. Submit owned computation with `group.spawn(fn, input)` and loop-bound work with `group.spawn_local(fn, input)`. Capture the group by value for later submissions by children. Calling `request.scope()` on a client-built request or from an unrelated task is fatal by default and throws `std::logic_error` with xpp exceptions enabled.

With `http::serve`, a disconnect cancels the request subtree. A [Server handle](#server-handle-api) lets a started handler finish and discards its reply after a disconnect. An independent `xpp::spawn` has its own lifetime. Dropping a scoped child's handle or calling `detach()` keeps it in the request group.

The server waits for a handler's children before sending a buffered response. A streaming response can send chunks while its producer runs. An unhandled child failure stops that request's group. Before the first write the server can answer 500. After it, the server aborts that HTTP/1 connection or the affected HTTP/2 or HTTP/3 stream. Other request groups keep running.

Return `Err` from a handler to send a 500 response. In the default mode, catch any exceptions inside callbacks. With [xpp exceptions enabled](../promise/error.md#choose-an-exception-mode), the server also answers 500 for uncaught handler or middleware exceptions before a response, including after suspension in `.then()` or `co_await`. A standalone `Router` leaves exception handling to its caller.

### Parallel HTTP/2 handlers

Several streams can share one HTTP/2 connection. The worker that owns the
socket runs the router, middleware, header compression, flow control and
response writer. Wrap a handler in `http::dispatch` to let the runtime poll
it on another worker. The handler takes an owned `Request` by value.

```cpp
#include <utility>

#include <xpp/http/dispatch.h>
#include <xpp/http/server.h>

xpp::http::Router compute_routes(xpp::http::Response (*compute)(xpp::http::Request)) {
  namespace http = xpp::http;
  return http::Router()
      .route("POST /compute", http::dispatch(compute))
      .route("GET /ping", [](http::Request) { return http::Response::ok("pong"); });
}
```

| Mode | Execution |
| --- | --- |
| `Dispatch::Local` | Run on the connection worker. |
| `Dispatch::Parallel` | Submit each eligible request as a child of its request task. |
| `Dispatch::Adaptive` | The default for wrapped routes. Submit an expensive handler when another stream is active on the same connection. |

Eligibility requires an HTTP/2 server request in a runtime with at least two
workers. Other requests execute locally. Adaptive mode times the factory and
individual polls, excluding suspended time. A poll of at least 20 µs marks the
route expensive. Each completed request whose longest poll was below 5 µs
reduces the score by one, from a maximum of 16 to zero. Copies of a wrapped
handler share the estimate.

Use owned captures that can move across workers. A handler can resume on a
different worker after suspension. Keep loop-bound resources in local routes
or middleware. The optional `xpp-check` tool checks the handler and its
captures at this boundary.

A dispatched handler can use `request.scope()` to start children. The
connection starts reading a streaming reply as soon as the handler publishes
it, so a producer can keep sending through a capacity-one channel. Dropping
the pending reply aborts the handler. The request waits for child cleanup.

## Server handle API

Use `xpp::http::Server::builder()` for an explicit server handle. Create it under an active `xpp::WaitScope`.

```cpp
auto server = xpp::http::Server::builder()
    .route("GET /users/:id", [](xpp::http::Request, xpp::String id) {
        return xpp::http::Response::ok(std::move(id));
    })
    .route("/health", [](xpp::http::Request) { return xpp::http::Response::ok("ok"); })
    .idle_timeout(30000)
    .bind("127.0.0.1", 0)
    .build().unwrap();

auto running = server.serve();
uint16_t port = server.port();
```

`bind` records the address and `build` creates a server bound to the current event loop. The idle timeout is in milliseconds. A value of zero selects the libx default of 60 seconds.

Call `serve()` once on that loop. It binds and listens immediately. Port zero requests a kernel-assigned port, available through `port()` after successful startup. A failed or repeated listen produces an error in the returned `xpp::Promise<xpp::http::Result<void>>`. A successful call leaves that promise pending while the loop processes connections.

The `Server` owns the listener and active connections. To [drain](#graceful-shutdown) an active server, call `shutdown()` on its loop. In `main()`, check the immediate result and await the original `serve()` promise for completion.

```cpp
if (!server.shutdown()) return 1;
return running.await() ? 0 : 1;
```

Call `shutdown()` once while `serve()` is active. A call before startup, after the stop notification or during an existing shutdown returns an I/O error. `stop()` signals the waiter immediately. The listener can still accept requests while the server lives and its loop runs. Destroying the server closes the listener and active connections and signals any outstanding waiter. It can interrupt a response. A handler already running may finish later, at which point the server discards the response to a closed stream. If the owner loop shuts down first, [`std::move(running).into_result().await()`](./#error-handling) reports `xpp::AsyncError::Cancelled` for the pending notification.

For a TLS listener, move a [server configuration](../net/tls.md) into the builder. This example presents a server certificate and allows clients to connect without a client certificate. Clients verify the server certificate using their configured trust roots.

```cpp
auto tls = xpp::net::TlsConfig::server("cert.pem", "key.pem").with_skip_verify(true);
auto secure = xpp::http::Server::builder()
    .bind("127.0.0.1", 0)
    .tls(std::move(tls))
    .route("GET /health", [](xpp::http::Request) { return xpp::http::Response::ok("ok"); })
    .build().unwrap();
auto serving = secure.serve();
```

## HTTP/3

Enable [QUIC](../../libx/quic.md#build) and the HTTP/3 server together. Install nghttp3 1.12 or newer with its pkg-config file. The example takes a PEM certificate and key, followed by an optional port. Use a certificate valid for `127.0.0.1` and a curl build with HTTP/3 support.

```sh
cmake -S . -B build-h3 -DX_QUIC=ON -DX_HTTP3=ON -DX_TLS_BACKEND=openssl
cmake --build build-h3 --target xpp_http3
build-h3/libxpp/xpp_http3 cert.pem key.pem 8443
```

In a second terminal, use the issuing CA to verify the server. The first request shows the `Alt-Svc` header. The second streams the upload back through `/echo` and prints the negotiated version.

```sh
curl --http2 --cacert ca.pem -i https://127.0.0.1:8443/
curl --http3-only --cacert ca.pem --data-binary 'hello' -w '\nHTTP/%{http_version}\n' https://127.0.0.1:8443/echo
```

Use `xpp::http::Server::supports_http3()` to check this build. Add `.http3()` to a TLS server builder to share one router, middleware stack and body API across HTTP/1.1, HTTP/2 and HTTP/3. Inside a handler, `request.version()` reports the negotiated protocol.

```cpp
auto built = xpp::http::Server::builder()
    .bind("127.0.0.1", 0)
    .tls(xpp::net::TlsConfig::server("cert.pem", "key.pem"))
    .http3()
    .route("POST /echo", [](xpp::http::Request request) {
        return xpp::http::Response::ok(request.into_body());
    })
    .build();
if (!built) return 1;
auto server = std::move(built).unwrap();
auto running = server.serve();
if (!server.port()) return 1;
```

`build()` checks the backend and TLS credentials. `serve()` binds TCP first, then UDP on the same IPv4 address and port. Port zero lets TCP choose the number. A failure releases the pair and resolves `running` with an error. `server.port()` returns zero until the first successful bind and remembers that port after shutdown. The TCP listener advertises the bound UDP port on HTTPS responses unless a handler sets its own `Alt-Svc`. The overload taking a prebuilt router serves TCP. WebSocket upgrades use HTTP/1.1.

To use several workers, pass a router factory to [`http::serve`](#running-on-a-runtime)
and set both `options.tls` and `options.http3 = true`. The UDP socket binds the
TCP listener's actual address and port. Missing TLS configuration or HTTP/3
support yields `Error::Kind::Protocol`. If another process owns the UDP port,
startup returns an I/O error and releases the TCP listener. The readiness
callback runs after all workers have joined the
[QUIC dispatcher](../../libx/quic.md#one-port-on-several-workers).

`queue_capacity` gives each worker that many inbound and outbound datagram
slots in addition to its TCP queue. A connection's streams and new connection
IDs stay on the same worker. Shutdown stops new sessions and keeps routing
established ones until all workers finish. Await service completion before
rebinding the UDP port.

The paired listeners use server authentication by default. To require a client certificate on both transports, pass the client CA as the third argument of `TlsConfig::server` and keep peer verification enabled. TCP uses the selected TLS backend. QUIC uses TLS 1.3 through OpenSSL.

`shutdown()` stops advertising HTTP/3 and admitting new connections. The server sends GOAWAY, keeps the UDP socket active for admitted requests and closes remaining HTTP/3 sessions after five seconds. Await `running` for the drain result. The same build option enables the [HTTP/3 client](client.md#http3).

## Related

- [Body](body.md)
- [Client](client.md)
- [Reverse proxy](proxy.md)
- [WebSockets](websocket.md)
- [Server-sent events](sse.md)
- [Executors and tasks](../promise/executor.md)
- [libx HTTP Server (C API)](../../libx/http/server.md)
