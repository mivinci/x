# Client

[← HTTP](./)

`xpp::http::Client` owns a libcurl multi handle. Build it under an active `xpp::WaitScope` and submit requests on that event loop. Keep the client on its owning thread through destruction. Reuse it to share connection state and defaults. The snippets use `#include <xpp/http/client.h>` and `namespace http = xpp::http;`.

## Construction

```cpp
auto client = http::Client::builder()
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

## Making requests

`get`, `post`, `put`, `del`, `patch` and `head` all return `xpp::Promise<http::Result<http::Response>>`. The URL can be a C string, `xpp::String` or `std::string_view` when available. The next examples take a URL pointing at a POST endpoint that echoes the request body.

Use `Request::builder()` to set individual headers. Calling `body()` finishes the request and returns `http::Result<http::Request>`.

```cpp
auto request = http::Request::builder()
    .method(http::Method::Post)
    .url(url)
    .header("Content-Type", "application/json")
    .header("Accept", "application/json")
    .body(R"({"k":"v"})").unwrap();
auto pending = client.send(std::move(request));
```

The request is already submitted. Choose one of the following functions to transform its response. Both return the HTTP status or the original error.

### C++11 with `.then()`

```cpp
xpp::Promise<http::Result<uint16_t>> status_of(
    xpp::Promise<http::Result<http::Response>> pending) {
    return pending.then([](http::Result<http::Response> response) {
        return std::move(response).map([](http::Response r) { return r.status_code(); });
    });
}
```

### C++20 with `co_await`

```cpp
xpp::Promise<http::Result<uint16_t>> status_of(
    xpp::Promise<http::Result<http::Response>> pending) {
    auto response = co_await std::move(pending);
    co_return std::move(response).map([](http::Response r) { return r.status_code(); });
}
```

At a synchronous entry point, `status_of(std::move(pending)).await()` consumes the pending operation. In a coroutine use `co_await status_of(std::move(pending))`. Both examples deliberately discard the response body when they extract the status.

## Reading the response

The client delivers the response when the first body chunk arrives, or when a bodyless transfer completes. In this separate example a synchronous caller inspects the response and then consumes the body as UTF-8 text.

```cpp
auto result = client.post(url, "hello").await();
if (result.is_ok()) {
    auto response = std::move(result).unwrap();
    uint16_t code = response.status_code();
    const auto &headers = response.headers();
    const auto &effective_url = response.url();
    auto text = response.text().await();
    if (text.is_err()) return 1;
}
```

`response.url()` holds the effective URL after redirects when available. The URL and header references borrow the response. Use `bytes()` for binary data, `text()` for UTF-8, or `into_body()` to keep a reader for incremental reads. Each choice transfers the body once. The [HTTP introduction](./) shows how to propagate errors from both the request and the body.

A bounded channel buffers the response. When the queue fills, the client retains the current chunk and pauses delivery until a slot becomes available. Other HTTP/2 streams can continue on the same connection. The reader receives the pending bytes once, in order. Dropping the receiver wakes a waiting producer. Destroying the client aborts unfinished requests. A completed, buffered response can still be read.

## Request bodies

`post(url, body)`, `put(url, body)`, `patch(url, body)` and `RequestBuilder::body` accept a C string, `xpp::String`, `xpp::Bytes`, `xpp::Vec<uint8_t>` or `http::Body`. For example, these calls submit the same three bytes.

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

Let the client choose HTTP/1.1 chunked framing or HTTP/2 DATA frames. Supplying `Content-Length` or `Transfer-Encoding` in the request or client defaults produces `Error::Kind::Body`. A failed source and a redirect that requires rewinding consumed channel data also produce body errors. To retry an upload, supply a fresh body.

## Error types

Connection, DNS and timeout errors can fail the request before a response is available. HTTP 4xx and 5xx statuses produce `Error::Kind::Protocol` and `error.status()` carries the status. A later transfer failure reaches the body reader. See [error.h](../../api/xpp/html/http_2error_8h_source.html) for the full list.

## Related

- [Body](body.md)
- [Server](server.md)
- [libx HTTP Client (C API)](../../libx/http/client.md)
