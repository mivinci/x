# BitTorrent protocol cores

Use `x::bt` for BitTorrent sessions and `x::utp` for individual reliable UDP streams.
Each C99 core accepts bytes and monotonic time from the host. The host owns the clock,
network, files and execution of background jobs. The [C++ driver](../libxpp/bt.md)
provides those services on an xpp event loop.

| Public header | Responsibility |
| --- | --- |
| `<x/bt/metainfo.h>` | Parse immutable v1, v2 and hybrid metadata, map file coordinates and compute piece digests |
| `<x/bt/bt.h>` | Register torrents and magnets, drive discovery and Peer Wire, schedule blocks and storage, deliver verified reads |
| `<x/utp/utp.h>` | Accept or initiate a uTP stream, process acknowledgments, loss and flow control |

## Build and test

```sh
cmake -S . -B build-bt-native -G Ninja -DX_COMPONENTS='bt;utp' -DX_TLS_BACKEND=none -DX_BUILD_TESTS=ON
cmake --build build-bt-native --target xbt_host_test xbt_test xutp_test -j 4
ctest --test-dir build-bt-native -R '^(xbt_host_test|xbt_test|xutp_test)$' --output-on-failure
```

The `xbt_host_test` target connects two C hosts with a seven-byte transport, one job
slot per session and an in-memory file. On Linux, run
`sh scripts/check-bt-io.sh build-bt-native` with `strace` installed to check the
system calls made during the exchanges.

An installed package supports `find_package(x CONFIG REQUIRED COMPONENTS bt utp)`.
Link `x::bt` and any other components used directly by the host. For example, this
constructor also uses `x::crypto` for explicit provider initialization and `x::base`
for host entropy.

```c
#include <x/base/random.h>
#include <x/bt/bt.h>
#include <x/crypto/provider.h>

xErrno create_session(xBtSession *out) {
  xBtConfig config;
  xBtConfigInit(&config);
  xErrno rc = xCryptoProviderInit();
  if (!rc) rc = xRandomBytes(config.seed, sizeof(config.seed));
  if (rc) return rc;
  return xBtCreate(&config, out);
}
```

Use a fixed seed for reproducible tests. Initialize the provider before entering a
strictly in-memory loop. Some TLS backends consult system configuration during
initialization.

## Host contract

Serialize calls on a session. Pass nondecreasing nanoseconds from a single clock.
Register an `xBtMetainfo` with `xBtAddTorrent` or pass a length-delimited URI to
`xBtAddMagnet`. A successful parse returns one reference. A successful add takes
its own reference. Release each with `xBtMetainfoRelease`. Metadata views borrow
their owning reference. The session copies add options and peer addresses.

A magnet receives an ID before metadata arrives. `xBtGetMetainfo` returns
`xErrno_Again` during collection. `xBtFindTorrent` matches the full hash for its
algorithm. After verification, both hashes of a hybrid torrent identify the same
task. If two outstanding magnets acquire the same identity, the losing task's
`DuplicateTorrent` error carries the surviving ID in `duplicate`.

Pump the following operations until no class can progress. A poll returning
`xErrno_Again` means that class has no output ready. Arrange wakes for network
readiness, worker completions, newly available capacity and the earliest deadline.

| Operation | What the host must do |
| --- | --- |
| `xBtAccept`, `xBtAttach` | Register an incoming stream or a tracker-negotiated WebRTC channel. Keep the resulting connection ID with that transport. |
| `xBtHandleRead` | Deliver ordered bytes. Retain the suffix after `consumed`. On `Again`, wait for `ResumeInput`. Report disconnection separately. |
| `xBtHandleDatagram` | Deliver one whole DHT or UDP tracker datagram with its source address and endpoint kind. |
| `xBtPollWrite` | Borrow one write. Call `xBtHandleWriteResult` exactly once before any other mutation, with the accepted stream prefix or the whole datagram. On `Again`, report zero bytes, then signal `Writable` when ready. |
| `xBtPollJob` | Pass a mask of available job kinds. Submit the returned job or report immediate rejection. Retain it through the last worker access. |
| `xBtPollEvent` | Consume snapshots, cancel jobs, close connections and resume input. A `Removed` snapshot outlives the task in the session. |
| `xBtPollRead` | Deliver one terminal result per accepted read, including cancellation. Call `xBtReadRelease` when the bytes are no longer needed. |
| `xBtPollTimeout` | Arm the absolute deadline. Call `xBtHandleTimeout` with the actual current time when due. |

Use `xBtHandleEvent` to report bound ports and transport events. Tracker and DHT
traffic have separate logical endpoints. Supply bootstrap contacts with
`xBtAddDhtNode`. For IP peers, `xBtAddress.family` is 4 or 6. IP bytes are in
network order. Ports and IPv6 scopes are in host order.

### Job ownership

A job owns its inputs independently of later session changes. Read its description
through `xBtJobGetInfo`. Only a storage read destination is writable by the host.
Run `xBtJobExecute` on a worker for metadata, proof and digest jobs. Return that
status on the session thread. Network jobs carry their own deadlines.

Settle each polled job once, then release the host reference with `xBtJobRelease`.
Report completion with `xBtHandleJobResult`. A `CancelJob` event requests
cancellation. Wait for the last physical operation to stop before reporting its
result, including when cancellation raced completion.

When a submission is rejected before it has any effect, choose one way to settle it.

- If the host can observe capacity, report `xErrno_Again` and withhold the job
  kind from the ready mask until capacity returns.
- For a timed retry, call `xBtDeferJob(session, now_ns, id, retry_ns)`. Supply a
  future absolute time below `UINT64_MAX`. This returns the slot immediately and
  holds just that job kind for the affected torrent. Drive `xBtPollTimeout` and
  `xBtHandleTimeout` through the deadline, including during shutdown.

A retry has a new job ID. After a partial write, finish the suffix or report a
storage failure. Replaying the original slice could repeat committed work.

A storage transfer covers the entire specified slice. Loop over short transfers.
Report missing data as `xErrno_NotFound` during recovery. Return a previous opaque
checkpoint at prepare time and set `scan` to check additional data already on disk.
Every candidate must pass digest verification. Set `persistent` only when the
backend can sync payload bytes and atomically commit the supplied checkpoint.
Set `published` for a read-only existing target that must be verified in place.

### Verified ranges

`xBtMapFile` maps a file offset to a prefix bounded by one piece. A v1 piece can
span files. A v2 file starts at a piece boundary. Hybrid pieces use the same
real bytes for both checks, with explicit padding synthesized for v1. Only
verified pieces whose file writes all succeeded become available. A checkpoint
advances durable bytes separately. `xBtReadAt` returns a read ID and accepts an
optional scheduling deadline. Cancel a pending demand with `xBtCancelRead`.

## uTP

Each `xUtpSocket` handles one ordered byte stream. Bind a UDP socket in the host,
choose a connection ID and initial sequence number, and call `xUtpConnect` or
`xUtpAccept`. Use `xUtpInspect` and the remote address to route datagrams. Feed
them through `xUtpHandleDatagram`. Send and receive stream prefixes with
`xUtpSend` and `xUtpRead`. A successful nonempty read request returning zero
bytes indicates EOF.

Pair every `xUtpPollWrite` success with `xUtpHandleWriteResult` for one whole
datagram. A blocked send retries after UDP writability. Drive `xUtpPollTimeout`
and `xUtpHandleTimeout` independently of BitTorrent. After `xUtpClose`, keep
driving until the socket reaches `Closed` or `Failed`, then use `xUtpDestroy`.

## Shutdown

Call `xBtClose` to begin draining, continue pumping jobs, results and events, and
call `xBtDestroy` after `Closed`. On forced shutdown, detach the host callbacks
before destroying the session. Workers and readers must release any references
they still own. They can release these references after session destruction.
