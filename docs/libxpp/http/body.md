# Body

[← HTTP](./)

`xpp::http::Body` is a move-only [asynchronous reader](../io/). The examples use `#include <xpp/http/body.h>` and `#include <xpp/task.h>`.

## Kinds

| Source | Construction | Reading |
| --- | --- | --- |
| Empty | `Body::empty()` | Immediate EOF |
| Once | `Body::from(bytes)` | Drain the stored bytes in one or more reads |
| Channel | `Body::from_channel(std::move(rx))` | Wait for chunks and drain buffered data before EOF |
| [Pull stream](#pull-streams) | `Body::from_stream(std::move(chunks))` | Pull the next chunk on demand |

`Body::from` accepts `xpp::Bytes`, `xpp::Vec<uint8_t>`, `xpp::String` or a C string. To send a known chunk immediately, check the result of `try_send`.

```cpp
auto empty = xpp::http::Body::empty();
auto once = xpp::http::Body::from("hello");
auto channel = xpp::sync::mpsc::channel<xpp::Bytes>(1);
auto stream = xpp::http::Body::from_channel(std::move(channel.second));
channel.first.try_send(xpp::Bytes::from("chunk")).unwrap();
channel.first.close();
```

## Pull streams

`Body::from_stream` takes ownership of a [`Stream<http::Result<Bytes>>`](../stream.md).
The reader's task polls it on demand. A blocked HTTP writer pauses pulls.
The body skips empty chunks, treats `None` as EOF and stops at the first `Err`.
Dropping the body releases the stream and any pending producer operation.
An optional second argument sets an absolute deadline in runtime nanoseconds
for a server write stalled mid-chunk. The producer handles timeouts between
chunks. On expiry during a partial write the server aborts the affected stream.
See [sending trailers with a pull stream](server.md#response-trailers).

## Reading

`bytes()` consumes the body and returns `xpp::Promise<xpp::http::Result<xpp::Bytes>>`. `text()` also consumes the body and decodes UTF-8, reporting `Error::Kind::Body` for invalid text. At a synchronous entry point with a `WaitScope`, read the two separate bodies above as follows.

```cpp
auto bytes = once.bytes().await();
auto text = stream.text().await();
```

For incremental processing, `read(buf, len)` returns `xpp::Promise<xpp::io::Result<size_t>>`. It borrows both the body and the destination. Keep them alive and in place through completion or cancellation. The first poll starts the read. Dropping an unpolled read leaves both untouched.

`Ok(n)` reports the number of bytes read. `Ok(0)` means EOF for a nonempty buffer. A zero-length request succeeds immediately. A null buffer with a positive length returns `InvalidInput`. After buffered chunks drain, a transfer timeout produces `io::ErrorKind::TimedOut` and other transfer failures produce `io::ErrorKind::Other`. Use `bytes()` or `text()` when you need the original HTTP error.

A C++20 coroutine can keep the body and its read buffer in the coroutine frame.

```cpp
xpp::Promise<xpp::io::Result<size_t>> count_bytes(xpp::http::Body body) {
    char buffer[4096];
    size_t total = 0;
    for (;;) {
        auto n = co_await body.read(buffer, sizeof(buffer));
        if (!n) co_return n;
        if (*n == 0) co_return xpp::ok(total);
        total += *n;
    }
}
```

For C++11, pass an owned body to `bytes()` and use `map_ok` to count the bytes on success. This version accumulates the body in memory and propagates HTTP errors. For large bodies, [`io::copy_counted`](../io/utils.md#byte-counts-and-limits) can report progress as each write completes. Use `io::sink()` as the writer to count and discard bytes. Keep the body and writer alive through completion or cancellation.

```cpp
xpp::Promise<xpp::http::Result<size_t>> count_bytes(xpp::http::Body body) {
    return body.bytes().map_ok([](xpp::Bytes bytes) { return bytes.size(); });
}
```

## Reading chunks

`std::move(body).into_stream()` returns a
[`Stream<http::Result<Bytes>>`](../stream.md). Finish any borrowed `read()`
before moving the body. The stream delivers the unread suffix of a partially
read chunk first, then each nonempty chunk in order. Transport chunk boundaries
can split a text character or an application message.

Dequeuing a channel chunk signals the producer exactly once, including for an
empty chunk. Reading the remaining slice of an earlier chunk consumes no extra
channel slot. After the buffered bytes, `next_result()` delivers the original
`http::Error` once on transfer failure, then reports `Ok(None)`.
Cancelling one pending pull preserves the body for a later pull. Releasing
the stream and its last request releases the consumer's hold on the transfer.

## Observers

`is_empty()` reports the empty storage state. A channel may be open with no queued chunks or already closed, so read it to observe EOF. `is_channel()` covers both channels and pull streams. `into_once_bytes()` extracts an in-memory buffer and leaves that body empty. On a streaming body it returns an empty buffer and leaves the source available for reading.

`remaining_size()` returns `Option<size_t>` without consuming bytes. A complete, successfully buffered body reports its exact unread size, including zero for an empty body. A body that still needs to poll a source or report a transfer error returns `None`. The [HTTP batch example](../#build-the-example-applications) uses this count for completed responses and folds the remaining streams into byte counts.

## Resource lifetime

`body.hold(std::move(resource))` ties a movable resource to the reader.
For example, a [streaming service](../service.md#http) attaches its concurrency
permit before handing a response back to the router. The resource follows
the body through moves, stream conversion and collection. The consumer
releases it on EOF, a terminal read error or drop. An already empty body
releases it immediately. Repeated calls attach independent resources.
Their destructors run on the consuming thread, which can differ from the
producer's thread.

## Streaming request bodies

A [server handler](server.md#request-body) can consume `req.into_body()` as chunks arrive. When the 256-slot queue fills, the server waits for room before accepting more data on that request. Dropping the reader lets the server discard the remaining upload and reuse the connection. An interrupted upload reports an error after the reader drains the queued bytes.

The [client](client.md#request-bodies) accepts channels and pull streams for uploads. Client responses and server requests keep streaming semantics even when all bytes arrive in one chunk before the reader starts. In that case, `bytes()` can take the remaining chunk directly. Partial reads advance the same cursor. A recorded transfer error still makes `bytes()` fail.

For a body created with `from_channel`, the reader skips empty chunks. The optional second argument, `on_drain`, is an [`xpp::http::Callback<void()>`](server.md#middleware). It runs on the reader's thread once for each chunk removed from the channel, including an empty one. A chunk split across several reads frees its slot on the first read.

## Streaming response bodies

Pass `request.scope()` to `make_stream` in the [route handler](server.md#streaming-responses). The server can send chunks while the producer is still running. The capacity of one makes the second send wait until the consumer frees a slot. `send` returns a promise, so the producer must drive it. Closing the channel lets the reader observe EOF after the last chunk.

### C++11 with `.then()`

```cpp
xpp::http::Body make_stream(xpp::task::Scope group) {
    auto channel = xpp::sync::mpsc::channel<xpp::Bytes>(1);
    auto tx = std::move(channel.first);
    group.spawn_local([tx]() mutable {
        return tx.send(xpp::Bytes::from("part1"))
            .then([tx]() mutable { return tx.send(xpp::Bytes::from("-part2")); })
            .then([tx]() mutable { tx.close(); });
    }).detach();
    return xpp::http::Body::from_channel(std::move(channel.second));
}
```

### C++20 with `co_await`

```cpp
xpp::http::Body make_stream(xpp::task::Scope group) {
    auto channel = xpp::sync::mpsc::channel<xpp::Bytes>(1);
    group.spawn_local([tx = std::move(channel.first)]() mutable -> xpp::Promise<void> {
        co_await tx.send(xpp::Bytes::from("part1"));
        co_await tx.send(xpp::Bytes::from("-part2"));
        tx.close();
    }).detach();
    return xpp::http::Body::from_channel(std::move(channel.second));
}
```

The server reads only as far as the response writer permits. A slow downstream peer can pause the writer, which eventually fills a bounded producer channel. When forwarding a client response directly, dropping that body also cancels an unfinished upstream transfer. See [streaming responses](server.md#streaming-responses) for framing and failure behavior.

Pass the coroutine lambda itself to `group.spawn_local`. The producer belongs to the request even after `detach()`. The task then owns its captures through suspension. A named coroutine taking the sender by value also keeps it in the frame. See [Coroutine lifetimes](../promise/coroutine.md).

## Related

- [Client](client.md)
- [Server](server.md)
- [Channels](../channels/)
- [I/O](../io/)
