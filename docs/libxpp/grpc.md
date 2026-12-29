# gRPC and Protobuf

`<xpp/grpc.h>` provides `xpp::grpc::Channel` and `xpp::grpc::Server` over HTTP/2.
Generate the client and handler registrations from the same proto3 service definition.

## Generate the echo bindings

Run `protoc` from the repository root on `libxpp/bench/grpc/echo.proto`.
The `protoc-gen-xpp` plugin needs `python3` and its `protobuf` package
only at generation time.

```sh
mkdir -p generated
protoc -I libxpp/bench/grpc \
  --plugin=protoc-gen-xpp=tools/protoc-gen-xpp/protoc-gen-xpp \
  --xpp_out=generated echo.proto
```

Add `generated` to the include path and link the CMake target `xpp`.
`echo.grpc.h` defines `echo::EchoClient` and `echo::Echo`. It includes
`echo.xpp.h`, which defines `echo::Packet` and its native Protobuf codec.
Pass imported schemas as inputs too so `protoc` generates their headers.

The plugin supports nested and imported non-recursive proto3 messages and enums.
It rejects proto2, recursive messages, extensions and custom options during generation.
Fields use `xpp::Bytes` for bytes, `xpp::String` for text, `xpp::Vec<T>` for repeated
values and `xpp::Option<T>` for optional fields and singular messages. Maps store
key/value entries in a vector. The last entry for each key wins on decode.
A `oneof` uses an optional `xpp::Enum` with alternatives in declaration order.

Outside an RPC, `xpp::serde::protobuf::encode(packet)` and
`xpp::serde::protobuf::decode<echo::Packet>(bytes)` use the generated codec.
Decoded nonempty byte fields share the input `xpp::Bytes` storage.
The decoder validates and skips unknown fields. Re-encoding retains the fields
known to the generated type.

## Make a unary call

Build this C++11 program with `-fno-exceptions`. Run `./echo 2000 order-42`
to send a request ID with a two-second timeout. One
[caller-driven runtime](promise/executor.md#start-a-runtime)
binds a loopback port, runs both peers and drains the server after the call.

```cpp
#include "echo.grpc.h"

#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/cli/value.h>
#include <xpp/grpc.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/net/addr.h>
#include <xpp/net/tcp.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/task/join.h>

namespace grpc = xpp::grpc;

int main(int argc, char **argv) {
  uint64_t timeout_ms;
  if (argc != 3 || !xpp::cli::Value<uint64_t>::read(argv[1], timeout_ms)) return 1;
  grpc::CallOptions call;
  call.timeout_ms = timeout_ms;
  if (!call.metadata.insert("x-request-id", argv[2])) return 1;

  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) return 1;
  auto bound = runtime->block_on([] { return xpp::net::TcpListener::bind("127.0.0.1:0"); });
  if (!bound) return 1;
  char origin[64];
  XPP_IF_SOME(address, bound->local_addr()) {
    std::snprintf(origin, sizeof(origin), "http://127.0.0.1:%u",
                  static_cast<unsigned>(address->port()));
  }
  else {
    return 1;
  }
  xpp::http::ClientBuilder transport;
  transport.proxy("");
  auto client = echo::EchoClient::connect(origin, std::move(transport));
  if (!client) return 1;

  echo::Echo service;
  service.unary([](grpc::Context &ctx, echo::Packet packet) -> grpc::Result<echo::Packet> {
    if (!ctx.metadata().get("x-request-id"))
      return xpp::err(grpc::Status(grpc::Code::InvalidArgument, "missing request ID"));
    return xpp::ok(std::move(packet));
  });
  auto                    stop = xpp::async<void>();
  xpp::http::ServeOptions options;
  options.shutdown = std::move(stop.first);
  auto server =
    runtime->spawn(grpc::serve, std::move(*bound), std::move(service), std::move(options));

  echo::Packet packet(xpp::Bytes::from("hello"), 7);
  auto         result =
    runtime->block_on([&] { return client->unary(packet, std::move(call)).into_result(); });
  stop.second.resolve();
  auto served = runtime->block_on([&] { return server.join().into_result(); });
  if (!served || !*served || !result) return 1;
  const auto &reply = *result;
  if (!reply) return static_cast<int>(reply.unwrap_err().code());
  return reply->data == packet.data && reply->seq == packet.seq ? 0 : 1;
}
```

`connect` builds a reusable channel. The first poll starts the RPC and opens
a connection on demand. A matching reply gives exit code 0. Running
`./echo 0 order-42` expires before submission with exit code 4 (`DeadlineExceeded`).

## Generated calls and handlers

Each RPC on `echo::EchoClient` is `const` and takes a final
`grpc::CallOptions options = {}`. Here `Packet` means `echo::Packet`.

| RPC | Client method | Return type |
| --- | --- | --- |
| Unary | `unary(Packet)` | `xpp::Promise<grpc::Result<Packet>>` |
| Server streaming | `expand(Packet)` | `grpc::Messages<Packet>` |
| Client streaming | `collect(xpp::Stream<Packet>)` | `xpp::Promise<grpc::Result<Packet>>` |
| Bidirectional | `chat(xpp::Stream<Packet>)` | `grpc::Messages<Packet>` |

`grpc::Result<T>` is `xpp::Result<T, grpc::Status>`. Inspect `code()` and
`message()` on an error. A single reply requires exactly one message and
a final OK status. [`.into_result()`](promise/error.md#handle-a-runtime-failure)
wraps the RPC result in an outer result for runtime failures.

`grpc::Messages<T>` is `xpp::Stream<grpc::Result<T>>`. The first pull
starts the call. Pull one item at a time with [`next_result()`](stream.md#errors-and-end-of-stream).
It yields `Ok(Some(packet))` for data and `Ok(None)` for a clean end.
A non-OK status can arrive after valid packets. The stream yields
`Err(status)` once and then ends. With `chat`, read replies while the
upload is open. End the input stream to finish sending and drain the replies.

Register handlers on `echo::Echo` with the same method names. They take a
`Packet` for `unary` and `expand`, or `grpc::Messages<Packet>` for `collect`
and `chat`, with an optional `grpc::Context &` first. Return a `Packet` for
a single reply or an `xpp::Stream<Packet>` for a sequence. Use
`grpc::Messages<Packet>` to report a failure after sending data. Handlers
can wrap any of these outputs in `grpc::Result` and return a value or a promise.

`grpc::serve` builds a router on each HTTP worker. Workers share the registered
handlers and policy. Synchronize mutable captures and keep thread-bound state
on its owning executor. A copy of a client shares its channel's connection pool.

Use `Runtime::block_on` at a blocking entry point. Inside a task or handler,
return a promise or a [`.then()` chain](promise/then.md). In a C++20
[coroutine](promise/coroutine.md) with `XPP_HAS_COROUTINES`, use
`co_await client->unary(packet, std::move(call))` or `co_await replies.next_result()`.

## Metadata, deadlines and cancellation

Use lowercase metadata keys. `insert` takes nonempty printable ASCII without
leading or trailing spaces. `insert_bin` takes raw `xpp::Bytes` under a `-bin` key.
Read duplicates with `get_all` or `get_all_bin`. Set `ctx.headers()` before returning
a response and `ctx.trailers()` before the stream ends. The client's `on_headers`
and `on_trailers` callbacks receive owned `grpc::Metadata` on the polling task.
When the server rejects a call before sending data, a single HTTP/2 field
block can carry both the error and metadata. The channel delivers those
fields through `on_trailers`. A unary result needs exactly one message and a
successful final status.

`CallOptions::timeout_ms` starts at the first poll and covers admission
and the entire exchange. The channel sends the remaining budget in
`grpc-timeout`. The server uses the earliest of that deadline, its policy
timeout and the enclosing task deadline. Read the absolute deadline with
`xpp::service_deadline_ns()`. Expiry yields `grpc::Code::DeadlineExceeded`.

Copy an `xpp::sync::CancellationToken` into `call.cancellation` and call
`cancel()` on the token to get `grpc::Code::Cancelled`. Dropping a pending
single-reply promise or the last stream cursor cancels the call. Dropping
only a pending `next()` lets you resume reading. Between pulls, the caller
observes token cancellation on the next poll. Drop the cursor to release
an idle stream immediately.

Borrow `ctx` only while producing the reply. Use [`ctx.scope()`](http/server.md#handler-execution)
to spawn children with owned inputs. They inherit the deadline. Join the children
whose results you need. Finishing the reply, disconnecting from `grpc::serve`,
or reaching the deadline stops remaining scoped work. The request waits for cleanup.
If flow control blocks a partially written message at the deadline, the server
resets that HTTP/2 stream and frees its concurrency permit.

## Policies, discovery and TLS

Pass an [`xpp::ServicePolicy`](service.md#admission-and-cancellation) to
`service.policy(policy)` or to `channel.policy(policy)` before moving the channel
into `echo::EchoClient`. A stream holds its concurrency permit through the final
pull. A full queue or exhausted rate limit yields `ResourceExhausted`. An open
circuit yields `Unavailable`. Both `grpc::CallOptions::max_message_size` and
`service.max_message_size(bytes)` default to 4 MiB per Protobuf payload.
The codec sends uncompressed frames. Receiving a compressed frame yields
`Unimplemented`.

Pass `grpc::Endpoints` to `echo::EchoClient::connect` for discovery. Call
`replace` on any copy with a full `Vec<String>` of HTTP or HTTPS origins.
Admitted calls pick from the snapshot in round-robin order. A valid update
restarts the rotation. Invalid updates preserve it. An empty snapshot yields
`Unavailable`. In-flight calls keep their origin.

For [TLS](net/tls.md#server-credentials), build with OpenSSL or mbedTLS and
use an HTTPS origin. The peers negotiate `h2` through ALPN.
For server authentication only, set `options.tls` to
`xpp::net::TlsConfig::server(cert, key).with_skip_verify(true)`. This skips
client certificate checks on the server. The client verifies the server.
Call `transport.tls(ca_path)` before `connect` to trust a private CA.

## Tracing

Build with `X_TRACING=ON` and install a [subscriber](tracing.md#build-a-subscriber)
on the runtime. Each side records one span per RPC through final status,
including streaming calls. `rpc.method` holds the full registered method path
and `rpc.grpc.status_code` the numeric status. Dropping an unfinished call
records `Cancelled`. [Flight Recorder](tracing.md#flight-recorder) links
service admission and completion to the local span.

Spans stay local by default. Enable [distributed tracing](tracing.md#distributed-tracing)
on both runtimes to connect them. The first poll starts `grpc.client` under
the current span. The channel supplies `traceparent` and any valid `tracestate`
in HTTP/2 metadata. A [server](http/server.md#tracing) that trusts the caller
starts `grpc.server` as its child. Use `xpp::tracing::RemoteParent::Restart`
at public ingress.

The HTTP/2 transport reuses the RPC spans, avoiding duplicate `http.client`
and `http.server` spans. An HTTP request made by the handler creates its own
child span. The server records the status of validation failures before
admission, using `_OTHER` for an unknown method to avoid storing an
unregistered path.
