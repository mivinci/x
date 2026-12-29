# QUIC v1

The optional `xquic` target multiplexes ordered byte streams over a UDP socket. A connection authenticates its peer with TLS 1.3 and negotiates one application protocol with ALPN. Each direction of a bidirectional stream has independent flow control and termination. A unidirectional stream has a sender at its initiator and a receiver at its peer.

## Build

On Linux or macOS, install pkg-config, OpenSSL 3.5 or newer, and ngtcp2 1.24 or newer with its OpenSSL adapter. The pkg-config modules are `libngtcp2` and `libngtcp2_crypto_ossl`. For Homebrew, install `libngtcp2`, `openssl` and `pkgconf` in addition to the usual project dependencies.

```sh
cmake -S . -B build-quic -DX_QUIC=ON
cmake --build build-quic --target xquic xquic_test
ctest --test-dir build-quic -R '^xquic_test$' --output-on-failure
```

Include `<x/quic/quic.h>` and link `xquic`. The CMake target exports `X_HAS_QUIC`. It links the event loop, buffers, ngtcp2 and OpenSSL independently of the HTTP stack. `X_TLS_BACKEND` controls the ordinary TCP/TLS backend, so an application can use mbedTLS for TCP and OpenSSL for QUIC in the same build. The default `X_QUIC=OFF` skips QUIC dependency discovery.

## Connect

The client below connects to the [echo server](../libxpp/quic.md#run-the-echo-example). The numeric address selects the UDP destination. The DNS name supplies SNI and the expected certificate identity. Pass `NULL` for the name to verify the destination IP against the certificate's IP subject alternative names.

```c
#include <stdio.h>

#include <x/base/event.h>
#include <x/quic/quic.h>

int main(void) {
  xEventLoop loop = xEventLoopCreate();
  if (!loop) return 1;
  xEventLoopEnter(loop);

  const char *alpn[] = {"xpp-echo", NULL};
  xTlsConf tls = {0};
  tls.ca = "cert.pem";
  tls.alpn = alpn;
  xQuicEndpoint endpoint = NULL;
  xQuicConn conn = NULL;
  xErrno status = xQuicEndpointBind("127.0.0.1", 0, xQuicRole_Client, &tls, NULL, &endpoint);
  if (!status)
    status = xQuicEndpointConnect(endpoint, "127.0.0.1", 4433, "localhost", &conn);
  if (!status) {
    while ((status = xQuicConnStatus(conn)) == xErrno_Again)
      xEventLoopRun(loop, X_RUN_ONCE);
    if (!status) puts(xQuicConnAlpn(conn));
  }

  xQuicConnDestroy(conn);
  xQuicEndpointDestroy(endpoint);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  return status ? 1 : 0;
}
```

`xQuicEndpointBind` binds a numeric IPv4 or IPv6 address on the current [event loop](base/event.md). Port zero assigns an ephemeral port. Read it with `xQuicEndpointPort`. All destinations must use the socket's address family. A client endpoint can make several connections. A server endpoint demultiplexes incoming packets by destination connection ID.

For a client that always sends to one numeric address and port, call `xQuicEndpointPinPeer(endpoint, host, port)` before the first connection. This connects the UDP socket to that peer, lets the kernel cache its route, and enables path MTU discovery. Every handshake still checks its own server identity. Repeating the same destination succeeds. Changing it or pinning an endpoint with existing unpinned sessions returns `xErrno_Busy`.

`xQuicEndpointBind` consumes the [TLS configuration](net/tls.md) synchronously. Supply a NULL-terminated list of nonempty ALPN strings, each up to 255 bytes. The server selects the first protocol in its list that the client offers. A server requires a PEM certificate chain and key. An encrypted key uses `key_password`. Clients verify the server against the system trust roots or `ca` by default. Supplying a CA on a verifying server requires a trusted client certificate as well. Set `cert` and `key` on that client. Only fully authenticated sessions enter the server's accept queue.

## One port on several workers

Use an `xQuicDispatcher` when several loops share one server address.

1. On the listener loop, call `xQuicDispatcherBind(host, port, workers, capacity, &dispatcher)`.
   Both counts must be positive. Read the assigned port with `xQuicDispatcherPort`.
2. On each worker loop, call `xQuicEndpointJoin(dispatcher, index, &tls, &options, &endpoint)`
   with a distinct zero-based index. The endpoint consumes its server configuration
   synchronously. Register its observer as for an ordinary server. Keep the dispatcher
   alive until every join returns.
3. After all joins succeed, call `xQuicDispatcherStart(dispatcher)` on the listener
   loop. It enables UDP reads. If startup fails, release each worker's endpoint on
   its own loop and destroy the dispatcher on the listener loop.
4. Call `xQuicDispatcherDrain(dispatcher)` to stop admitting new sessions. Release
   the endpoints and finish the accepted connections on their workers. Finally
   call `xQuicDispatcherDestroy(dispatcher)` on the listener loop. Destroying
   early closes the socket and signals attached workers to close their sessions.

The listener owns UDP I/O. Each worker owns its TLS and transport sessions,
streams and timers. A valid Initial reserves a destination connection ID and
a handshake slot before the first packet leaves the listener. Retransmissions
and newly issued IDs route to that worker, including after a peer port change.
The transport still applies its own path validation.

The listener routes packets in bounded batches. A worker on the listener loop
can consume its batch directly after routing. Other workers receive a coalesced
notification. On Linux, builds with `recvmmsg` and `sendmmsg` use them for
batched reads and queued writes. A partial send leaves the suffix in FIFO order.

Each worker has `capacity` receive slots and the same number of send credits.
A full receive queue drops the assigned datagram. A full send queue keeps the
pending packet on its connection for a retry. Returning credit wakes the writer
even while the worker is processing its current receive batch. A notification
can deliver up to 64 datagrams. `xQuicDispatcherGetStats` reads a worker's active
and pending sessions, registered IDs, queue occupancy, peaks, notifications
and losses while the dispatcher is alive. Queued Initials count against both
admission limits. Use stream acknowledgements for delivery confirmation.

## Drive a connection

The endpoint queues connections with pending writes and tracks protocol
deadlines on the owning loop's monotonic clock. Idle connections only need
attention at their deadline or when new data arrives. The endpoint arms
one timer for the earliest deadline. On a paused loop, advancing the test
clock drives protocol timeouts while UDP I/O still uses real sockets.

A server with a task scheduler can give readers one turn to include an ACK
in their response. When several connections are active, the endpoint serves
those replies before processing another batch of incoming packets. The ready
queue has a budget of 64 datagrams per turn, with at most 8 per connection.
Socket backpressure keeps the encoded packet until the next writable retry.

Use and destroy handles on the loop's thread. Register one observer with `xQuicEndpointSetNotify`, `xQuicConnSetNotify` or `xQuicStreamSetNotify`. Try each operation immediately. When it returns `xErrno_Again`, wait for the relevant event and retry. Multiple notifications may arrive in one bitmask.

| Handle | Event | Operation to retry |
| --- | --- | --- |
| Server endpoint | `xQuicEvent_Readable` | `xQuicEndpointAccept` |
| Connecting session | `xQuicEvent_Connected` | `xQuicConnStatus` |
| Connection | `xQuicEvent_Readable` | `xQuicConnAccept` for each direction |
| Connection | `xQuicEvent_Writable` | `xQuicConnOpen` or `xQuicConnSendDatagram` after backpressure |
| Connection | `xQuicEvent_Datagram` | `xQuicConnRecvDatagram` |
| Stream | `xQuicEvent_Readable` | `xQuicStreamRead` or `xQuicStreamPeek` |
| Stream | `xQuicEvent_Writable` | `xQuicStreamWrite` or `xQuicStreamWriteRef` |
| Stream | `xQuicEvent_Acked` | Query `xQuicStreamAcked` for the acknowledged offset |
| Any | `xQuicEvent_Closed` | Retry every outstanding operation to obtain EOF or its error |

Drain available work until `xErrno_Again` or arrange another turn if you stop early. Notifications run outside the protocol callbacks. They may close or destroy handles. Pass `NULL` as the observer to detach it before releasing its argument. The loop drives retransmissions and deadlines even when the application pauses a stream.

## Transfer and release bytes

Open or accept with `xQuicDirection_Bidi` or `xQuicDirection_Uni`. Opening allocates a local ID. The peer sees the stream once a frame advertises it, for example through a write or an empty FIN.

- `xQuicStreamWrite` copies the accepted prefix. Advance by `nwritten`, which can be smaller than the request. `xQuicStreamWriteCapacity` reports the smaller of the stream and connection budgets. A write returning `xErrno_Again` registers interest in space becoming available.
- `xQuicStreamWriteRef` borrows the accepted immutable prefix for possible retransmission. A positive `nwritten` transfers one release obligation. The finalizer runs exactly once after the bytes can be freed, including on shutdown. The finalizer may free storage and must avoid calling QUIC functions. Zero acceptance leaves ownership with the caller.
- `xQuicStreamBuffered` and `xQuicConnBuffered` count queued and unacknowledged storage. Partial acknowledgement keeps a whole allocation charged until its last byte is safe to release. `xQuicStreamAcked` tracks confirmed payload bytes.
- `xQuicStreamRead` copies and consumes bytes. For a nonempty read, success with zero bytes means FIN. `xQuicStreamPeek` borrows a contiguous prefix until the next read, consume, stop or loop step. Call `xQuicStreamConsume` with the actual number used. Reading or consuming returns receive credit.
- A parser can use `xQuicStreamAdvance(stream, len, consumed)` to remove `len` bytes from the receive buffer while returning credit for only `consumed` bytes. For example, the [HTTP/3 server](http/server.md#http3) can process frame headers while an upload is paused. Call `xQuicStreamAdvance(stream, 0, n)` when the application takes another `n` bytes. Credit can cover the current prefix plus previously deferred bytes. An invalid count returns `xErrno_InvalidArg` and preserves both counts. Stopping or destroying the receiver returns any remaining connection credit.
- `xQuicStreamFinish` queues FIN after accepted bytes. `xQuicStreamReset` aborts sending. `xQuicStreamStop` abandons reading and asks the peer to stop. Each operation affects one direction.

## Unreliable datagrams

Set `xQuicOptions.datagram_queue` to a positive number on each endpoint before connecting. Each connection allocates its send and receive rings on first use. The queues preserve message boundaries, including empty payloads. A full receive queue drops new arrivals.

After the handshake, `xQuicConnMaxDatagramSize` gives the current payload limit. A zero limit indicates that sending is unavailable. `xQuicConnSendDatagram` copies the whole message and returns `xErrno_Again` when the send ring is full. Success means local admission. Delivery, order and retransmission are application concerns.

`xQuicConnRecvDatagram` reports the required length with `xErrno_InvalidArg` on a short buffer. The message stays queued. A parser can instead borrow a complete message with `xQuicConnPeekDatagram` and dequeue it with `xQuicConnConsumeDatagram`. The borrow ends on dequeue, connection close or the next loop step.

A protocol can tag its streams with `xQuicStreamSetGroup` and cancel the unfinished halves of an entire group with `xQuicConnAbortGroup`. Zero removes a stream from its group. Before handing a stream to the application, `xQuicStreamBeginPayload` sets the default STOP_SENDING code and makes the current send offset the start of the payload for `Buffered` and `Acked`. Flow control still counts the preface. [WebTransport](../libxpp/webtransport.md#c-api) uses these calls to manage a session on a shared HTTP/3 connection.

## Limits and shutdown

Pass `NULL` for default options. Zero fields in `xQuicOptions` select their defaults independently.

| Fields | Default | Scope |
| --- | --- | --- |
| `max_connections`, `max_pending_connections` | 256, 64 | Active connections and server handshakes plus unaccepted sessions per endpoint |
| `max_streams_bidi`, `max_streams_uni` | 64 each | Peer-initiated streams per connection, including streams awaiting acceptance |
| `stream_receive_window`, `receive_window` | 64 KiB, 1 MiB | Receive windows for a stream and its connection |
| `stream_send_buffer`, `send_buffer` | 64 KiB, 1 MiB | Retained payload per stream and connection |
| `datagram_queue` | 0 | Messages per connection in each direction. Zero disables DATAGRAM negotiation |
| `handshake_timeout_ms`, `idle_timeout_ms` | 10000, 30000 | Handshake deadline and advertised idle timeout in milliseconds |

Destroy each returned handle once. Destroying a stream finishes its sender and stops an unread receiver. Streams retain their connection, and connections retain the endpoint socket. Destroying the endpoint handle stops new accepts. To close all sessions immediately, call `xQuicEndpointClose`. Use `xQuicConnClose` for one session, with a 62-bit application code and an optional UTF-8 reason of at most 255 bytes. Wait for any required reply or delivery acknowledgement before closing.

`xQuicConnError`, `xQuicStreamReadError` and `xQuicStreamWriteError` return snapshots. Check `status` for the library error, `kind` and `code` for protocol details, and `remote` for the origin. A peer reason can contain embedded zeros. Read `reason_len` bytes. A normal peer application close with code zero preserves receive data already terminated by FIN. Destroying the owning loop cancels outstanding work with `xErrno_Cancelled`.
