# Client

[← HTTP](./)

`xpp::http::Client` manages libcurl connections. Build it under an active `xpp::WaitScope` and submit requests on that event loop. Keep the client on its owning thread through destruction. Reuse it to share connection state and defaults. The snippets use `#include <xpp/http/client.h>`.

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

All timeouts use milliseconds. `timeout` covers the transfer and defaults to no total limit. `connect_timeout` covers connection establishment. `read_timeout` starts with the first body chunk and restarts with each subsequent chunk. Zero disables this idle timer.

`redirect(1)` enables redirects and `redirect(0)` disables them. The builder follows up to ten redirects by default. Use `max_redirects` for a different positive limit. The builder also accepts `proxy` and `no_proxy`. A request header overrides a default of the same name, with case-insensitive matching.

## HTTP/3

Use `.http3()` on the client builder to prefer HTTP/3 for HTTPS. libcurl can reuse a connection or fall back to HTTP/2 or HTTP/1.1. Plain HTTP and builds without HTTP/3 use ordinary negotiation. The [server build option](server.md#http3) is independent of the client.

Use `.http3_only()` to require HTTPS and HTTP/3 on every hop. The client opens a separate connection pool on the first strict request. This keeps a warm TCP connection from serving a strict request to the same origin. The request builder overrides the client default for one transfer.

```cpp
auto client = xpp::http::Client::builder().http3().timeout(5000).build().unwrap();
auto request = xpp::http::Request::builder().url(url).http3_only().body().unwrap();
auto result = client.send(std::move(request)).await();
if (!result) return 1;
auto response = std::move(result).unwrap();
if (response.version() != xpp::http::Version::H3) return 1;
if (!response.bytes().await()) return 1;
```

`Response::version()` reports `H1`, `H2` or `H3` for the final response, including a bodyless one. A locally constructed response defaults to `Unknown`. `Client::supports_http3()` checks the strict option in the headers used to build xhttp and the capabilities of the loaded libcurl. For example, a macOS application linked to the system libcurl can report a different result from Homebrew's `curl --version`. Check the capability in the application.

Strict requests return a protocol error for a cleartext URL, an unavailable backend or a redirect to HTTP. A failed connection can still produce a connection or timeout error. The client checks the URL and local support before reading a channel upload. It leaves fallback to libcurl and never resubmits a consumed body to try another protocol.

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

`get`, `post`, `put`, `del`, `patch` and `head` all return `xpp::Promise<xpp::http::Result<xpp::http::Response>>`. The URL can be a C string, `xpp::String` or `std::string_view` when available. The next examples take a URL pointing at a POST endpoint that echoes the request body.

Use `Request::builder()` to set individual headers. Calling `body()` finishes the request and returns `xpp::http::Result<xpp::http::Request>`. Invalid UTF-8 in a URL or an embedded NUL in a length-delimited URL produces `InvalidUrl`. Invalid header text produces `Protocol`. The same checks apply to defaults passed to `ClientBuilder::header` when building the client.

```cpp
auto request = xpp::http::Request::builder()
    .method(xpp::http::Method::Post)
    .url(url)
    .header("Content-Type", "application/json")
    .header("Accept", "application/json")
    .body(R"({"k":"v"})").unwrap();
auto pending = client.send(std::move(request));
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

The client publishes a response on the first body chunk, or on completion for an empty body. It keeps the first chunk directly and opens a 256-slot channel when a second chunk arrives or the reader starts before EOF. When the queue fills, the client retains the current chunk and pauses delivery until a slot becomes available. Other HTTP/2 streams can continue on the same connection. The reader receives the pending bytes once, in order. A transfer failure after publication reaches the body reader after the buffered bytes.

The send promise owns the transfer until the caller takes the response. Its body then takes over, including while `bytes()` or `text()` is pending. Dropping the current owner cancels an unfinished transfer on the client loop, even if the drop occurs on another thread. A paused sender wakes when its receiver goes away. Destroying the client aborts unfinished requests. A completed, buffered response can still be read.

For an end-to-end [timeout](../promise/timers.md#apply-a-timeout), include body consumption in the timed operation. Timing only `client.get(url)` limits the wait for the initial response. A [semaphore](../promise/tasks.md) can cover the whole attempt, including body reads, and release its permit before a retry delay.

## Request bodies

`post(url, body)`, `put(url, body)`, `patch(url, body)` and `RequestBuilder::body` accept a C string, `xpp::String`, `xpp::Bytes`, `xpp::Vec<uint8_t>` or `xpp::http::Body`. For example, these calls submit the same three bytes.

```cpp
auto a = client.post(url, "abc");
auto b = client.post(url, xpp::Bytes::copy("abc", 3));
```

For a stream of unknown length, pass the receiving end of an mpsc channel to `Body::from_channel`. The [C++11 and C++20 producers](body.md#streaming-response-bodies) both define `make_stream()`. The same producer works for an upload.

```cpp
auto upload = client.post(url, make_stream());
auto result = upload.await();
if (result.is_err()) return 1;
auto echoed = result.unwrap().text().await();
if (echoed.is_err() || echoed.unwrap() != "part1-part2") return 1;
```

This example uses a synchronous entry point. In a task, return the promise chain or use `co_await`. The producer can run on another thread. Use `send` to wait for queue capacity and close the sender when generation finishes. An empty chunk frees a slot and the upload continues. Closing the channel or dropping its last sender ends the upload after all queued bytes have been read.

The server can start a successful response while the upload is still open. Keep driving the producer during the response. If you finish producing after seeing the response status, close the sender before waiting for the response body to reach EOF. Otherwise each side can wait for the other to finish.

The client reads ahead into one 8 KiB buffer on its event loop. If the producer has no data ready, only that upload pauses. A transfer timeout includes time spent waiting for input. Dropping the pending upload promise cancels the request on the owner loop. Completion, cancellation and client destruction release the receiver, waking any blocked producers. If the loop itself shuts down, a pending request raises `xpp::TaskCancelled`.

Let the client choose HTTP/1.1 chunked framing or HTTP/2 and HTTP/3 DATA frames. Supplying `Content-Length` or `Transfer-Encoding` in the request or client defaults produces `Error::Kind::Body`. A failed source and a redirect that requires rewinding consumed channel data also produce body errors. To retry an upload, supply a fresh body.

## Error types

Connection, DNS and timeout errors can fail the request before a response is available. A later transfer failure reaches the body reader. See [error.h](../../api/xpp/html/http_2error_8h_source.html) for the full list.

## Related

- [Body](body.md)
- [Server](server.md)
- [libx HTTP Client (C API)](../../libx/http/client.md)
