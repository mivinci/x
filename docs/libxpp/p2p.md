# WebRTC DataChannels

Include `<xpp/p2p.h>` and link the `xpp` CMake target. A `PeerConnection` negotiates one data-only WebRTC association. You can open several `DataChannel`s on it. Each channel delivers complete text or binary messages through a [stream](stream.md). The [C peer connection](../libx/p2p/pc.md) drives ICE, DTLS and SCTP on the event loop.

## Share files with a browser

From the repository root, build the POSIX example and start a share.

```sh
cmake -S . -B build -G Ninja -DCMAKE_CXX_STANDARD=11 -DX_TLS_BACKEND=openssl
cmake --build build --target xpp_drop
./build/libxpp/xpp_drop --send README.md --receive reply.bin
```

Open the complete printed link in a WebRTC browser. **Download** transfers the source to the tab. **Save file** writes the assembled download. **Choose file** sends a file back to the host, which saves it as `reply.bin`. Omit either flag for one-way sharing. Choose a new destination in an existing directory. The host opens the source once, so keep its contents stable while sharing.

The default listener uses `127.0.0.1` and an OS-assigned port. To reach the page from another device on a trusted LAN, pass `--listen 192.168.1.10:8080` with the host's actual IPv4 address. The address in the link must be reachable from the browser, including when TURN carries the file data.

The link fragment is a random bearer token. The browser sends it in the first WebSocket message. Anyone with the link can use the share while the process runs. One browser session is active at a time. Stop the host with Ctrl+C to retire the link. The WebRTC mode serves HTTP and WS. Use HTTPS and WSS through a trusted proxy on an untrusted network so the page, token and SDP fingerprints are authenticated in transit.

For a directly reachable HTTPS host, [Drop over WebTransport](webtransport.md#share-files-with-drop) uses a single HTTP/3 session for control, file ranges and progress.

### Direct connections and TURN

The example uses direct ICE candidates by default. Set `XPP_STUN_SERVER` to a `host:port` to gather a server-reflexive candidate. Configure `XPP_TURN_SERVER`, `XPP_TURN_USERNAME` and `XPP_TURN_PASSWORD` together for a UDP relay. Use a bare `host:port` for the server. With the three TURN variables set, this command exercises a relay on both ends.

```sh
./build/libxpp/xpp_drop --send README.md --relay-only --share-turn
```

`--relay-only` restricts the native peer to relay candidates. `--share-turn` includes the TURN address and credentials in the authenticated signaling exchange so the browser can use them too. Combining the flags also sets the browser's ICE transport policy to `relay`. Use short-lived credentials suitable for disclosure to the link holder.

### Progress, pauses and reconnects

The WebSocket carries signaling. Once connected, the page sends a keepalive every 20 seconds so that a long transfer or pause can outlast the signaling server's 60-second idle timeout. An ordered, reliable DataChannel carries commands and file data. Each side waits for the current 16 KiB chunk to finish before requesting or sending the next one. **Pause** takes effect at a chunk boundary. **Cancel** discards an unfinished transfer. A lost connection triggers a new negotiation.

- The tab requests downloads by byte offset and keeps the received parts in memory until it creates a Blob. Allow enough browser memory for the file.
- An upload has a random transfer ID and a declared size. On reconnect the host reports the stored byte count, including a write whose acknowledgement was lost. The browser resumes from that offset.
- The host writes a temporary file in the destination directory. After the full length arrives it syncs the file and publishes it with a hard link. An existing destination wins even if it appeared during the upload. Repeating the final confirmation for the same upload is safe. If you cancel after the file was saved, the page reports it as sent.

Resume requires the same live tab and host process. Reloading the page loses the browser's file and offset. If a previous upload is still pending, use **Cancel** after a rejected upload to discard the partial file before choosing a new one.

### Run the browser regression

The optional test uses Node.js, the `playwright` package and Chromium. With Playwright installed, run these commands from the repository root. Set `CHROME_PATH` to an installed Chromium-based browser to use it in place of Playwright's browser.

```sh
node scripts/test-xpp-drop.cjs ./build/libxpp/xpp_drop
```

The test starts a temporary share, checks access from a second tab, cancels a partial upload and verifies the bytes in both directions. It closes the DataChannel before the page receives a download chunk, an upload acknowledgement and the final confirmation. Each reconnect must resume at the stored offset. It then drops the final confirmation again and cancels, which must report the saved file. A fresh page then checks that the destination is occupied.

Add `--idle` to pause an upload for 65 seconds. The test verifies that the original peer connection stays open and the browser receives and answers ICE checks during the pause.

To verify both legs through a UDP TURN server, set the three `XPP_TURN_*` variables above and run the test with `--relay-only`. It checks the selected candidate pair in the browser's WebRTC statistics.

```sh
node scripts/test-xpp-drop.cjs ./build/libxpp/xpp_drop --relay-only
```

## Connect two native peers

This C++11 program uses host candidates gathered during offer and answer creation. The two peers pass descriptions directly in memory. Each `await()` runs at the top level of the owning `WaitScope`.

```cpp
#include <utility>

#include <xpp/event.h>
#include <xpp/p2p.h>
#include <xpp/promise.h>

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto left = xpp::p2p::PeerConnection::create();
  auto right = xpp::p2p::PeerConnection::create();
  if (!left || !right) return 1;
  auto sender = std::move(left).unwrap();
  auto receiver = std::move(right).unwrap();

  auto offer = sender.create_offer();
  if (!offer || !receiver.set_remote_description(offer.unwrap())) return 1;
  auto answer = receiver.create_answer();
  if (!answer || !sender.set_remote_description(answer.unwrap())) return 1;

  auto incoming = receiver.incoming_channels();
  auto opened = xpp::timeout(10000, sender.open_channel("notes")).await();
  if (!opened || !opened.unwrap()) return 1;
  auto channel = std::move(opened).unwrap().unwrap();
  auto accepted = incoming.next_result().await();
  if (!accepted || !accepted.unwrap()) return 1;
  auto remote = std::move(accepted).unwrap().unwrap();

  auto messages = remote.messages();
  if (!channel.send(xpp::p2p::Message::text("hello")).await()) return 1;
  auto received = messages.next_result().await();
  if (!received || !received.unwrap()) return 1;
  const auto &message = received.unwrap().unwrap();
  if (!message.is_text() || message.data() != xpp::Bytes::from("hello")) return 1;

  channel.close();
  auto end = messages.next_result().await();
  return end && !end.unwrap() ? 0 : 1;
}
```

For a remote peer, carry SDP and ICE candidates over an application signaling connection such as a [WebSocket](http/websocket.md). Protect the integrity of this exchange. Each peer verifies the other peer's DTLS certificate against the SHA-256 fingerprint in the remote SDP.

1. The offerer calls `create_offer()` and sends the returned `xpp::String`. The answerer applies it with `set_remote_description()`, calls `create_answer()` and sends its result back. The offerer applies that answer. Each peer accepts one remote description.
2. Both sides forward new records from `local_candidates()` after their description. Each record is an owned `candidate:…` string in browser format. The stream includes candidates gathered synchronously, so skip records already present in the SDP. Pass received candidates to `add_ice_candidate()`. End of stream means gathering is finished.
3. `connected()` resolves after ICE, DTLS and SCTP are ready. Multiple waits can coexist. `open_channel()` waits for the same connection and then for the remote DCEP acknowledgement. The receiving peer pulls the channel from `incoming_channels()`.

The example's `drop_signal.h` sends the offer and trickled candidates while it receives the browser's answer and candidates. A new connection needs a fresh `PeerConnection` and a new SDP exchange.

## Messages and cancellation

`messages()` returns `xpp::Stream<xpp::p2p::Result<xpp::p2p::Message>>`. `next_result()` returns a promise of a result containing an optional message. Check the result first, then the option for end of stream. Empty text and empty binary payloads are both messages. `is_text()` distinguishes them. `data()` returns a reference to owned `xpp::Bytes`. Copy those bytes to retain them beyond the message lifetime.

This C++20 coroutine echoes both message kinds. It returns the first receive or send error to its caller.

```cpp
#include <utility>

#include <xpp/p2p.h>

xpp::Promise<xpp::p2p::Result<void>> echo(xpp::p2p::DataChannel channel) {
  auto messages = channel.messages();
  for (;;) {
    auto next = co_await messages.next_result();
    if (!next) co_return xpp::p2p::Result<void>(xpp::err, next.unwrap_err());
    auto item = std::move(next).unwrap();
    if (!item) co_return xpp::p2p::Result<void>(xpp::ok);
    auto sent = co_await channel.send(std::move(item).unwrap());
    if (!sent) co_return sent;
  }
}
```

- Create, use and release peers on the owning event loop thread. Synchronous negotiation on a different loop returns `InvalidState`. Loop teardown cancels retained async operations. [`.into_result()`](promise/error.md#handle-a-runtime-failure) reports `xpp::AsyncError::Cancelled` in the outer result.
- Copies of a peer or channel share state. Operations and streams keep their endpoint alive. Each candidate, incoming-channel or message queue permits one live reader. Creating a second reader is fatal by default and throws `std::logic_error` with [xpp exceptions enabled](promise/error.md#choose-an-exception-mode). Dropping a pending `next()` unregisters its waiter and preserves unread items.
- Sending starts on the first poll. A successful send means SCTP has accepted the entire message locally. A pending send retains its payload until capacity returns. A second sender on the same channel gets `Busy`. Dropping a pending send frees the writer slot. Dropping a pending channel open closes any stream it already requested.
- `DataChannel::close()` stops new sends. Keep the peer connection alive and read the channel until EOF to drain in-flight messages. `PeerConnection::close()` tears down the whole association. If the remote peer tears down the association before the channel close handshake finishes, the reader can receive `Transport`. Receive errors follow queued messages once, then the stream ends.

## Options and limits

`PeerConnection::create(options)` copies the server settings from `xpp::p2p::Options`. Set `enable_ipv6` to gather IPv6 candidates. For TURN supply `turn_server`, `turn_username` and `turn_password` together. The username and password must each contain 1 to 127 bytes. Set `relay_only` to restrict this peer to TURN. The optional `stun_server` and `turn_server` fields take `host:port` strings.

| Per-channel option | Default | Effect |
| --- | ---: | --- |
| `max_message_bytes` | 65,536 | A larger send fails with `TooLarge`. A larger incoming message ends that channel with `TooLarge`. |
| `max_buffered_bytes` | 262,144 | Sends wait for local buffer space. A single message must fit. |
| `max_incoming_messages` | 128 | Queued messages, including empty messages. |
| `max_incoming_bytes` | 1,048,576 | Payload bytes held by the receive queue. |

Each limit must be positive. Exceeding either receive queue bound closes that channel with `QueueFull`. `max_message_size()` gives the current outgoing limit after applying the peer's SDP receive limit, the local 64 KiB transport ceiling and the two send limits. Split larger payloads at the application layer.

`xpp::p2p::ChannelOptions` defaults to ordered, reliable delivery. Set `ordered = false` for unordered delivery. Set one nonzero `max_retransmits` or `max_packet_life_time_ms` for partial reliability. Labels and the optional `protocol` must be valid UTF-8 of at most 255 bytes each. One association supports up to 64 simultaneous channels across both peers.
