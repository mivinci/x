# Drop browser file transfer

The `xpp_drop` example shares files over [WebRTC DataChannels](rtc.md) by default. The host serves the page and exchanges signaling over a WebSocket. For a minimal build, select `-DX_COMPONENTS='rtc;http;fs;json'`.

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

The test interrupts signaling before the first answer and reconnects to the same share. It then checks access from a second tab, cancels a partial upload and verifies the bytes in both directions. It closes the DataChannel before the page receives a download chunk, an upload acknowledgement and the final confirmation. Each reconnect must resume at the stored offset. It then drops the final confirmation again and cancels, which must report the saved file. A fresh page then checks that the destination is occupied.

Add `--idle` to pause an upload for 65 seconds. The test verifies that the original peer connection stays open and the browser receives and answers ICE checks during the pause.

To verify both legs through a UDP TURN server, set the three `XPP_TURN_*` variables above and run the test with `--relay-only`. It checks the selected candidate pair in the browser's WebRTC statistics.

```sh
node scripts/test-xpp-drop.cjs ./build/libxpp/xpp_drop --relay-only
```
