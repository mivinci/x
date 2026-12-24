# Server-sent events

Use `<xpp/sse.h>` for one-way delivery over an HTTP response. The server publishes `xpp::sse::Event` values through a bounded sender. The subscriber pulls them from an `xpp::Stream<xpp::http::Result<xpp::sse::Event>>`. For two-way messages, see [WebSockets](websocket.md).

## Publish and resume over loopback

This C++11 program sends one event and finishes the first response. The subscriber reconnects with `Last-Event-ID: 42`. The route acknowledges that cursor with HTTP 204, which ends the subscription. Both requests use a kernel-assigned loopback port.

```cpp
#include <cstdio>
#include <utility>

#include <xpp/http/server.h>
#include <xpp/sse.h>

xpp::http::Response updates(xpp::http::Request request) {
    auto id = request.headers().get("Last-Event-ID");
    if (id && id.unwrap() == "42") return xpp::http::Response::no_content();

    auto channel = xpp::sse::channel(1);
    xpp::sse::Event event;
    event.event = xpp::String::from_utf8("status").unwrap();
    event.data = xpp::String::from_utf8("online\nready").unwrap();
    event.id = xpp::String::from_utf8("42").unwrap();
    event.retry_ms = 0;
    auto sent = channel.sender.try_send(event);
    if (!sent || !sent.unwrap())
        return xpp::http::Response::internal_server_error("publish failed");
    channel.sender.close();
    return std::move(channel.response);
}

xpp::Promise<bool> read_updates(const char *url) {
    return xpp::sse::subscribe(url).fold(0, [](int count, xpp::http::Result<xpp::sse::Event> item) {
        if (!item || count != 0) return -1;
        const auto &event = item.unwrap();
        return event.event == "status" && event.data == "online\nready" ? 1 : -1;
    }).then([](int count) { return count == 1; });
}

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto built = xpp::http::Server::builder()
        .bind("127.0.0.1", 0)
        .route("GET /events", updates)
        .build();
    if (!built) return 1;
    auto server = std::move(built).unwrap();
    auto running = server.serve();
    if (!server.port()) return 1;

    char url[64];
    std::snprintf(url, sizeof(url), "http://127.0.0.1:%u/events",
                  static_cast<unsigned>(server.port()));
    bool received = read_updates(url).await();
    if (!server.shutdown()) return 1;
    return running.await() && received ? 0 : 1;
}
```

In C++20, replace `read_updates` with this coroutine. It pulls exactly one event and checks that the next pull reaches clean EOF. Keep the URL alive through the first poll or pass an owned `xpp::String`.

```cpp
xpp::Promise<bool> read_updates(const char *url) {
    auto events = xpp::sse::subscribe(url);
    auto first = co_await events.next_result();
    if (!first || !first.unwrap()) co_return false;
    const auto &event = first.unwrap().unwrap();
    if (event.event != "status" || event.data != "online\nready") co_return false;
    auto end = co_await events.next_result();
    co_return end && !end.unwrap();
}
```

## Publishing to a live response

`xpp::sse::channel(capacity, max_event_bytes)` returns a `sender` and a streaming HTTP `response`. Return the response from the route and keep a copy of the sender in the producer. The response starts with a comment so the client receives headers while the application is idle. This comment leaves all queue slots available.

- `sender.try_send(event)` returns `Ok(true)` for admission, `Ok(false)` for a full queue and `Err` for a closed response or encoding failure. The caller keeps the event.
- `sender.send(event)` waits for a slot before encoding. Await each send to apply backpressure. A successful send places bytes in the queue. The HTTP writer can still be flushing earlier bytes.
- `sender.close()` closes admission across all copies. The reader drains accepted events and reaches EOF. Releasing the last sender also ends production. A pending send holds the sender alive until completion or cancellation.

Both limits must be positive. Defaults are 16 queued events and 1 MiB per encoded event, including field names, line endings and the final blank line. A blocked send owns its input. Limit concurrent producers to bound the number of waiting events too.

A disconnect releases the receiver and wakes blocked sends with an error. The response opts into [graceful shutdown](server.md#graceful-shutdown), so the server can end a live subscription while the application still owns a sender. Clients can reconnect after EOF. Use HTTP 204 on a subsequent GET to tell them to stop.

## Subscription policy

`xpp::sse::subscribe(url, options)` owns the URL and submits its first GET on the first pull. Use `subscribe(std::move(client), url, options)` for a configured [HTTP client](client.md), for example to supply a private CA, request headers or read timeout. Poll the subscription on the loop where its first pull runs. Requests set `Accept: text/event-stream` and `Cache-Control: no-cache`.

| `xpp::sse::Options` field | Default | Meaning |
| --- | ---: | --- |
| `max_event_bytes` | 1 MiB | Decoder budget for data, joining line feeds, event type and pending ID |
| `max_reconnects` | 3 | Total extra GETs for the subscription. Set to zero for one response. |
| `retry_ms` | 1000 | Initial delay until a valid decimal `retry` field sets a new delay |
| `max_retry_ms` | 30000 | Upper bound on each delay, including server hints |

A 200 response needs a `text/event-stream` media type. Parameters such as `charset=UTF-8` are accepted. HTTP 204 gives clean EOF. An unexpected status, wrong media type or decoding error yields one error followed by EOF.

Clean response EOF and connection, DNS, I/O or timeout failures use the remaining retries. A zero delay still yields to the event loop. When the retry budget runs out, clean EOF ends the stream and a transfer failure becomes its last error.

A blank line commits the last valid `id` field, even in a block with no `data`. The next GET carries the committed ID in `Last-Event-ID`. An empty ID resets the cursor, including a client-wide default header. An interrupted block cannot advance the cursor. The server decides which events to replay.

Dropping a pending `next()` or `next_result()` releases that wait. The subscription retains its GET, decoder, unread bytes and reconnect timer. A later pull resumes them. Drop the stream and outstanding pulls to cancel the transfer.

## Working with event bytes

`xpp::sse::encode(event, max_bytes)` returns one complete `http::Result<xpp::Bytes>`. Newlines in `data` become separate `data:` lines. An empty `data` still produces an event. A type or ID containing a line break, or an ID containing NUL, fails validation. An absent `id` omits the field and a present empty string clears it.

`xpp::sse::decode(std::move(body), max_event_bytes)` reads one [HTTP body](body.md) without reconnecting. It handles a leading UTF-8 BOM, CR, LF, CRLF and characters split across chunks. Invalid UTF-8 becomes the replacement character. The decoder joins data lines with LF, defaults an empty event type to `message` and exposes the effective ID and retry setting on each event. Comments and unknown fields use constant space. EOF discards a partial block.

For a custom byte source, keep an `xpp::sse::Decoder` across reads. `decoder.push(bytes, consumed)` takes a `Span<const uint8_t>` and writes the number of bytes consumed. It stops at the first event or the end of the span. Pass any remaining suffix to the next call. `Ok(None)` means the decoder needs more input, and `Err` ends decoding.
