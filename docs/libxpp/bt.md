# BitTorrent downloads

Use `<xpp/bt.h>` and link `xpp::bt`. One `xpp::bt::Client` drives a
[BitTorrent session](../libx/bt.md) for multiple torrents. Build the client in
an [xpp runtime](promise/executor.md#start-a-runtime). Its driver stays on the
loop that created it. Tasks on other workers can submit work and share immutable
metadata and verified bytes.

`xpp::bt::ClientBuilder::workers(n)` limits the client's dedicated verification
pool to `n` threads, started on demand. The default is two. Parsing torrent bytes
before registration and blocking file operations use the shared work pool by
default. Configure the runtime's event loops and blocking tasks separately.
See [runtime workers and work pools](promise/executor.md#isolate-synchronous-work).

## Build and run

```sh
cmake -S . -B build-bt-client -G Ninja -DCMAKE_CXX_STANDARD=11 -DX_COMPONENTS='bt;fs;http;utp'
cmake --build build-bt-client --target xpp_bt_download -j 4
./build-bt-client/libxpp/xpp_bt_download example.torrent downloads
```

The second argument is an existing parent directory. A magnet URI can replace
the torrent path. Quote it in the shell. An optional third argument supplies a
peer such as `127.0.0.1:7001` or `utp://127.0.0.1:7001`. For a WebSocket
tracker, include the WebTorrent dependencies below and pass `--webtorrent`.

| Application | CMake components | Targets to link |
| --- | --- | --- |
| TCP, HTTP(S) and UDP trackers, DHT, PEX, files | `bt fs http` | `xpp::bt` |
| Add uTP and peer-assisted connection setup | `bt fs http utp` | `xpp::bt xpp::utp` |
| Add WebTorrent | `bt fs http rtc json` | `xpp::bt xpp::rtc xpp::json` |

Combine both optional transports by selecting all six components. WebRTC
requires a DTLS backend. The base driver also works with `X_TLS_BACKEND=none`
for plaintext trackers. For an installed SDK, use
`find_package(x CONFIG REQUIRED COMPONENTS bt fs http)` for the base driver.
The current TCP listener binds IPv4 on macOS and Linux. For a native Windows
host, use the [C99 interfaces](../libx/bt.md) with the host's own transport.

## Download a file set

This C++11 program reads a torrent file, gets peers from its tracker and waits
for all files to be published. A single `block_on` drives the whole operation
on the calling thread. The root task returns a promise chain. C++20 tasks can
also use [`co_await`](promise/coroutine.md).

```cpp
#include <cstdint>
#include <utility>

#include <xpp/bt.h>
#include <xpp/fs/file.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/vec.h>

xpp::Promise<bool> publish(xpp::Bytes data, xpp::PathBuf directory) {
  auto client = xpp::bt::Client::builder().build();
  if (!client) return xpp::resolve(false);

  xpp::bt::AddOptions options;
  options.directory = std::move(directory);
  return client->add_torrent(std::move(data), std::move(options))
    .and_then([](xpp::bt::Torrent torrent) { return torrent.finished(); })
    .into_result()
    .then([client](xpp::Result<xpp::bt::Result<void>, xpp::AsyncError> done) {
      client->close();
      return client->closed().then([done](xpp::bt::Result<void> closed) {
        return done && *done && closed;
      });
    });
}

int main(int argc, char **argv) {
  if (argc != 3) return 2;
  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) return 1;
  auto result = runtime->block_on([argv] {
    return xpp::fs::read(argv[1])
      .then([argv](xpp::io::Result<xpp::Vec<uint8_t>> data) {
        if (!data) return xpp::resolve(false);
        return publish(xpp::Bytes::from(std::move(*data)), xpp::PathBuf(argv[2]));
      })
      .into_result();
  });
  return result.unwrap_or(false) ? 0 : 1;
}
```

`and_then` waits for publication only after registration succeeds.
[`into_result()`](promise/error.md#handle-a-runtime-failure) lets the cleanup
step handle both a runtime failure and a BitTorrent error. The program waits
for `closed()` before returning from `block_on`.

`add_torrent` also accepts an existing `xpp::bt::Metainfo`. Use
`client.add_magnet(uri, std::move(options))` for an `xpp::String` URI.
The returned `xpp::bt::Torrent` has a stable ID as soon as registration succeeds.
Await `metadata()` to obtain the verified file table. An early read can return
`MetadataPending`. A metainfo handle keeps `info()` and `file(id)` views alive.

`client.find(hash)` uses a full v1 or v2 identity. After verification, both
identities of a hybrid torrent refer to the same task. A duplicate registration
returns an error containing the existing task ID in `duplicate`.

## Read on demand

Choose `xpp::bt::Mode::OnDemand` before adding a torrent. A read raises the
priority of the pieces covering that range. Two readers can share a piece.
Dropping a read withdraws its demand and releases the caller's destination.
The driver can still finish a write that another reader needs. For a registered
torrent, call `prefix` from a synchronous entry point with the runtime that
owns the client. Inside a running task, return the promise chain directly.

```cpp
#include <xpp/bt.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>

using Prefix = xpp::Result<xpp::bt::Result<xpp::Bytes>, xpp::AsyncError>;

Prefix prefix(xpp::Runtime &runtime, xpp::bt::Torrent torrent) {
  return runtime.block_on([torrent] {
    return torrent.metadata()
      .and_then([torrent](xpp::bt::Metainfo) { return torrent.read_at(0, 0, 32768); })
      .into_result();
  });
}
```

`read_at` returns a verified prefix bounded by the requested size, file end,
piece boundary and session read budget. A successful empty result for a
nonempty request means EOF. For a cursor, use `torrent.reader(file, offset)`
and pass the resulting `xpp::bt::Reader` to `xpp::io::read_exact` or
`xpp::io::copy`. The cursor advances on delivery. A pending read owns the
cursor until completion or cancellation. Use `seek(offset)` between reads.

For a selected download, set `options.mode = xpp::bt::Mode::Selected` and add
zero-based file IDs with `options.files.push(id)`. The store publishes the
selected files. Any bytes needed from a neighboring file for a v1 digest stay
in the staging area. On-demand tasks stay active between reads and return
`InvalidState` from `finished()`.

## Discovery and transport

The builder's `listen` method accepts a local `xpp::net::SocketAddr`.
Await `client.listening()` to obtain the bound address. Pass explicit peers in
`options.peers` and additional tracker URLs in `options.trackers`.
Use `builder.tracker_client(http)` to supply an HTTP client with a custom CA or
timeout.

- `builder.bootstrap(node)` enables DHT and adds a bootstrap address.
  `builder.pex()` enables peer exchange. By default these sources wait until
  the client verifies the torrent's private flag.
- For a hash-only magnet that needs DHT immediately, supply a bootstrap node
  and opt into `xpp::bt::Discovery::Public`. This permits disclosing the hash
  before metadata arrives. Use `xpp::bt::Discovery::TrackerOnly` to restrict
  discovery to trackers. A private torrent uses its permitted trackers.
- Include `<xpp/bt/utp.h>` and call `builder.utp(xpp::bt::utp())` before
  `build()`. Select `xpp::bt::Transport::Utp` for a manual uTP peer. The adapter
  listens on UDP at the numeric TCP listen port.
- Include `<xpp/bt/webtorrent.h>` and call
  `builder.webtorrent(xpp::bt::webtorrent())` for WebSocket tracker signaling
  and reliable ordered [DataChannels](rtc.md). Use
  `xpp::bt::WebTorrentOptions` for ICE, buffering and offer limits.
  Browser interoperability uses v1 or a hybrid torrent's v1 identity.

Upload while downloading and continued seeding are separate opt-ins through
`options.upload` and `options.seed`. To seed an existing target, set both
`options.check_existing` and `options.seed` to true. Keep the client alive
after `finished()` to serve peers.

## Progress, storage and shutdown

`stats()` returns a snapshot. Each `states()` stream starts with the current
snapshot and coalesces changes for slow subscribers. Cancelling a pending
`next()` leaves the stream ready for another wait. A subscription keeps the
client alive until you drop it or it delivers `Failed` or `Removed`. A completed
download can still seed or pause.

`torrent.finished()` and `torrent.metadata()` observe the torrent directly.
Each wait keeps its first matching result even if the torrent is subsequently
resumed or removed. Dropping the promise withdraws only that wait. Reads and
control commands have independent admission limits. A full read queue can
return `xpp::bt::ErrorKind::Busy` while pause, resume and removal remain available.

`wire_received` counts incoming block bytes, including repeats.
`available_bytes` counts verified data after all slices have been written.
`wanted_available_bytes` counts the selected subset.
`durable_bytes` counts checkpointed bytes that passed verification.

The default store uses a hidden `.xbt-` staging directory under the parent.
It isolates each file selection, synchronizes data before replacing the resume
record and publishes the payload with an exclusive rename. A competing target
causes a storage error. Restarting rechecks staged files, including data written
after the last checkpoint. A previously published target is checked read-only.

A custom `xpp::bt::Storage` moves into `options.storage`. Its methods run on the
client loop and return promises. A read or write may transfer a prefix. The
driver retries the remainder. Keep borrowed buffers valid through settlement
and stop using them when the promise is dropped. A persistent store must
commit the supplied opaque record only after synchronizing the covered data.

When capacity is temporarily unavailable, keep the promise pending and wake it
when work can start. An immediate `xErrno_Again` or `xpp::AsyncError::WorkPoolFull`
before any transfer releases the job slot. The driver retries that job kind for
that torrent with exponential backoff from 1 to 64 ms. After a partial transfer
the same rejection produces a storage error to prevent replay.

Commands start on their first poll. `pause()` drains pending writes and saves
a checkpoint on persistent storage. `resume()` also retries recoverable storage
failures. `remove()` retires the ID after cleanup and preserves downloaded files.
Dropping a torrent handle releases that reference. The last client, torrent,
reader or active operation initiates shutdown. Call `close()` for explicit
shutdown and await `closed()` to observe cleanup failures. Multiple callers
can await the same result. These observers consume no command slots and allow
the session to shut down after its last handle is dropped.
