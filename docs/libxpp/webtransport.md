# WebTransport

Use a WebTransport session to carry reliable streams and short, lossy messages between a browser and a directly reachable server. A file transfer can put commands on one bidirectional stream, file ranges on independent unidirectional streams and progress hints in datagrams.

## Build

```sh
cmake -S . -B build-wt -G Ninja -DX_TLS_BACKEND=openssl \
  -DX_QUIC=ON -DX_HTTP3=ON -DX_WEBTRANSPORT=ON -DCMAKE_CXX_STANDARD=20
cmake --build build-wt --target xpp_webtransport_echo xpp_drop -j 4
```

Link `xpp` and include `<xpp/webtransport.h>`. The target provides `X_HAS_WEBTRANSPORT`. The API also works in C++11 with exceptions disabled. The build uses the [QUIC backend](../libx/quic.md#build), nghttp3 and the [paired HTTP/3 listener](http/server.md#http3).

This implementation negotiates the browser-compatible `draft02` profile. It uses the `webtransport` extended CONNECT protocol, the `0x2b603742` setting, an explicit draft offer and response, and [HTTP Datagrams](https://www.rfc-editor.org/rfc/rfc9297.html). Endpoints that require `webtransport-h3` and `RESET_STREAM_AT` need a different wire profile.

## Accept a session

Start the echo example with a certificate and private key. It accepts the same HTTPS origin by default. To serve a page running on another origin, pass its exact serialized origin with `--origin`.

```sh
./build-wt/libxpp/xpp_webtransport_echo cert.pem key.pem 4433 --workers 4
```

Register a `CONNECT` route on a server with `.tls(...)` and `.http3()`. A session is one HTTP/3 request. Other requests can continue on that QUIC connection. The server admits one active WebTransport session per connection. Route middleware runs before acceptance. An origin mismatch receives HTTP 403.

```cpp
#include <utility>

#include <xpp/http/server.h>
#include <xpp/io/utils.h>
#include <xpp/promise.h>
#include <xpp/webtransport.h>

namespace wt = xpp::webtransport;

xpp::Promise<void> echo(wt::Result<wt::BiStream> &&item) {
  if (!item) return xpp::resolve();
  auto &stream = *item;
  return xpp::io::copy(stream, stream).then([&stream](xpp::io::Result<void> copied) {
    if (copied)
      stream.finish();
    else
      stream.reset(1);
  });
}

void routes(xpp::http::Router &router) {
  router.route("CONNECT /echo", [](xpp::http::Request request) {
    return wt::accept(std::move(request), [](wt::Session session) {
      return session.incoming_bi().for_each_concurrent(16, echo);
    });
  });
}
```

The stream visitor owns each item until its returned operation finishes. The session handler can return `void`, `wt::Result<void>` or a promise of either. Return the operation that owns your session work. Completion closes CONNECT. A peer disconnect also ends a handler waiting on an unrelated timer or channel. Server shutdown sends DRAIN and CLOSE, then bounds the HTTP/3 drain interval.

## Connect from C++

`wt::connect` copies its arguments. The first poll starts DNS and a dedicated QUIC connection. The default deadline covers DNS, TLS verification, SETTINGS and CONNECT for ten seconds. `Options::ca` selects a PEM trust file, `origin` overrides the default HTTPS origin and `timeout_ms` sets the deadline. Use a certificate valid for the URL host. An HTTP rejection carries its status in the returned error's `code`.

The following C++20 operation checks the full response and FIN against the echo handler. Use a trusted certificate for `localhost` or supply a matching trust root with `options.ca = xpp::PathBuf("cert.pem")`.

```cpp
#include <cstring>

#include <xpp/io/utils.h>
#include <xpp/promise.h>
#include <xpp/webtransport.h>

xpp::Promise<bool> exchange(xpp::webtransport::Options options) {
  auto session = co_await xpp::webtransport::connect("https://localhost:4433/echo", options);
  if (!session) co_return false;
  auto stream = co_await session->open_bi();
  if (!stream) co_return false;
  if (!co_await xpp::io::write_all(*stream, "hello", 5)) co_return false;
  if (!stream->finish()) co_return false;
  char reply[5];
  if (!co_await xpp::io::read_exact(*stream, reply, sizeof(reply))) co_return false;
  auto eof = co_await stream->read(reply, 1);
  co_return eof && *eof == 0 && std::memcmp(reply, "hello", 5) == 0;
}
```

## Streams and datagrams

| Operation | Contract |
| --- | --- |
| `open_bi()` and `open_uni()` | Asynchronously obtain a `BiStream` or `SendStream`. Opening waits for stream credit. Dropping an open after its preface became visible retires that stream. |
| `incoming_bi()` and `incoming_uni()` | Receive `Result<BiStream>` or `Result<RecvStream>` items. One pending reader per direction. Up to 32 unclaimed streams share a queue limit. |
| `max_datagram_size()` | Maximum message bytes for the current path, after the HTTP association prefix. |
| `try_send_datagram(Bytes)` | Queue a complete message. `xErrno_Again` indicates backpressure. Oversize messages yield `xErrno_InvalidArg`. |
| `datagrams()` | One pending reader. The transport queues 64 messages per direction. A full receive ring drops new arrivals. Empty messages are valid. |
| `close(code, reason)` | The first close wins. The reason can contain up to 1024 UTF-8 bytes, including embedded NULs. Read `error()` and the owned `close_reason()` after closure. |

Streams share the [QUIC I/O API](quic.md#backpressure-and-cancellation). Short writes are valid. `acked()` and `buffered()` count payload bytes after the WebTransport preface. `finish()` queues FIN. Wait for a reliable acknowledgment when the peer must have processed the data before closing the session. `reset(code)` and `stop(code)` take 32-bit application codes. A reserved wire error has kind `xQuicError_Protocol`. A clean session close ends incoming sequences, while a failure yields a final error.

Tasks can change workers. The creating loop owns the native handles. A remote datagram send has one staging slot before the transport queue. Streams and operations retain the session. A dropped receive releases its waiter, so another receive can take an already queued item. Dropping the last owner cancels an unfinished handshake or closes the session. Explicit close aborts unfinished stream directions.

## Share files with Drop

```sh
./build-wt/libxpp/xpp_drop --cert cert.pem --key key.pem \
  --send report.pdf --receive reply.zip --listen 127.0.0.1:4433
```

Open the complete printed HTTPS link in a WebTransport browser. The certificate must be trusted for the printed IP. TCP serves the page and UDP carries HTTP/3 on the same port. The link secret stays in the fragment until the browser sends it on the first bidirectional stream. One authenticated tab holds the share at a time.

Each download batch uses up to four independent 64 KiB ranges. The browser assembles ranges by offset and advances after receiving the exact lengths, FINs and the control acknowledgment. Uploads use one unidirectional stream per chunk. The next chunk waits for the host's committed offset. Pause, cancel, reconnect and final publication use the reliable control stream. Progress datagrams can arrive out of order or disappear.

Omit both TLS arguments to use [WebRTC and optional TURN](drop.md#share-files-with-a-browser).

## C API

Link `xhttp` and include `<x/http/webtransport.h>`. An HTTP/3 handler calls `xWebTransportAccept(ctx, allowed_origin, &session)`. It writes either the handshake response or an HTTP rejection. A native client calls `xWebTransportConnect(url, &options, &session)`. Each successful call transfers one handle to the application.

On the owner loop, install `xWebTransportSetNotify` and try operations immediately. `xWebTransportStatus` returns `xErrno_Again` during connection setup. Retry accepts on `xQuicEvent_Readable`, opens and sends on `xQuicEvent_Writable` and message receives on `xQuicEvent_Datagram`. Notifications coalesce. On `xQuicEvent_Closed` inspect `xWebTransportError` and borrow the complete reason with `xWebTransportCloseReason` before destruction.

`xWebTransportOpen` and `xWebTransportAcceptStream` transfer a [QUIC stream handle](../libx/quic.md#transfer-and-release-bytes). Translate reset and stop codes with `xWebTransportStreamCode` and `xWebTransportApplicationCode`. Release each stream once with `xQuicStreamDestroy`. Release the session with `xWebTransportDestroy`, including after explicit `xWebTransportClose`.
