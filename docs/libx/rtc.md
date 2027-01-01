# WebRTC protocol core

The C99 core exchanges data through memory. A host drives each instance serially, supplies monotonic time and random input, and owns transport handles, DNS, timers and signaling. The [C++ driver](../libxpp/rtc.md) supplies those services for xpp applications.

| Header | Link target | Application data |
| --- | --- | --- |
| `<x/rtc/ice.h>` | `x::ice` | Native UDP datagrams on a nominated ICE path |
| `<x/rtc/peer_connection.h>` | `x::rtc` | WebRTC text and binary messages on SCTP streams over DTLS |

## Build a protocol component

The default build includes both components. With `X_TLS_BACKEND=none`, native ICE uses built-in hashes. To build either protocol independently of the C++ network driver, select its component explicitly.

```sh
cmake -S . -B build-ice -G Ninja -DX_COMPONENTS=ice -DX_TLS_BACKEND=none -DX_BUILD_TESTS=ON
cmake --build build-ice --target xice_test
ctest --test-dir build-ice -R '^xice_test$' --output-on-failure

cmake -S . -B build-rtc-core -G Ninja -DX_COMPONENTS=rtc -DX_TLS_BACKEND=openssl -DX_BUILD_TESTS=ON
cmake --build build-rtc-core --target xice_test xrtc_protocol_test xrtc_test
ctest --test-dir build-rtc-core -R '^(xice_test|xrtc.*_test)$' --output-on-failure
```

An installed C package uses `find_package(x CONFIG REQUIRED COMPONENTS rtc)` and `target_link_libraries(app PRIVATE x::rtc)`. The component includes ICE, an in-tree SCTP implementation and DCEP. Select OpenSSL or mbedTLS for DTLS 1.2. Each association owns its own timers, retransmission queues and stream state.

## Migrating C applications

The former `xp2p` library and its event-loop callbacks have been removed. For datagrams, move from `xIceAgent` to `xRtcIceTransport` and link `x::ice`. For DataChannels, move from `xPeerConnection` to `xRtcPeerConnection` and link `x::rtc`. The application now feeds received packets and timeouts to the C core and drains its outputs. The [C++ driver](../libxpp/rtc.md) implements that contract on an xpp runtime.

## Host contract

1. Create a peer with `xRtcPeerCreate`. The initiator registers a channel with `xRtcPeerCreateDataChannel` and commits an offer with `xRtcPeerSetLocalDescription`. Supply a fresh 32-byte seed from a secure random source. A preview from `xRtcPeerCreateDescription` can also be committed explicitly. Release a preview with `xRtcSignalRelease`.
2. Drain `xRtcPeerPollEvent`. A `Gather` event requests host work for its generation. Bind UDP endpoints and supply their actual addresses and nonzero IDs through `xRtcPeerHandleEvent`. Submit each resolved STUN address and each dedicated TURN endpoint. Signal `GatherDone` once all external inputs have arrived.
3. Relay `Signal` events in order. The receiving peer calls `xRtcPeerApplyRemoteSignal`. After accepting an offer, it calls `xRtcPeerSetLocalDescription` to generate its answer. Copy event data needed for asynchronous signaling before calling `xRtcPeerEventRelease`.
4. Drain `xRtcPeerPollWrite`. Submit the entire datagram or TURN frame. Immediately call `xRtcPeerHandleWriteResult` with the returned operation ID. The pointer is borrowed until that call. An asynchronous writer must copy the frame before returning success. On `xErrno_Again` arrange a `Writable` event for the same generation and endpoint. A stream writer owns the remaining suffix once it accepts a partial write.
5. Feed received datagrams or TURN stream bytes through `xRtcPeerHandleRead`. Pass the generation, endpoint and source address, including port and IPv6 scope. A `Release` event returns the endpoint to the host. Stop forwarding late callbacks from that endpoint.
6. Submit complete messages through `xRtcPeerHandleWrite`. `xRtcPeerCanWrite` reports current capacity. A successful submission copies the payload. Receive through `xRtcPeerPollRead`, passing zero to read any channel. Release each owned result once with `xRtcMessageRelease`. Empty text and binary messages are valid.
7. Drain newly generated work after every input. Use `xRtcPeerPollTimeout` to obtain the next absolute deadline. Call `xRtcPeerHandleTimeout` with the actual current time at wakeup. All timestamps are nondecreasing nanoseconds on one clock. Zero is valid. A poll returning `xErrno_Again` has no result ready.
8. Close with `xRtcPeerClose`. Drain reads, events and final writes before detaching the host. Reading channel zero releases capacity across channels and can expose more messages and close events. A completed stream reset keeps its result when a later packet aborts the association. Other channels report the cause and `failed_stage` on `ChannelClosed`. Call `xRtcPeerDestroy` after detaching the host. Owned polled messages and events can outlive it.

## Channel events and receive credit

Read the payload selected by `xRtcPeerEvent.kind`. `Signal` owns `signal.data`.
`IncomingChannel` and `ChannelClosed` carry `channel.options` and the assigned stream by value.
Use `channel_id` to identify a channel even when a later OPEN reuses its stream number.
`xRtcPeerGetChannel` keeps the snapshot available until the close event is polled.

`ChannelUpdate` coalesces changes to a live channel. When `update.readable` is set, drain
`xRtcPeerPollRead` for that ID until it returns `xErrno_Again`. A close supersedes the pending
update, so drain the ID on `ChannelClosed` as well. Passing zero reads the oldest remaining
message across all channels. A targeted read preserves the relative order of all other messages.

`queued_incoming_messages` and `queued_incoming_bytes` count the application queue bounded by
`max_incoming_messages` and `max_incoming_bytes`. Complete messages waiting for space or a DCEP
acknowledgment still consume SCTP receive credit. An empty message consumes one wire byte and
zero application bytes. Reading releases credit even without further network input. Replacing
the association preserves unread messages under their original IDs and carries their charge forward.

When a final write returns `xErrno_Again`, keep the endpoint until `Release`. Report
`Writable` or `EndpointClosed` with the same generation and endpoint. The selected endpoint's
`write_blocked` flag remains observable through ICE statistics during the retry.

## Independent ICE

`xRtcIceStart` accepts a role and seed. Exchange the credentials, candidates and end marker through `xRtcIceApplyRemoteSignal`. Each signal identifies its ICE generation by the sender's username fragment. Use `xRtcIceGetSelectedPath` to read the nominated route. A successful connectivity check may precede nomination.

Use the `xRtcIce` variants of the same polling and input calls to drive I/O. One successful `xRtcIcePollRead` transfers a whole datagram. Release it with `xRtcIceDatagramRelease`. The native path reserves STUN framing. DTLS demultiplexing belongs to the WebRTC peer. The send budget and receive limit are independent. The default native receive limit equals the configured send budget. The WebRTC peer allows incoming DTLS datagrams of up to 2048 bytes by default.

To restart, call `xRtcIceStart` again with fresh credentials. While the new generation checks connectivity the old selected path remains eligible until consent expires. An unselected generation can be withdrawn with `xRtcIceRollback`. Keep the endpoint alive until `Release`. TURN can emit a final zero-lifetime Refresh even when the Allocate response is still in flight. Report `Writable` after a blocked release and flush the full frame before closing a stream.

## Optional ICE port checks

Port prediction and birthday checks have independent limits that default to zero.
Set them before the first ICE generation. Both peers must enable a strategy for its
extra checks to take place.

```c
#include <x/rtc/peer_connection.h>

xErrno configure_ports(xRtcPeerConnection peer) {
  const xRtcIcePortStrategy ports = {.predicted = 2};
  xErrno err = xRtcPeerSetPortStrategy(peer, &ports);
  if (err) return err;
  return xRtcPeerSetBirthdayLimit(peer, 8);
}
```

For native datagrams, call `xRtcIceSetPortStrategy` and `xRtcIceSetBirthdayLimit` before
`xRtcIceStart`. Each setter copies its limit. A restart retains the settings and gathers new
observations. A rollback also keeps the original settings. Exceeding any limit or requesting
a nonzero limit with `RelayOnly` returns `xErrno_InvalidArg`.

| Field | Maximum per generation | Local observations |
| --- | ---: | --- |
| `predicted` | 10 | At least two different STUN destinations on one IPv4 UDP endpoint. Mapped ports on one IP must change by the same nonzero signed step of at most 20 in magnitude. Missing replies, duplicates and out-of-range predictions are skipped. |
| `xRtcIceSetBirthdayLimit` | 512 | Two distinct STUN server IPv4 addresses observed from one socket, with one consistent mapped IP. One peer must observe a stable port and the other varying ports. |

The sender uses first successful request submission order, even when replies arrive out of
order. Each socket has its own observations. A change of mapped IP suppresses both strategies
for that socket. The generation shares its budget across sockets.

Forward native `PredictedPort` candidate signals with their `related` server-reflexive
address and username fragment. WebRTC carries predictions in the `xpp-predicted`
extension on the observed `srflx` candidate. Trickle publishes the mapping immediately
and may send one update for that address before the end marker. Forward the update even
when the IP and port repeat. A receiver ignoring the extensions sees the observed address.

After both end markers, ICE admits predictions tied to a signaled mapping into spare
`max_pairs` slots. Ordinary checks have priority. ICE then tries predictions on existing
sockets before starting any negotiated birthday checks. A prediction gets at most one
successful submission. A single STUN observation only contributes the observed address.

ICE keeps the original pacing and deadline and stops extra attempts on the first
validated path. The selected path still requires authenticated checks and nomination.
The candidate and mapping counters exclude hints. The pair and sent-check counters
include admitted pairs and submitted checks.

### Birthday checks

Each peer selects one eligible interface and signals its observation and budget. The peer
with varying mappings uses several local UDP sockets to reach one stable address. The
stable peer uses its original socket to check several destination ports on the observed
IP. A matching pair of ports can open a return path. The strategy stays idle if either
observation is missing, both observations agree, or ICE has validated a path.

Both peers use the smaller advertised budget, up to 512 per generation. With the default
`max_pairs` of zero, ICE allows 100 pairs plus the negotiated birthday budget. A positive
`max_pairs` caps the entire checklist, including birthday checks. Local socket availability
and the connection deadline also bound the number of attempts. At 50 ms per check, 512
attempts take about 25.6 seconds of pacing time, plus time used by earlier checks.

Each peer adds up to four targets or sockets at a time, after its earlier checks have
had a first attempt. If the varying peer published predictions, it allows 50 ms per
prediction plus 500 ms for a reply. This estimates the other peer's progress.
Each side advances independently. A blocked birthday check holds up the next batch.
Earlier predictions remain eligible for a response, and the checklist skips duplicate
destinations on the same socket.

Both peers sample birthday targets uniformly from UDP ports **1024–65535** on the
observed IPv4 address. The sampler discards values below 1024, and ICE skips the
observed port and duplicate targets. The range applies to both the initial proposal
and the targets the stable peer adds later.

For native ICE, forward `xRtcIceSignalKind_Birthday` with the sender's `ufrag` and the
complete `birthday` payload before `End`. Use `xRtcIceBirthdayLimit(&signal.birthday)`
to read the total. The varying peer lists up to 32 distinct ports in `ports`. For larger
budgets, `count` stays at 32 and `extended_limit` carries the total. After negotiation the
stable peer samples any additional targets locally. WebRTC carries
`xpp-birthday` and the optional `xpp-birthday-limit` on the same observed `srflx` candidate.
The receiver accepts older high-port proposals. Peers that enforce the former
49152 minimum need an update to accept lower ports. Forward the complete SDP or
Trickle candidate update over the authenticated signaling channel.

On the varying side, handle each `xRtcIceEventKind_BindBirthday` or
`xRtcPeerEventKind_BindBirthday` after gathering. Look up the local interface by
`generation` and `endpoint`. Bind up to `bind_count` fresh UDP sockets there. For each
successful bind, submit `xRtcIceInputKind_BirthdayEndpoint` with the same generation,
a new endpoint ID and the actual bound address. ICE uses partial batches immediately
and waits for the remaining sockets before requesting another batch. Validating a
path cancels all outstanding requests. Close rejected sockets immediately and retain
accepted ones until `Release`.
Each extra socket checks only the peer's stable address. A successful socket can become
the selected path and carry data and consent traffic for the life of the generation.

## Backend initialization

The C protocol owns no network handle, event loop or background thread. It uses memory callbacks for both DTLS backends. The supplied clock drives ICE, TURN and SCTP and the mbedTLS retransmission timer. OpenSSL also measures elapsed real time internally. Use a real clock when testing OpenSSL retransmissions.

The host's seed supplies protocol transaction and association material. The TLS provider uses its own secure entropy for keys and handshake state. When the host needs a file-free protocol loop, link `x::crypto` alongside `x::rtc` or `x::ice`. Call `xCryptoProviderInit()` from `<x/crypto/provider.h>` during process startup after setting process policy. Check for `xErrno_Ok` before starting any peers. The xpp driver calls this hook automatically on attachment.

With lazy startup, OpenSSL can read its configuration during the first hash or DTLS operation. Certificate processing can also trigger the C library's first time-zone lookup. A standalone ICE build with `X_TLS_BACKEND=none` uses built-in hashes. The initialization hook is a no-op in that configuration.

On Linux, build the tests above and run the system call check with `strace` installed. It runs each in-memory exchange twice in a fresh process for each startup mode. It reports cold file activity and secure entropy separately. It requires zero file accesses on the first exchange after host initialization and on all subsequent exchanges. Network, event-loop, timer and thread creation calls fail the check in both modes.

```sh
sh scripts/check-rtc-io.sh build-rtc-core
```
