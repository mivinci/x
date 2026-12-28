# xpp::http

[Client](client.md) sends requests, [xpp::http::serve](server.md) dispatches them through a router, and [Body](body.md) carries bytes in either direction. These header-only bindings use the current libx event loop. Requests, responses and whole-body helpers return `xpp::Promise<xpp::http::Result<T>>`. A streaming body also implements the [I/O reader](../io/) contract through `read()`.

For a two-way session, return a [WebSocket upgrade](websocket.md) from a route. For one-way updates over HTTP, publish [server-sent events](sse.md). Both clients expose a [Stream](../stream.md) with one owned item per pull.

## One request, two ways to read it

The C++11 program below starts a local server on a kernel-assigned port, fetches a path parameter and checks the text returned by the handler. The caller submits the GET before passing its promise to `read_text`. [`and_then`](../promise/then.md#chain-operations-on-one-branch-of-a-result) forwards a request error or waits for the text of a successful response.

```cpp
#include <cstdio>
#include <utility>

#include <xpp/http/client.h>
#include <xpp/http/server.h>

xpp::Promise<xpp::http::Result<xpp::String>> read_text(
    xpp::Promise<xpp::http::Result<xpp::http::Response>> request) {
    return request.and_then([](xpp::http::Response response) { return response.text(); });
}

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto bound = xpp::net::TcpListener::bind("127.0.0.1:0").await();
    if (bound.is_err()) return 1;
    auto listener = std::move(bound).unwrap();
    auto port = listener.local_addr().unwrap().port();
    auto app = xpp::http::Router().route("GET /users/:id", [](xpp::http::Request, xpp::String id) {
        return xpp::http::Response::ok(std::move(id));
    });
    auto stop = xpp::async<void>();
    auto running = xpp::spawn_local(
        [](xpp::net::TcpListener listener, xpp::http::Router app, xpp::Promise<void> stop) {
            return xpp::http::serve(std::move(listener), std::move(app), std::move(stop));
        }, std::move(listener), std::move(app), std::move(stop.first));

    auto client = xpp::http::Client::builder().timeout(5000).build();
    if (client.is_err()) return 1;
    char url[64];
    std::snprintf(url, sizeof(url), "http://127.0.0.1:%u/users/42",
                  static_cast<unsigned>(port));
    auto text = read_text(client.unwrap().get(url)).await();

    stop.second.resolve();
    if (running.join().await().is_err()) return 1;
    return text.is_ok() && text.unwrap() == "42" ? 0 : 1;
}
```

In C++20, replace just the `read_text` function. The signature, call site and error handling stay the same. The coroutine owns its input and starts on the first poll.

```cpp
xpp::Promise<xpp::http::Result<xpp::String>> read_text(
    xpp::Promise<xpp::http::Result<xpp::http::Response>> request) {
    auto response = co_await std::move(request);
    if (response.is_err())
        co_return xpp::err(std::move(response).unwrap_err());
    co_return co_await response.unwrap().text();
}
```

`.await()` drives the loop at the synchronous entry point. Inside a handler or ordinary task, return a promise or use `co_await`. See [Waiting for a promise](../promise/await.md).

## When operations start and finish

| Operation | Starts | Completes |
| --- | --- | --- |
| `TcpListener::bind(addr)` | Binds an IPv4 address during the call or resolves a hostname first | Returns `io::Result<TcpListener>` |
| `xpp::http::serve(listener, app)` | Takes ownership during the call and accepts on first poll | Runs until cancellation or returns a startup error |
| `xpp::http::serve(listener, app, shutdown)` | Takes ownership during the call and accepts on first poll | Returns `xpp::http::Result<void>` after draining, or a startup error |
| `server.serve()` (handle API) | Binds and listens during the call | Reports a listen error or completes after `shutdown()` drains, `stop()` signals or the server is destroyed |
| `client.send(request)` | Submits the request during the call | Publishes a response on the first body chunk, at completion for a bodyless response, or reports an error |
| `body.read(buf, len)` | Reads on the first poll | Returns `io::Result<size_t>` with a byte count, `Ok(0)` at EOF for a nonempty buffer, or a transfer error |
| `body.bytes()` or `body.text()` | Takes ownership immediately and polls a live stream on demand | Returns the accumulated body or a read or decoding error |

The example starts an independent task and keeps the shutdown resolver. Resolving it stops new connections and gives active requests time to finish. Dropping the handle releases access to the result while the service keeps running. For details about direct cancellation and the handle API, see [Server](server.md).

Keep the client alive through the transfer. The send promise owns cancellation until it delivers the response. The body then owns cancellation. Dropping either owner during a transfer schedules cancellation on the client loop. A fully buffered response can outlive the client.

## Error handling

By default, HTTP statuses from 400 through 599 produce `Error::Kind::Protocol` with a status code. Set [`error_for_status(false)`](client.md#status-handling) to read or forward these responses. A request can succeed initially and then fail while reading its body. Check both results.

Use [`.into_result()`](../promise/error.md#handle-a-runtime-failure) to handle runtime failures in either mode. For example, `client.get(url).into_result().await()` reports cancellation as `xpp::AsyncError::Cancelled` in the outer result. The inner `http::Result<Response>` carries the HTTP outcome. Directly awaiting a rejected promise is fatal by default.

The server answers 500 when a handler returns `Err`. By default, xpp disables exception propagation and supports `-fno-exceptions`. Handle any exceptions inside callbacks. With [xpp exceptions enabled](../promise/error.md#choose-an-exception-mode) (`-DXPP_ENABLE_EXCEPTIONS=1`), an uncaught handler exception before a response also produces 500. The default router answers 404 for a missing path and 405 for a method mismatch.

## Related

- [Client construction, requests and timeouts](client.md)
- [Server routes, middleware and asynchronous handlers](server.md)
- [Reverse proxy, load balancing and streaming admission](proxy.md)
- [Reading and producing bodies](body.md)
- [libx HTTP (C API)](../../libx/http/)
- [Promises and coroutines](../promise/)
- [Channels](../channels/)
