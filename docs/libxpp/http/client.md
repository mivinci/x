# Client

[← HTTP](./)

`xpp::http::Client` is a copyable handle to a native connection pool. Build it once, even before creating a runtime, and pass copies to tasks. Submit requests on an active event loop. The snippets use `#include <xpp/http/client.h>`.

## Construction

```cpp
auto client = xpp::http::Client::builder()
    .timeout(5000)
    .connect_timeout(3000)
    .read_timeout(2000)
    .redirect(1)
    .max_redirects(3)
    .user_agent("xpp/1.0")
    .header("Accept", "text/plain")
    .build().unwrap();
```

All timeouts use milliseconds. `timeout` runs from submission through queueing, worker handoff, redirects and body transfer. It defaults to no total limit. `connect_timeout` covers DNS, proxy negotiation and the handshake, with a default of 300 seconds. `read_timeout` starts with the first body chunk and restarts with each subsequent chunk. Zero disables this idle timer.

`redirect(1)` enables redirects and `redirect(0)` disables them. The builder follows up to ten redirects by default. Use `max_redirects` for a different positive limit. A request header overrides a default of the same name, with case-insensitive matching. On a change of origin the client drops credentials, cookies and any custom Host header.

Use `proxy` for an HTTP, SOCKS5 or SOCKS5h proxy and `no_proxy` for a comma-separated bypass list. The defaults come from the environment. Set `proxy("")` to connect directly. HTTPS through an HTTP proxy uses CONNECT and verifies the origin certificate. Use `tls(ca_path)` to trust a custom CA. `ca_path` accepts `xpp::Path`, `xpp::PathBuf` or a C string.

`tls(Path)` converts the native path for the linked TLS backend at the setter call. Conversion can fail for an interior NUL or a Windows mbedTLS path that cannot round-trip through the process ANSI code page. The builder remembers the error and `build()` returns `http::Error::Kind::Protocol`. Passing a null C string clears the custom CA. See [native strings and paths](../path.md#c-boundary-rules) and [TLS](../net/tls.md#server-credentials).

## Sharing a client

Each `build()` creates an independent client. Copies share its configuration and limits within a Runtime. Each standalone event loop and each additional Runtime has its own connections and limits. Submitting outside an active loop returns `Error::Kind::Io`.

Include `<xpp/runtime.h>` and [start two workers](../promise/executor.md#start-a-runtime) to fetch both responses from a synchronous entry point. Keep the runtime and a client handle alive until both bodies finish.

```cpp
auto runtime = xpp::Runtime::builder().workers(2).build();
if (!runtime) return 1;
auto workers = runtime->executors();
auto fetch = [](const xpp::http::Client &http, xpp::String target) {
    return http.get(std::move(target));
};
auto target = xpp::String::from_utf8(url).unwrap();
auto first = workers[0].spawn(fetch, client, target);
auto second = workers[1].spawn(fetch, client, target);
auto a = first.join().await();
auto b = second.join().await();
if (!a || !b || !a->bytes().await() || !b->bytes().await()) return 1;
```

The client first looks for a compatible local connection. Workers can share a handshake and submit to an existing HTTP/2 or HTTP/3 session on another worker. Each connection stays on its original loop, even when the task reading a response migrates. HTTP/1.1-only requests, channel uploads and SSE subscriptions stay on the submitting loop.

| Builder setting | Default | Scope |
| --- | ---: | --- |
| `max_requests` | 1024 | Queued and active requests, including transfers between workers |
| `max_connections` | 64 | Connections including in-progress handshakes |
| `max_connections_per_origin` | 8 | Connections to one scheme, hostname and port |
| `max_concurrent_streams` | 64 | Concurrent requests per multiplexed connection, capped at 64 and by the peer |
| `idle_timeout` | 30000 | Idle lifetime in milliseconds |

Zero selects the default for each setting. A full request budget produces an immediate I/O error. An admitted request can wait for a connection or stream slot. Dropping its promise cancels the wait. A deadline that expires before the destination worker accepts a request prevents transmission.

## HTTP/3

Enable `X_QUIC=ON` and `X_HTTP3=ON` with the [same dependencies as the server](server.md#http3). By default, cleartext requests use HTTP/1.1 and HTTPS negotiates HTTP/2 or HTTP/1.1 using ALPN. `.http1_only()` selects HTTP/1.1. `.http2_prior_knowledge()` uses the HTTP/2 preface on cleartext connections and requires the h2 ALPN on TLS connections.

Use `.http3()` to prefer HTTP/3 for HTTPS. A compatible connection can be reused. On a cold direct connection, the client starts QUIC first and, if necessary, starts TCP after a short delay. With just one connection slot it switches transports sequentially. Only the selected transport receives request bytes. Plain HTTP, TCP proxies and builds without HTTP/3 use ordinary TCP negotiation.

Use `.http3_only()` to require HTTPS and HTTP/3 on every hop, even when a TCP connection to the same origin is warm. The request builder overrides the client default for one transfer.

```cpp
auto client = xpp::http::Client::builder().http3().timeout(5000).build().unwrap();
auto request = xpp::http::Request::builder().url(url).http3_only().body();
if (!request) return 1;
auto result = client.send(std::move(request).unwrap()).await();
if (!result) return 1;
auto response = std::move(result).unwrap();
if (response.version() != xpp::http::Version::H3) return 1;
if (!response.bytes().await()) return 1;
```

`Response::version()` reports `H1`, `H2` or `H3` for the final response, including a bodyless one. A locally constructed response defaults to `Unknown`. `Client::supports_http3()` reports whether the linked xhttp library includes HTTP/3.

Strict requests return a protocol error for a cleartext URL, a TCP proxy, an unavailable backend or a redirect to HTTP. A failed handshake can produce a connection, TLS or timeout error. The client checks the route and establishes a connection before reading a channel upload.

## Status handling

By default, statuses 400 through 599 produce `Err` with `Error::Kind::Protocol` and a value in `error.status()`. A proxy may need the upstream headers and body even for these statuses. Use the following settings to receive the original response, including redirects.

```cpp
auto built = xpp::http::Client::builder()
    .redirect(0)
    .error_for_status(false)
    .build();
if (built.is_err()) return 1;
auto client = std::move(built).unwrap();
```

Check `response.status_code()` on success. Connection errors and failures while reading the body still reach the corresponding `Result`.

## Making requests

`get`, `post`, `put`, `del`, `patch` and `head` all return `xpp::Promise<xpp::http::Result<xpp::http::Response>>`. They accept the same URLs as `RequestBuilder::url`. Pass a UTF-8 C string, `xpp::String` or `xpp::Str`. The builder copies a borrowed URL during the call. The next examples take a URL pointing at a POST endpoint that echoes the request body.

Use `Request::builder()` to set individual headers. Calling `body()` finishes the request and returns `xpp::http::Result<xpp::http::Request>`. A null URL, invalid UTF-8 or an embedded NUL in a length-delimited URL produces `InvalidUrl`. Invalid header text produces `Protocol`. The same header checks apply to defaults passed to `ClientBuilder::header` when building the client.

`RequestBuilder::timeout(ms)` overrides the total timeout for one transfer in milliseconds. The timer starts at submission and keeps running while the request is queued or the body reader is idle. Zero inherits the client setting.

An empty request header suppresses the matching client default. Call `preserve_empty_headers()` on the request builder to send explicit zero-length values, including empty binary metadata.

```cpp
auto request = xpp::http::Request::builder()
    .method(xpp::http::Method::Post)
    .url(url)
    .timeout(2000)
    .header("Content-Type", "application/json")
    .header("Accept", "application/json")
    .body(R"({"k":"v"})");
if (!request) return 1;
auto pending = client.send(std::move(request).unwrap());
```

The request is already submitted. Choose one of the following functions to transform its response. Both return the HTTP status or the original error.

### C++11 with `.then()`

```cpp
xpp::Promise<xpp::http::Result<uint16_t>> status_of(
    xpp::Promise<xpp::http::Result<xpp::http::Response>> pending) {
    return pending.then([](xpp::http::Result<xpp::http::Response> response) {
        return std::move(response).map([](xpp::http::Response r) { return r.status_code(); });
    });
}
```

### C++20 with `co_await`

```cpp
xpp::Promise<xpp::http::Result<uint16_t>> status_of(
    xpp::Promise<xpp::http::Result<xpp::http::Response>> pending) {
    auto response = co_await std::move(pending);
    co_return std::move(response).map([](xpp::http::Response r) { return r.status_code(); });
}
```

At a synchronous entry point, `status_of(std::move(pending)).await()` consumes the pending operation. In a coroutine use `co_await status_of(std::move(pending))`. Both examples deliberately discard the response body when they extract the status.

## Tracing

With [distributed tracing](../tracing.md#distributed-tracing), `send()` captures the current span at submission, even when another worker sends the request. Each HTTP attempt gets an `http.client` span. The client replaces all supplied and default `traceparent` and `tracestate` fields with the attempt's context, omitting empty state. Without opt-in, the usual header rules apply.

Redirects and retries of refused HTTP/2 streams start sibling attempts with the same trace and parent, a new span ID and an incremented `http.request.resend_count`. Same-origin redirects propagate the new ID. A change of scheme, host or port suppresses both trace headers for the rest of the chain, even on a return to the original origin. The last span ends when the transfer completes or is cancelled.

## Reading the response

This synchronous caller checks the request and status, then reads the body as UTF-8 text.

```cpp
auto result = client.post(url, "hello").await();
if (result.is_err()) return 1;
auto response = std::move(result).unwrap();
if (response.status_code() != 200) return 1;
auto text = response.text().await();
if (text.is_err() || text.unwrap() != "hello") return 1;
```

`response.url()` holds the effective URL after redirects when available. `response.url()` and `response.headers()` borrow the response. Use `bytes()` for binary data, `text()` for UTF-8, or `into_body()` to keep a reader for incremental reads. Each choice transfers the body once. The [HTTP introduction](./) shows how to propagate errors from both the request and the body.

Read the body to a successful EOF before calling `response.trailers()` for the [HTTP/2 trailers](server.md#response-trailers). The returned `const HeaderMap &` borrows the response, so keep the response alive even after `into_body()`. Use `get_all("x-note")` for repeated fields. The map is empty while the transfer is pending or when trailers are absent. Initial fields stay in `response.headers()`.

The client publishes a response on the first body chunk, or on completion for an empty body. It keeps the first chunk directly and opens a 256-slot channel when a second chunk arrives or the reader starts before EOF. When the queue fills, the client retains the current chunk and pauses delivery until a slot becomes available. Other HTTP/2 and HTTP/3 streams can continue on the same connection. The reader receives the pending bytes once, in order. A transfer failure after publication reaches the body reader after the buffered bytes.

The send promise owns the transfer until the caller takes the response. Its body then takes over, including while `bytes()` or `text()` is pending. Dropping the current owner cancels an unfinished transfer on the connection's loop, even if the drop occurs on another thread. A paused sender wakes when its receiver goes away. Dropping the last client handle aborts unfinished requests. A completed, buffered response can still be read.

For an end-to-end [timeout](../promise/timers.md#apply-a-timeout), include body consumption in the timed operation. Timing only `client.get(url)` limits the wait for the initial response. A [semaphore](../promise/tasks.md) can cover the whole attempt, including body reads, and release its permit before a retry delay.

## Request bodies

`post(url, body)`, `put(url, body)`, `patch(url, body)` and `RequestBuilder::body` accept a non-null C string, `xpp::String`, `xpp::Bytes`, `xpp::Vec<uint8_t>` or `xpp::http::Body`. Use `body()` for an empty request body. `RequestBuilder::body(nullptr)` fails an [assertion](../panic.md#xpp_assert) in both modes.

These calls submit the same three bytes.

```cpp
auto a = client.post(url, "abc");
auto b = client.post(url, xpp::Bytes::copy("abc", 3));
```

For an upload of unknown length, pass a [pull stream](body.md#pull-streams) to `Body::from_stream` or an mpsc receiver to `Body::from_channel`. For the channel example, include `<xpp/task.h>` and use either [body producer](body.md#streaming-response-bodies) to define `make_stream(group)`. The scope keeps the producer running during the upload.

```cpp
auto result = xpp::task::scope([&](xpp::task::Scope group) {
    return client.post(url, make_stream(group));
}).await();
if (result.is_err()) return 1;
auto echoed = result.unwrap().text().await();
if (echoed.is_err() || echoed.unwrap() != "part1-part2") return 1;
```

This example uses a synchronous entry point. In a task, return the promise chain or use `co_await`. The producer can run on another thread. Use `send` to wait for queue capacity and close the sender when generation finishes. An empty chunk frees a slot and the upload continues. Closing the channel or dropping its last sender ends the upload after all queued bytes have been read.

The server can start a successful response while the upload is still open. Keep driving the producer during the response. If you finish producing after seeing the response status, close the sender before waiting for the response body to reach EOF. Otherwise each side can wait for the other to finish.

The client reads ahead into one 8 KiB buffer on its event loop. If the producer has no data ready, only that upload pauses. A transfer timeout includes time spent waiting for input. Dropping the pending upload promise cancels the request on the owner loop. Completion, cancellation and client destruction release the receiver, waking any blocked producers. If the loop shuts down while the request is pending, [`.into_result()`](./#error-handling) reports `xpp::AsyncError::Cancelled`.

Let the client choose HTTP/1.1 chunked framing or HTTP/2 and HTTP/3 DATA frames. Supplying `Content-Length` or `Transfer-Encoding` in the request or client defaults produces `Error::Kind::Body`. A failed source also produces a body error.

The client can replay an in-memory `Bytes` body across redirects such as 307 and 308. Streaming uploads are single-pass. If a redirect requires replay, the client returns `Error::Kind::Body` before sending the next request. This includes a producer still waiting to send its first byte. A stream that has already reached EOF without producing bytes can follow. To retry a streaming upload, supply a fresh body. Use `.redirect(0)` to inspect the redirect response yourself.

## Error types

For an interrupted HTTP/2 response, `error.h2_reset_code()` returns the peer's reset code when available. The [gRPC channel](../grpc.md) uses this value to distinguish cancellation from overload.

Connection, DNS and timeout errors can fail the request before a response is available. A later transfer failure reaches the body reader. `Error::Kind` covers connection, DNS, timeout, URL, protocol, body and TLS failures. Inspect it before reading the message or status.

## Related

- [Body](body.md)
- [Server](server.md)
- [libx HTTP Client (C API)](../../libx/http/client.md)
