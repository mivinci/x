# WebSockets

Use `<xpp/ws.h>` to connect to a WebSocket endpoint or upgrade an HTTP/1.1 route. Both peers get an `xpp::ws::WebSocket`. Its [message stream](../stream.md) yields complete, owned messages. Each `send` waits for the local transport to drain the frame.

## Echo over loopback

This C++11 program uses one event loop for both peers. The router handles the HTTP Upgrade request, then runs `echo` for the lifetime of the session. The client checks the reply before initiating a normal close.

```cpp
#include <cstdio>
#include <utility>

#include <xpp/http/server.h>
#include <xpp/ws.h>

xpp::Promise<xpp::ws::Result<void>> echo(xpp::ws::WebSocket socket) {
    return socket.messages().for_each([socket](xpp::ws::Result<xpp::ws::Message> item) {
        if (!item)
            return xpp::resolve(xpp::ws::Result<void>(xpp::err, std::move(item).unwrap_err()));
        return socket.send(std::move(item).unwrap());
    });
}

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto built = xpp::http::Server::builder()
        .bind("127.0.0.1", 0)
        .route("GET /echo", [](xpp::http::Request) { return xpp::ws::upgrade(echo); })
        .build();
    if (!built) return 1;
    auto server = std::move(built).unwrap();
    auto running = server.serve();
    if (!server.port()) return 1;

    char url[64];
    std::snprintf(url, sizeof(url), "ws://127.0.0.1:%u/echo",
                  static_cast<unsigned>(server.port()));
    auto connected = xpp::ws::connect(url).await();
    if (!connected) return 1;
    auto socket = std::move(connected).unwrap();
    auto messages = socket.messages();
    if (!socket.send(xpp::ws::Message::text("hello")).await()) return 1;
    auto reply = messages.next_result().await();
    if (!reply || !reply.unwrap()) return 1;
    const auto &message = reply.unwrap().unwrap();
    if (!message.is_text() || message.data() != xpp::Bytes::from("hello")) return 1;
    if (!socket.close().await() || !server.shutdown()) return 1;
    return running.await() ? 0 : 1;
}
```

In C++20, replace `echo` with this coroutine. A pull returns `Ok(Some(message))` for data, `Ok(None)` for clean EOF, or `Err(error)`. A failed send ends the session.

```cpp
xpp::Promise<xpp::ws::Result<void>> echo(xpp::ws::WebSocket socket) {
    auto messages = socket.messages();
    for (;;) {
        auto next = co_await messages.next_result();
        if (!next) co_return xpp::err(std::move(next).unwrap_err());
        auto message = std::move(next).unwrap();
        if (!message) co_return xpp::ok;
        auto sent = co_await socket.send(std::move(message).unwrap());
        if (!sent) co_return sent;
    }
}
```

## Routing and connection lifetime

Return `xpp::ws::upgrade(handler, options)` from a regular [route](server.md). Middleware and path parameters run before the protocol switch. A route can inspect the request and return a normal HTTP response to decline the upgrade. A plain GET to the echo route above receives HTTP 400. A successful switch starts the handler with an owned socket. The handler may return `void`, `xpp::ws::Result<void>` or a promise of either. Keep the session's work in that return value. While the socket is open, success starts a 1000 close and `Err` starts a 1011 close. With [xpp exceptions enabled](../promise/error.md#choose-an-exception-mode), an uncaught handler exception also starts a 1011 close. A disconnect wakes the session and releases pending handler work.

`xpp::ws::connect(url, options)` starts immediately on the current loop. DNS, TCP, TLS and the Upgrade response share a single deadline. Dropping the pending promise cancels the handshake. For `wss://`, use the default certificate verification or pass a [TLS configuration](../net/tls.md) as the third argument. A private CA can be supplied with `xpp::net::TlsConfig::client().with_ca(ca_path)`. The call consumes the URL and configuration synchronously. Use [`ServerBuilder::tls`](server.md#server-handle-api) for a TLS listener.

Keep socket copies, pulls and operations on their owner loop. Copies share one connection. A message stream and outstanding operations also hold the connection alive. Dropping its last owner aborts an open transport. Loop shutdown cancels unfinished operations. [`.into_result()`](../promise/error.md#handle-a-runtime-failure) reports `xpp::AsyncError::Cancelled`.

## Flow control and cancellation

| Operation | Behavior |
| --- | --- |
| `socket.messages()` | Creates the single reader across all copies. Release the first stream and its pulls before creating another. A second live reader is fatal by default and throws `std::logic_error` with xpp exceptions enabled. |
| `messages.next_result()` | A complete message fills one slot and pauses incoming delivery. Taking the message resumes reads. Dropping a waiting pull releases its waiter and preserves the slot. |
| `socket.send(message)` | Starts on first poll. One writer can wait at a time. Another receives `Error::Kind::Busy`. Success means the local queue drained. Peer acknowledgement requires an application reply. |
| `socket.close(code)` | Starts on first poll, defaults to 1000 and waits for the peer or the close deadline. Only one close waiter can be active. |
| `socket.abort()` | Ends the connection immediately with local code 1006. |

A cancelled write may already have handed a frame to the transport. The next send waits for those bytes to drain. Retrying the original message can deliver it twice. Dropping a close waiter after submission also leaves the handshake running.

Use `Message::text` for UTF-8 and `Message::binary` for arbitrary `xpp::Bytes`. `data()` borrows the message's bytes. Copy the `Bytes` value to retain them independently. Empty messages are valid. Ping, Pong and fragmentation are handled below the message stream.

`xpp::ws::Options` applies independently to each endpoint.

| Field | Default | Scope |
| --- | ---: | --- |
| `max_message_bytes` | 1 MiB | Incoming message, including reassembly and decompression |
| `max_write_bytes` | 1 MiB + 14 | Outgoing data frame including header and client mask |
| `connect_timeout_ms` | 10000 | Client handshake, with zero selecting the default |
| `close_timeout_ms` | 5000 | Close handshake, with zero selecting the default |

Both byte limits must be positive. Choose a write budget that includes the frame header. Invalid outgoing text or a frame exceeding that budget fails the send and leaves the socket usable. An oversized incoming message closes the connection with 1009.

After queued data, 1000, 1001 and an empty Close frame (1005) give clean EOF. Other terminal conditions produce one error followed by EOF. Inspect `error.kind`, `error.code` and `error.reason`, or query the socket with `close_code()` and `close_reason()`. `is_open()` becomes false when closing starts. A missed close deadline ends with local code 1006. [Server shutdown](server.md#graceful-shutdown) initiates a 1001 close on upgraded sessions.

Return `xpp::task::scope(fn)` from the WebSocket handler to tie child tasks to the session. Submit those children with `group.spawn` or `group.spawn_local`. When the session is cancelled, the server waits for the scope's children and their cleanup. A peer can receive the Close frame before `serve()` completes. Independent tasks submitted with `xpp::spawn` have their own lifetime.

## Chat rooms

Build [the example targets](../#build-the-example-applications) and run the chat server.

```sh
build11/libxpp/xpp_chat 8080
```

Open `http://127.0.0.1:8080/` in two tabs and join the same room. The page uses `/chat/:room` and the same router serves `/health`. Room names contain 1 to 32 ASCII letters, digits, underscores or hyphens.

Each room uses a [broadcast channel](../channels/broadcast.md) with 64 slots. Each participant has an independent writer. A lagged receiver or a write exceeding two seconds closes that session with 1013. Other participants keep receiving. Frames carrying binary messages get 1003 and messages over 4096 bytes get 1009. When the last participant leaves, the room releases its history. SIGINT or SIGTERM starts a 1001 close and gives the service up to two seconds to finish.
