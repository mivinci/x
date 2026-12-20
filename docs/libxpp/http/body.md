# Body

[← HTTP](./)

`xpp::http::Body` is a move-only [asynchronous reader](../io/). It can hold an empty body, a single byte buffer or the receiving end of a channel. The examples use `#include <xpp/http/body.h>`, `#include <xpp/spawn.h>` and `namespace http = xpp::http;`.

## Kinds

| Source | Construction | Reading |
| --- | --- | --- |
| Empty | `Body::empty()` | Immediate EOF |
| Once | `Body::from(bytes)` | Drain the stored bytes in one or more reads |
| Channel | `Body::from_channel(std::move(rx))` | Wait for chunks and drain buffered data before EOF |

`Body::from` accepts `xpp::Bytes`, `xpp::Vec<uint8_t>`, `xpp::String` or a C string. To send a known chunk immediately, check the result of `try_send`.

```cpp
auto empty = http::Body::empty();
auto once = http::Body::from("hello");
auto channel = xpp::sync::mpsc::channel<xpp::Bytes>(1);
auto stream = http::Body::from_channel(std::move(channel.second));
channel.first.try_send(xpp::Bytes::from("chunk")).unwrap();
channel.first.close();
```

## Reading

`bytes()` consumes the body and returns `xpp::Promise<http::Result<xpp::Bytes>>`. `text()` also consumes the body and decodes UTF-8, reporting `Error::Kind::Body` for invalid text. At a synchronous entry point with a `WaitScope`, read the two separate bodies above as follows.

```cpp
auto bytes = once.bytes().await();
auto text = stream.text().await();
```

For incremental processing, `read(buf, len)` borrows both the body and the destination. Keep them alive and in place through completion or cancellation. The first poll starts the read. Dropping an unpolled read leaves both untouched. A positive count reports bytes read, zero indicates EOF for a nonempty buffer, and a negative count reports a transfer error.

A C++20 coroutine can keep the body and its read buffer in the coroutine frame.

```cpp
xpp::Promise<ssize_t> count_bytes(http::Body body) {
    char buffer[4096];
    ssize_t total = 0;
    for (;;) {
        auto n = co_await body.read(buffer, sizeof(buffer));
        if (n < 0) co_return -1;
        if (n == 0) co_return total;
        total += n;
    }
}
```

For C++11, pass an owned body to `bytes()` and use `.then()` to process the result. This version accumulates the body in memory. Use [`io::copy`](../io/utils.md) with a long-lived writer to stream large bodies.

```cpp
xpp::Promise<ssize_t> count_bytes(http::Body body) {
    return body.bytes().then([](http::Result<xpp::Bytes> result) -> ssize_t {
        if (result.is_err()) return -1;
        return static_cast<ssize_t>(result.unwrap().size());
    });
}
```

## Observers

`is_empty()` reports the empty storage state. A channel may be open with no queued chunks or already closed, so read it to observe EOF. `is_channel()` identifies a channel-backed body. `into_once_bytes()` extracts an in-memory buffer and leaves that body empty. Calling it on a channel returns an empty buffer and leaves the channel available for reading.

## Streaming request bodies

A [server handler](server.md#request-body) can consume `req.into_body()` as chunks arrive. Its queue holds 256 chunks. If another chunk arrives while the queue is full and the reader is still open, the server rejects the upload with status 413. When the handler drops its reader, the server discards the remaining upload so it can reuse the connection. If the peer disconnects early, the reader sees a transfer failure after draining queued bytes.

The client upload path supports empty and in-memory bodies. `Client::send` returns `Error::Kind::Body` for a channel-backed request. On the response path the client can pause receiving while the queue is full and resume when the consumer frees space.

## Streaming response bodies

Each implementation of `make_stream()` returns the same reader. The capacity of one makes the second send wait until the consumer frees a slot. `send` returns a promise, so the producer must drive it. Closing the channel lets the reader observe EOF after the last chunk.

### C++11 with `.then()`

```cpp
http::Body make_stream() {
    auto channel = xpp::sync::mpsc::channel<xpp::Bytes>(1);
    auto tx = std::move(channel.first);
    xpp::spawn([tx]() mutable {
        return tx.send(xpp::Bytes::from("part1"))
            .then([tx]() mutable { return tx.send(xpp::Bytes::from("-part2")); })
            .then([tx]() mutable { tx.close(); });
    });
    return http::Body::from_channel(std::move(channel.second));
}
```

### C++20 with `co_await`

```cpp
http::Body make_stream() {
    auto channel = xpp::sync::mpsc::channel<xpp::Bytes>(1);
    xpp::spawn([tx = std::move(channel.first)]() mutable -> xpp::Promise<void> {
        co_await tx.send(xpp::Bytes::from("part1"));
        co_await tx.send(xpp::Bytes::from("-part2"));
        tx.close();
    });
    return http::Body::from_channel(std::move(channel.second));
}
```

Pass the coroutine lambda itself to `spawn`. The task then owns its captures through suspension. A named coroutine taking the sender by value also keeps it in the frame. See [Coroutine lifetimes](../promise/coroutine.md).

## Related

- [Client](client.md)
- [Server](server.md)
- [Channels](../channels/)
- [I/O](../io/)
