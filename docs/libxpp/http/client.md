# Client

[← HTTP](./)

`xpp::http::Client` owns a libcurl multi handle. Build it under an active `xpp::WaitScope` and submit requests on that event loop. Reuse the client to share connection state and defaults. The snippets use `#include <xpp/http/client.h>` and `namespace http = xpp::http;`.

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

A bounded channel buffers the response. When the queue fills, the client pauses delivery until a slot becomes available. If the caller drops the receiver, a waiting producer wakes and can release the transfer. Destroying the client aborts unfinished requests. A completed, buffered response can still be read.

## Request bodies

`post(url, body)`, `put(url, body)`, `patch(url, body)` and `RequestBuilder::body` accept a C string, `xpp::String`, `xpp::Bytes`, `xpp::Vec<uint8_t>` or `http::Body`. For example, these calls submit the same three bytes.

```cpp
auto a = client.post(url, "abc");
auto b = client.post(url, xpp::Bytes::copy("abc", 3));
```

The upload callback reads from an in-memory buffer. `Client::send` rejects a channel-backed upload with `Error::Kind::Body` before submission.

## Error types

Connection, DNS and timeout errors can fail the request before a response is available. HTTP 4xx and 5xx statuses produce `Error::Kind::Protocol` and `error.status()` carries the status. A later transfer failure reaches the body reader. See [error.h](../../api/xpp/html/http_2error_8h_source.html) for the full list.

## Related

- [Body](body.md)
- [Server](server.md)
- [libx HTTP Client (C API)](../../libx/http/client.md)
