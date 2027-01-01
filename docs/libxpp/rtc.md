# WebRTC DataChannels

Use `<xpp/rtc.h>` and link `xpp::rtc`. A `PeerConnection` negotiates one data-only WebRTC session. The driver binds the sockets, resolves ICE servers and runs the timers on the current xpp event loop. The [C99 protocol core](../libx/rtc.md) supplies ICE, DTLS, SCTP, DCEP and message delivery.

## Build and run

The default build includes the RTC driver. To build only the driver and its dependencies, add `-DX_COMPONENTS='rtc;net'` to the configure command.

```sh
cmake -S . -B build-rtc -G Ninja -DCMAKE_CXX_STANDARD=11
cmake --build build-rtc --target xpp_rtc_echo
./build-rtc/libxpp/xpp_rtc_echo
```

The example writes an SDP offer followed by an empty line. Supply a complete browser answer on standard input, also terminated by an empty line. After negotiation, the native peer echoes messages on its `echo` channel. After a channel closes, it accepts the next browser-created channel. With `--answer`, the browser sends the first offer and opens the first channel.

Add `--restart` to exercise ICE restart after the first echo. Keep standard input open for a second complete SDP exchange. The original offerer initiates the restart. When using `--answer --restart`, have the browser call `createOffer({iceRestart: true})`. The native example waits for the next selected path and verifies that the same SCTP association and DataChannel carry the following messages.

The optional browser test uses Node.js and Playwright. It exercises both SDP roles with and without ICE restart, empty messages, fragmented binary messages up to 256 KiB, ordered bursts, zero retransmissions and channel reuse. A second channel queues 192 messages while the native application is still reading the first channel. The test checks every reply in order after reading resumes.

```sh
node scripts/test-xpp-rtc.cjs ./build-rtc/libxpp/xpp_rtc_echo
```

For an installed SDK use `find_package(x CONFIG REQUIRED COMPONENTS rtc net)` and link `xpp::rtc`. The `mbedtls` backend uses the same API. To use native datagrams, select `ice;net`, link `xpp::ice` and include `<xpp/rtc/ice_transport.h>`. [Component selection](../packages.md#select-components)

## Two peers on one runtime

This C++11 example uses real UDP on loopback. `Runtime::block_on` keeps the root task on one event loop. Create both peers inside that task and return a promise for the transfer. Complete signaling puts all candidates into the offer and answer.

```cpp
#include <utility>

#include <xpp/bytes.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/rtc.h>
#include <xpp/runtime.h>

using Done = xpp::rtc::Result<void>;

xpp::Promise<Done> forward(const xpp::rtc::PeerConnection &from, xpp::rtc::PeerConnection to) {
  auto started = from.set_local_description();
  if (!started) return xpp::resolve(std::move(started));
  return from.local_signals().next_result().and_then(
    [to](xpp::Option<xpp::rtc::Signal> item) -> Done {
      XPP_IF_SOME(signal, item) { return to.apply_remote_signal(*signal); }
      return xpp::err(xpp::rtc::error(xpp::rtc::ErrorKind::Closed));
    });
}

xpp::Promise<Done> read_hello(xpp::Option<xpp::rtc::DataChannel> incoming) {
  if (!incoming)
    return xpp::resolve(Done(xpp::err, xpp::rtc::error(xpp::rtc::ErrorKind::Closed)));
  return incoming.unwrap().messages().next_result().and_then(
    [](xpp::Option<xpp::rtc::Message> item) -> Done {
      XPP_IF_SOME(message, item) {
        if (message->is_text() && message->data() == xpp::Bytes::from("hello")) return xpp::ok;
        return xpp::err(xpp::rtc::error(xpp::rtc::ErrorKind::InvalidArgument));
      }
      return xpp::err(xpp::rtc::error(xpp::rtc::ErrorKind::Closed));
    });
}

xpp::Promise<int> run() {
  xpp::rtc::IceOptions ice;
  ice.loopback_only = true;
  auto builder = xpp::rtc::PeerConnection::builder();
  builder.ice(ice).signaling(xpp::rtc::SignalingMode::Complete);
  auto left = builder.build();
  auto right = builder.build();
  if (!left || !right) return xpp::resolve(1);
  auto channel = left->create_data_channel("files");
  if (!channel) return xpp::resolve(1);

  auto transfer = forward(*left, *right)
    .and_then([left, right] { return forward(*right, *left); })
    .and_then([channel] { return channel->opened(); })
    .and_then([channel] { return channel->send(xpp::rtc::Message::text("hello")); })
    .and_then([right] { return right->incoming_channels().next_result(); })
    .and_then(read_hello);

  return xpp::timeout(5000, std::move(transfer)).then([left, right](xpp::Option<Done> result) {
    left->close();
    right->close();
    return result && result.unwrap() ? 0 : 1;
  });
}

int main() {
  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) return 1;
  return runtime->block_on(run);
}
```

## Signaling between processes

The default `SignalingMode::Trickle` allows connectivity checks to start during gathering. Run the local signaling stream and the inbound signaling handler concurrently on both endpoints. The application supplies its own authenticated channel for SDP, fingerprints and ICE credentials.

1. The offerer calls `create_data_channel()` before its first `set_local_description()`.
2. Forward every item of `local_signals()` in order. Each generation starts with a description. The remaining candidates follow, then `EndOfCandidates`. Keep the stream open across restarts.
3. Apply each received signal with `apply_remote_signal()`. After accepting an offer, call `set_local_description()` to answer. A second offer during a local offer returns `OfferCollision`. The yielding peer calls `rollback()` and retries the incoming offer.
4. Wait for `channel.opened()` on the opening peer. Read `incoming_channels()` on the receiver. The receiver can subscribe to `messages()` after the first message arrives.

| Incoming wire value | C++ constructor |
| --- | --- |
| Session description | `Signal::offer(sdp, negotiation)` or `Signal::answer(sdp, negotiation)` |
| ICE candidate | `Signal::candidate(line, mid, index, ufrag, negotiation)` |
| End of the current generation | `Signal::end_of_candidates(mid, index, ufrag, negotiation)` |

The answer echoes the offer's negotiation ID. A zero ID denotes untagged signaling. Preserve `sdpMid`, `sdpMLineIndex` and `usernameFragment`. Candidates arriving before a description require their ICE username fragment. The current SDP codec accepts a single UDP data section and numeric IPv4/IPv6 candidates. An unsupported mDNS host candidate returns `Unsupported`. Incoming authenticated checks can establish a peer-reflexive path.

Use `create_offer()` or `create_answer()` to preview an owned draft. A draft starts gathering only when committed with `set_local_description(draft)`. Forward the committed signal from the stream.

## Flow control and shutdown

- `ChannelOptions` defaults to ordered, reliable delivery. `Reliability::max_retransmits(0)` requests a single attempt. `Reliability::max_lifetime_ms(ms)` sets a time limit. The `ordered` flag is independent.
- `send(Message)` joins its channel's FIFO on first poll. Dropping a pending send removes it from the queue. Success means local acceptance. Applications that need confirmation of remote delivery can acknowledge messages themselves.
- `try_send(const Message &)` returns `Again` during opening and backpressure. Keep the original message, await `writable(message.size())` and retry. Concurrent senders may consume capacity between these calls. An oversize message returns `TooLarge`. Pending operations also have bounded byte and message counts in `Limits`.
- One active cursor owns each message, incoming-channel or signaling stream. Cancelling an outstanding pull preserves the next item. A second cursor receives `Busy`. An error follows previously accepted items and is followed by EOF.
- `Limits::max_incoming_messages` and `max_incoming_bytes` bound the shared application queue. A reader can take its own channel's messages while another channel fills the queue. Waiting messages consume SCTP receive credit until admitted or read. The driver wakes the affected reader on arrival or close. [Receive credit](../libx/rtc.md#channel-events-and-receive-credit)
- `Limits::max_signals` bounds signaling independently of the datagram queue on both `IceTransport` and `PeerConnection`. Exhausting it reports `QueueFull` at `Stage::Signaling`.
- Each handle, stream and active operation retains the session it needs. Closing a channel drains queued sends before requesting stream reset. Close the whole peer after the application finishes its transfers. `closed()` observes the result without extending ownership. Use `.into_result()` when the owning runtime can shut down during a wait.
- A completed channel reset stays successful if the browser immediately aborts the association. Channels still active at failure report the original stage and cause. Queued messages remain readable across shutdown even when multiple channels share a full receive window.

## ICE restarts and diagnostics

The driver initializes the crypto provider when attaching to the loop. Applications with a dedicated startup phase can call `xCryptoProviderInit()` before starting their loops. [Provider startup and the Linux I/O check](../libx/rtc.md#backend-initialization)

Configure `IceOptions::servers` with `stun:`, `turn:` or `turns:` URLs. TURN entries require a username and password. `turn:host:3478?transport=tcp` selects TCP to the relay. `turns:` verifies the server using the system trust store or `IceServer::ca_file`.

`IcePolicy::All` gathers both direct and configured relay candidates. After nomination the driver keeps spare endpoints for three seconds to answer late checks, then releases unused sockets and TURN allocations. `DirectOnly` skips local TURN allocations. `RelayOnly` limits both publication and selection to local relay candidates. Each peer controls its own policy.

Both `xpp::rtc::IceTransport` and `xpp::rtc::PeerConnection` accept the same optional
IPv4 port strategy through the builder's `ice()` method. Configure the STUN servers in
`xpp::rtc::IceOptions::servers` and set the desired limits on **both peers**.

```cpp
#include <utility>

#include <xpp/rtc.h>

xpp::rtc::Result<xpp::rtc::PeerConnection> make_peer(xpp::rtc::IceOptions ice) {
  ice.ports.predicted = 2;
  ice.ports.birthday = 8;
  return xpp::rtc::PeerConnection::builder().ice(std::move(ice)).build();
}
```

Both fields default to zero and can be enabled independently. ICE tries ordinary paths,
then predictions on existing sockets, then negotiated birthday checks. Prediction needs
at least two STUN observations with a consistent port step on one socket and allows up
to 10 hints per generation. The builder rejects out-of-range limits and nonzero limits
with `xpp::rtc::IcePolicy::RelayOnly`. Forward all signals in
order, including updates to a previously signaled mapping. Allow room for these signals in
`xpp::rtc::Limits::max_signals`. Extra checks share the checklist and connection deadline
and stop when a path is validated. [Signaling and selection rules](../libx/rtc.md#optional-ice-port-checks)

Birthday checks require two distinct STUN server IPv4 addresses on each peer. When one
peer observes a stable port and the other observes varying ports on a single mapped IP,
the driver on the varying side binds extra UDP sockets. The stable side uses its original
socket to check distinct ports sampled from **1024–65535** on the observed IPv4
address. Each side uses the smaller budget, at most 512 per generation. The default
`xpp::rtc::Limits::max_pairs` of zero allows 100 pairs plus the negotiated birthday
budget. A positive value caps the entire checklist. Socket availability and the ICE
deadline can further limit the attempts. ICE adds up to four sockets or targets per
batch as checks are sent. A validated path stops further batches. The driver releases
unused sockets automatically.

For native ICE, forward `xpp::rtc::IceSignal::Kind::Birthday` with its complete `birthday`
payload. The `limit` field carries the total. A varying mapping includes the first
32 proposed ports or the full budget if smaller. The stable peer samples the rest.
`xpp::rtc::PeerConnection` carries the observation and budget in SDP and Trickle updates.
[Birthday signaling](../libx/rtc.md#birthday-checks)

Call `restart_ice()`, then submit an offer when `state().negotiation_needed` becomes true.
SDP can already be stable while ICE is selecting a path. During that interval the peer
remembers the request and coalesces repeated calls. Opening another in-band channel uses
the pending association. A still-authorized old path can carry data while the new generation
checks connectivity. Compare `state().generation` with `state().selected_path` to observe the switch.

An unchanged identity and compatible roles and ports allow the current SCTP association
and channels to survive. After replacement, read the old handle's remaining messages before
its terminal result. Use `id()` to distinguish channels that reuse the same `stream_id()`.

`Error::stage` identifies the reporting layer. A mismatched negotiation ID or retired ICE
generation reported as `xErrno_NotFound` at `Stage::Signaling` maps to `ErrorKind::StaleSignal`.
Malformed input reports `InvalidArgument`. Inspect `cause` and `generation` for the native details.

`states()` delivers an initial snapshot and coalesces later versions. `stats()` reports path selection, consent, TURN renewals, retransmission counts and handshake timestamps. With `X_TRACING=ON`, [Flight Recorder](tracing.md#flight-recorder) groups the `rtc.*` events by driver subject. Events contain logical IDs, counts and statuses.

## Migrating from P2P

The `p2p` component has been removed. Replace `<xpp/p2p.h>` with `<xpp/rtc.h>`, use `xpp::rtc` types and link `xpp::rtc`. In explicit component lists, replace `p2p` with `rtc;net`.

| Existing P2P code | RTC equivalent |
| --- | --- |
| `PeerConnection::create(options)` | `PeerConnection::builder().ice(ice).limits(limits).build()` |
| `open_channel(label)` | `create_data_channel(label)`, then `opened()` |
| SDP plus `local_candidates()` | One `local_signals()` stream containing descriptions, candidates and generation boundaries |
| `set_remote_description()` and `add_ice_candidate()` | `apply_remote_signal()` |
| Channel ID on the wire | `stream_id()` after the role is resolved |

Build `xpp_drop` for [browser file transfer, TURN and resumption](drop.md#share-files-with-a-browser).
