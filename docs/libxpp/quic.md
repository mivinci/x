# QUIC streams

Include `<xpp/quic.h>` and enable [the QUIC transport](../libx/quic.md#build) with `-DX_QUIC=ON`. An `xpp::quic::Endpoint` binds one UDP socket to its event loop. Each authenticated `Connection` carries multiple byte streams. The application chooses the ALPN protocol and the framing of bytes on each stream.

## Run the echo example

From the repository root, build the example and generate a one-day loopback certificate in the build directory.

```sh
cmake -S . -B build-quic -DX_QUIC=ON -DCMAKE_CXX_STANDARD=11
cmake --build build-quic --target xpp_quic_echo
cd build-quic
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost \
  -addext subjectAltName=DNS:localhost,IP:127.0.0.1 \
  -keyout key.pem -out cert.pem
./libxpp/xpp_quic_echo server cert.pem key.pem 4433
```

Run the client in a second terminal from `build-quic`.

```sh
./libxpp/xpp_quic_echo client cert.pem 4433 'hello over QUIC'
```

The client verifies `localhost`, negotiates `xpp-echo`, sends the message and finishes its write direction. It checks the echoed bytes and the peer's FIN. The server accepts multiple connections and copies up to 16 bidirectional streams per connection concurrently. Omit the server port for an OS-assigned port. Use the port printed by the server in the client command.

## Connect and exchange bytes

This complete C++11 client uses the same server and certificate.

```cpp
#include <cstdio>

#include <xpp/event.h>
#include <xpp/io/utils.h>
#include <xpp/quic.h>
#include <xpp/span.h>

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);
  xpp::Vec<xpp::String> protocols;
  protocols.push(xpp::String::from_utf8("xpp-echo").unwrap());
  auto tls = xpp::net::TlsConfig::client().with_ca("cert.pem").with_alpn(protocols);
  auto endpoint = xpp::quic::Endpoint::client("127.0.0.1", 0, tls);
  if (!endpoint) return 1;
  auto connection = endpoint->connect("127.0.0.1", 4433, "localhost").await();
  if (!connection || !connection->alpn()) return 1;
  auto stream = connection->open_bi().await();
  if (!stream) return 1;

  const char message[] = "hello";
  constexpr auto len = sizeof(message) - 1;
  char reply[len];
  if (!xpp::io::write_all(*stream, message, len).await()) return 1;
  if (!stream->finish()) return 1;
  if (!xpp::io::read_exact(*stream, reply, len).await()) return 1;
  if (xpp::Span<const char>(reply) != xpp::Span<const char>(message, len)) return 1;
  char extra;
  auto eof = stream->read(&extra, 1).await();
  if (!eof || *eof != 0) return 1;
  std::puts(connection->alpn());
}
```

The address can also be an `xpp::net::SocketAddr`. Supply a DNS name to verify that identity and send SNI. By default the client verifies the destination IP. The endpoint consumes the configuration during construction. A server uses `Endpoint::server(host, port, tls, options)` with `TlsConfig::server(cert, key)` and an ALPN list. Add a trusted client CA with `TlsConfig::server(cert, key, ca)` to require mutual authentication.

## Accept and open streams

| Call | Delivers |
| --- | --- |
| `endpoint.connect(...)` | `Promise<quic::Result<Connection>>` after the handshake |
| `endpoint.incoming()` | `Stream<quic::Result<Connection>>` on a server |
| `connection.open_bi()`, `connection.open_uni()` | Promises of `quic::Result<BiStream>` and `quic::Result<SendStream>` |
| `connection.incoming_bi()`, `connection.incoming_uni()` | Independent streams of `quic::Result<BiStream>` and `quic::Result<RecvStream>` |

An open waits for the peer's stream credit. Opening a stream reserves an ID locally. A first write, FIN or reset makes it visible to the peer. Use [`next_result()`](stream.md) to distinguish a terminal error from the end of an incoming sequence.

```cpp
#include <xpp/io/utils.h>
#include <xpp/quic.h>

bool echo_one(const xpp::quic::Connection &peer) {
  auto streams = peer.incoming_bi();
  auto next = streams.next_result().await();
  if (!next || !*next) return false;
  auto &stream = next.unwrap().unwrap();
  if (!xpp::io::copy(stream, stream).await()) return false;
  return stream.finish().is_ok();
}
```

`BiStream` supports simultaneous reading and writing. `SendStream` writes and `RecvStream` reads. They work with the [I/O helpers](io/) in C++11 and the corresponding async reader and writer concepts in C++20. Send and receive concurrently for large request/response exchanges where either side can run out of window space. The echo program uses `xpp::all` for this purpose.

## Backpressure and cancellation

`read(dst, size)` and `write(src, size)` return `xpp::Promise<xpp::io::Result<size_t>>`. Advance by the returned count. A read of a nonempty buffer returns zero at EOF. Use `finish()` to queue FIN behind accepted writes. The opposite direction remains usable.

Raw buffers must stay valid until completion or cancellation. A successful write copies the accepted bytes. `write(xpp::Bytes)` can transfer immutable storage directly to the send queue. A short write copies just the accepted prefix. Retain a separate view of the original bytes if you need to retry a suffix. `buffered()` reports retained bytes on a stream or connection. `acked()` on a sender reports the acknowledged offset. [Transport options](../libx/quic.md#limits-and-shutdown) bound send queues and receive windows.

When a task drops the last handle and operation on another worker, its join waits for the owner loop to release the underlying QUIC handle. If that loop belongs to the caller, drive it through cleanup or destroy it to complete outstanding joins.

- A connect starts on first poll. Dropping its pending promise releases the attempted connection. If the owner loop opened a stream before its caller cancelled, the next open can reuse it.
- Each accept queue and each read or write direction allows one pending consumer. A second overlapping poll is fatal by default and throws `std::logic_error` with [xpp exceptions enabled](promise/error.md#choose-an-exception-mode). Multiple opens can wait for credit concurrently.
- A wake schedules another poll. Cancelling a pending `next()` or `read()`, even after a wake, leaves the item or bytes available for retry. Dropping a pending write releases its borrow. The owner loop may already have accepted bytes before the writer resumes. Retain the [operation](promise/combinators.md#resume-an-operation) across timeouts when the accepted count matters.
- A multi-step helper such as `read_exact` may already have consumed a prefix when a timeout expires. Track partial progress with individual reads when you need resumable framing.

## Errors and ownership

Handles are move-only. A [runtime task](promise/executor.md) may move between workers with its connection or stream. Keep the endpoint's loop running. It owns the protocol state and handles requests from other workers. Pending operations keep their state alive. Streams retain the transport after their connection or endpoint wrapper leaves scope.

For transfers from another worker, the caller copies raw input in chunks of at most 16 KiB. All streams of a connection share a staging limit. The owner holds incoming bytes against the receive window until a reader takes them. Only a poll on the caller's side accesses a borrowed buffer.

Releasing a stream finishes an open sender and stops unread input. Explicit `Endpoint::close()` shuts down all sessions. `Connection::close(code, reason)` closes one session. Wait for the required response before closing.

`reset(code)` aborts the sending direction. `stop(code)` asks the peer to stop sending. Inspect `write_error()` or `read_error()` for the QUIC reason after an I/O failure. `Connection::error()` returns a snapshot with `status`, `kind`, `code`, `remote` and up to `reason_len` bytes of peer detail. A normal application close with code zero ends the incoming sequence. Other connection failures deliver one error before the sequence ends.

Destroying the owner loop cancels outstanding promises. [`.into_result()`](promise/error.md#handle-a-runtime-failure) reports `xpp::AsyncError::Cancelled` in the outer result. The inner result carries the QUIC or I/O outcome.
