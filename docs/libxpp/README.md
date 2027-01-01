# libxpp

libxpp is a header-only C++11 binding for libx. Asynchronous operations return `Promise<T>`. Use `.then()` in C++11 or `co_await` in C++20 to compose the same operations.

The [Core and Serde components](../packages.md) provide containers, strings, smart pointers,
value types and binary serialization for C++11 programs. Use `<xpp/core.h>` to import the
foundation types together and `<xpp/serde/protobuf.h>` for the Protobuf codec.

Include a module header such as `<xpp/ws.h>` for its public API, or select just the client with `<xpp/ws/connect.h>` or the server upgrade with `<xpp/ws/upgrade.h>`. For HTTP, I/O and synchronization, include the component you use, such as `<xpp/http/client.h>`, `<xpp/io/buf_reader.h>` or `<xpp/sync/mpsc.h>`.

## At a Glance

The [runtime builder](promise/executor.md#start-a-runtime) defaults to the calling thread. Check the startup result, then pass a function to `block_on` to start work on the runtime's loop. The optional fiber section runs when `XPP_FIBER` is enabled.

```cpp
#include <utility>

#include <xpp/arc.h>
#include <xpp/fiber.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/string.h>

using Count = xpp::Result<int, xpp::String>;

Count checked_count(int value) {
    if (value < 0) return Count(xpp::err, xpp::String::from_utf8("negative count").unwrap());
    return Count(xpp::ok, value);
}

xpp::Promise<int> fetch_value() {
    return xpp::work([] { return 21; });
}

xpp::Promise<int> compute(xpp::Promise<int> input) {
#if XPP_HAS_COROUTINES
    int raw = co_await std::move(input);
    co_return raw * 2;
#else
    return input.then([](int raw) { return raw * 2; });
#endif
}

int main() {
    auto runtime = xpp::Runtime::builder().build();
    if (!runtime) return 1;
    int result = runtime->block_on([] { return compute(fetch_value()); });
    XPP_ASSERT(result == 42, "expected twice the fetched value");
    auto count = checked_count(result);
    if (count.is_err()) return 2;
    xpp::Option<xpp::Arc<int>> cached(xpp::Arc<int>::make(count.unwrap()));
    XPP_ASSERT(cached && *cached.as_deref() == 42, "expected a cached count of 42");

#if XPP_FIBER
    int sum = runtime->block_on([] {
        return xpp::fiber([]() -> int {
            int a = xpp::work([] { return 10; }).await();
            int b = xpp::work([] { return 32; }).await();
            return a + b;
        });
    });
    XPP_ASSERT(sum == result, "fiber sum differs from the computed result");
#endif
}
```

`fetch_value()` submits the worker before either version of `compute` receives its promise. The chain runs its callback once the input is ready. The coroutine starts on its first poll and suspends if it needs to wait for the input.

The root task returns a promise and `block_on` returns its result to `main`. Inside tasks, use `.then()` or `co_await`. The fiber above can call `.await()` because it has its own stack. A blocking wait on a callback stack fails before polling. See [Waiting for a promise](promise/await.md).

xpp disables exceptions by default. Applications that use exceptions must catch them inside callbacks passed to xpp or [enable exception propagation](promise/error.md#choose-an-exception-mode) in every translation unit.

## Returning several values

Channel constructors and `xpp::async<T>()` return an `xpp::Pair<A, B>` with public `first` and `second` members. [`xpp::all()`](promise/combinators.md) collects heterogeneous values in an `xpp::Tuple<T...>`. Both store their elements inline and support structured bindings from C++17.

```cpp
#include <xpp/pair.h>
#include <xpp/tuple.h>

int main() {
    auto range = xpp::make_pair(4, 9);
    auto values = xpp::make_tuple(range.first, range.second, true);
    return xpp::get<2>(values) && xpp::get<1>(values) == 9 ? 0 : 1;
}
```

The factories copy lvalues and move rvalues. Use an explicit reference element, such as `xpp::Tuple<int &>`, to borrow an existing object. Keep it alive as long as the reference is used. When migrating code with explicit result types, use `xpp::Pair`, `xpp::Tuple` and `xpp::get<I>`. Existing `auto` declarations and structured bindings work directly.

## Build the example applications

From the repository root, select the C++ standard in a separate build directory. The examples are explicit CMake targets. The chat and file sharing servers and the runtime example use the same C++11 source in both builds. Other examples also provide C++20 `co_await` implementations. The `xpp_rtc_echo` and `xpp_drop` targets use `xpp::rtc` and require a DTLS backend. Omit both when building with `-DX_TLS_BACKEND=none`.

```sh
cmake -S . -B build11 -G Ninja -DCMAKE_CXX_STANDARD=11 -DXPP_FIBER=OFF
cmake --build build11 --target xpp_runtime xpp_service xpp_process xpp_tracing xpp_framed_echo xpp_file_transfer xpp_http_batch xpp_http_download xpp_stream_proxy xpp_chat xpp_rtc_echo xpp_drop
cmake -S . -B build20 -G Ninja -DCMAKE_CXX_STANDARD=20
cmake --build build20 --target xpp_runtime xpp_service xpp_process xpp_tracing xpp_framed_echo xpp_file_transfer xpp_http_batch xpp_http_download xpp_stream_proxy xpp_chat xpp_rtc_echo xpp_drop
```

The programs live in `build11/libxpp/` and `build20/libxpp/`. The network examples use `runtime->block_on` to run a root task. `xpp_framed_echo` runs it on the calling thread and `xpp_stream_proxy` runs it on a worker. The servers below default to IPv4 loopback and print their address. Omit the listen port to let the OS choose it. On SIGINT or SIGTERM they stop accepting connections and give active requests up to two seconds to finish.

The network examples parse [command-line arguments](cli.md) before starting the runtime. Run `xpp_http_download --help` for the download options or `xpp_quic_echo client --help` for one subcommand. Use `--` before a filename or message that starts with a dash.

- `xpp_runtime < README.md` uses `.workers(2)` to count newline bytes while `main` reads standard input and waits for results. A [JoinSet](promise/tasks.md) keeps up to four 64 KiB blocks in flight and returns counts in completion order.
- [`xpp_service`](service.md#run-the-example) runs three reads through two replicas and demonstrates queue limits, retries and overload rejection on a paused clock.
- `xpp_framed_echo [port]` consumes [incoming connections](net/tcp.md#incoming-connections) with up to 64 active sessions. Each connection reuses one buffer and echoes a four-byte big-endian length followed by up to 1 MiB of payload. Shutdown allows a frame with a complete header to finish and closes idle sessions. See [exact transfers](io/utils.md).
- `xpp_file_transfer host:port file [file ...]` keeps up to two files in a [task group](promise/tasks.md) and verifies every echoed frame against the input. Each file gets five seconds from the start of its task. The first failure or timeout [cancels](channels/cancellation_token.md) the other active transfer and stops admission. The program reports every path, including skipped files, and exits with a failure status if any transfer failed.
- `xpp_stream_proxy 8000 8080 --workers 4` runs a [streaming reverse proxy](http/proxy.md) on loopback. Add origins with `--upstream`, configure inbound TLS with `--cert` and `--key`, and use `--http3` to share that port with QUIC. The proxy holds its concurrency permit until a streaming body completes or a client disconnects.
- `xpp_chat [port]` serves a [chat page and WebSocket rooms](http/websocket.md#chat-rooms) on one port. Each connection drains a bounded broadcast subscription independently.
- [`xpp_rtc_echo`](rtc.md#build-and-run) exchanges SDP over standard input and output and echoes text and binary messages over WebRTC. Add `--answer` to receive the first offer or `--restart` to restart ICE after the first echo.
- `xpp_drop --send README.md --receive reply.bin` prints a [file sharing link](drop.md#share-files-with-a-browser). The browser and the host transfer file chunks over a WebRTC DataChannel and resume after a disconnect.
- `xpp_http_batch URL [URL ...]` keeps up to four URLs in [bounded traversal](promise/combinators.md#bounded-traversal). Two permits cover GET requests through the final byte. Each attempt has a 500 ms deadline. It counts complete buffered responses directly and sums [body chunks](http/body.md#reading-chunks) with `fold` for streaming responses. Timeouts and HTTP 502, 503 and 504 trigger up to two retries with delays of 25 and 50 ms. Results print as the batch observes each completion.
- [`xpp_http_download`](#download-files) streams up to two responses to disk at once, with per-file limits, progress, retries and graceful shutdown.
- [`xpp_process -- PROGRAM [ARG ...]`](process.md#run-the-example) runs a command with a deadline and a combined output limit, then forwards both output streams and the exit code.
- [`xpp_tracing [--log FILE] [--trace FILE] [--sample RATE]`](tracing.md#run-the-example) emits typed events and spans on a two-worker Runtime. Console and JSON file filters are independent; optional Perfetto output records complete spans and native scheduler events when full native tracing is enabled.
- [`xpp_flight_recorder OUTPUT.json`](tracing.md#flight-recorder) captures a four-worker task group for inspection in Perfetto or the offline task report. Build with `X_TRACING=ON`.

With the optional protocol backends enabled, build [`xpp_quic_echo`](quic.md) for bidirectional QUIC streams, [`xpp_http3`](http/server.md#http3) for a router serving HTTPS over TCP and QUIC on the same port, or [`xpp_webtransport_echo`](webtransport.md) for reliable streams and datagrams on a browser session.

Start the echo server in one terminal and run the client in another from the repository root. The client uses [`io::copy_counted<65536>`](io/utils.md#byte-counts-and-limits) to send frames of up to 64 KiB. An empty input verifies zero bytes. The two builds use the same wire format.

```sh
build11/libxpp/xpp_framed_echo 9090
```

```sh
build20/libxpp/xpp_file_transfer 127.0.0.1:9090 CMakeLists.txt libxpp/examples/file_transfer.cpp
```

With a local HTTP server on port 8000, run the proxy in one terminal and the client in another.

```sh
build11/libxpp/xpp_stream_proxy 8000 8080
```

```sh
build20/libxpp/xpp_http_batch http://127.0.0.1:8080/ http://127.0.0.1:8080/
```

### Download files

Pass one or more URL and destination pairs. This example assumes the HTTP server on port 8000 serves the repository root. Choose new destination names in an existing directory.

```sh
build20/libxpp/xpp_http_download --max-bytes 1048576 --timeout-ms 5000 \
  http://127.0.0.1:8000/CMakeLists.txt build-config.txt \
  http://127.0.0.1:8000/libxpp/examples/http_download.cpp download-example.cpp
```

Each GET requires HTTP 200. Redirects and partial responses fail. Each attempt has a 30-second deadline by default. `--timeout-ms` (`-t`) accepts 1 through 4294967295 milliseconds. `--max-bytes` (`-m`) sets an inclusive limit per file, defaulting to `UINT64_MAX`. A limit of zero accepts only empty bodies. The program prints progress to standard error at intervals of at least 1 MiB and writes a final byte and attempt count to standard output for each saved file.

Timeouts, interrupted bodies, connection or transport I/O failures and HTTP 502, 503 and 504 allow two retries after 25 and 50 ms. Each attempt starts fresh. A size violation or local file error ends that download. Other files can still complete.

Each attempt streams through a 64 KiB copy buffer to a temporary file in the destination directory. After EOF and a successful close, a POSIX hard link publishes the complete file. An existing name causes the link to fail, preserving the original. The filesystem must support hard links. The temporary name is removed on success, failure or cancellation.

SIGINT or SIGTERM stops new downloads and retries. Current attempts get up to two seconds to finish before the program drops them. An interrupted batch or any failed file produces a nonzero exit status.

## Design

- **Scheduling** — `Runtime::block_on` runs a root on the calling thread or on one pool worker. `spawn` shares work across workers, `spawn_local` pins it to the current loop and `task::scope` joins a subtree.
- **Ownership** — `Result`, `Option`, `Arc` and `Box` use C++11 value and move semantics. The caller controls the lifetime of borrowed references.
- **Storage** — With the default allocator, `Own<T>`, `Box<T>`, `Rc<T>` and `Arc<T>` each fit in one pointer. `Option<Arc<T>>` uses a null pointer for `None`. A stateful allocator can increase the size of `Own<T>` and `Box<T>`.
- **Single allocation** — `Arc::make()` allocates the control block and value together in one heap block, matching Rust's `Arc::new`.

## Modules

- [EventLoop & WaitScope](event.md) — RAII wrappers for the libx event loop
- [Promise](promise/) — Composable deferred values
  - [Chaining](promise/then.md) — `then` for any value and `and_then`, `map_ok` and `map_err` for a promised `Result`
  - [C++20 Coroutines](promise/coroutine.md) — `co_await` and `co_return` with the same promises
  - [Waiting](promise/await.md) — `.await()` at synchronous entry points and in fibers
  - [Executors and tasks](promise/executor.md) — `Executor`, `Runtime`, joining and cancellation
  - [Task scopes and cancellation](promise/structured.md) — child lifetimes, deadlines and task-local values
  - [Task groups and concurrency limits](promise/tasks.md) — `JoinSet` and `Semaphore`
  - [Error handling](promise/error.md) — domain errors, `AsyncError` and exception modes
  - [Deferred Resolution](promise/deferred.md) — `async()`, `PromiseResolver`, cross-thread
  - [Timers & Timeouts](promise/timers.md) — `after()` and `timeout()`
  - [Deterministic simulation](promise/simulation.md) — virtual nodes, workers, network faults and replay
  - [Combinators](promise/combinators.md) — `all()`, `race()`, `timeout()`, `repeat_while()`, `for_each_concurrent()`
  - [Utilities (try\_next)](promise/utils.md) — `try_next()`, sequential fall-through
  - [Custom Adapters](promise/adapter.md) — `adapt()`, `work()`, Adapter contract
  - [Internals](promise/internals.md) — PromiseNode hierarchy, poll-based model
- [Stream](stream.md) — Pull messages, connections, frames and body chunks, combine streams and bound concurrent processing
- [SQL](sql.md) — Bind parameters, stream rows and run transactions on SQLite, PostgreSQL and MySQL
- [gRPC and Protobuf](grpc.md) — Generate typed clients and handlers for unary, server-streaming, client-streaming and bidirectional calls over HTTP/2
- [Synchronization](channels/) — [asynchronous mutexes and read/write locks](channels/locks.md), [cancellation](channels/cancellation_token.md) and [bounded channel reservations](channels/mpsc.md#reserve-capacity-before-building-a-message)
- [Allocator](allocator.md) — Allocator protocol, GlobalAllocator, custom allocators
- [Arena](arena.md) — Bump allocator for short-lived objects (`Arena<N>`)
- [Smart Pointers](smart-pointers/) — `Own`, `Box`, `Rc`/`Weak`, `Arc`/`ArcWeak`, `NonNull`
  - [Own](smart-pointers/own.md) — Nullable unique ownership
  - [Box](smart-pointers/box.md) — Non-null unique ownership
  - [Rc & Weak](smart-pointers/rc.md) — Single-thread shared ownership
  - [Arc & ArcWeak](smart-pointers/arc.md) — Thread-safe shared ownership
  - [Sharing across tasks](smart-pointers/shared.md) — Captures, thread boundaries and cancellation
  - [NonNull](smart-pointers/nonnull.md) — Non-owning, non-null reference
- [Result](result.md) — Success or error (Rust Result)
- [Option](option.md) — A value or nothing (Rust Option)
- [String](string.md) — UTF-8 string (Rust String)
- [Native strings and paths](path.md) — C strings, native OS strings and `Path`/`PathBuf`
- [Vec](vec.md) — Contiguous growable array (Rust Vec)
- [Maps and sets](maps.md) — Hash tables, ordered trees and sorted vectors
- [Enum](enum.md) — Tagged union and typed dispatch with `xpp::match`
- [Command-line arguments](cli.md) — Bind options, positional values and subcommands to C++ members
- [Timer](timer.md) — Callback-based timer with pause/resume
- [Filesystem](fs.md) — Async file I/O (`File`, `stat`, `exists`, `create_dir`, `rename`)
- [Child processes](process.md) — Run a command or service in a task scope, pipe data and collect exit status
- [Service](service.md) — Shared request limits, deadlines, retries, circuit breakers, round-robin dispatch and HTTP layers
- [Tracing and structured logging](tracing.md) — Typed events, spans, bounded outputs, metrics, sampling and Perfetto traces
- [I/O](io/) — Reactive async I/O for non-blocking fds (`AsyncFd`, `read`, `write`, `Error`)
- [Net](net/) — Async TCP/UDP/DNS/URL/TLS (`TcpStream`, `TcpListener`, `UdpSocket`, `lookup_host`, `Url`, `TlsContext`)
- [QUIC streams](quic.md) — Open and accept bidirectional and unidirectional byte streams on a shared UDP socket
- [WebTransport](webtransport.md) — Accept HTTP/3 CONNECT sessions, open reliable streams and exchange unreliable datagrams
- [HTTP](http/) — Serve a router on a bound TCP listener, stream bodies and send client requests
  - [Reverse proxy](http/proxy.md) — Share a client and admission policy across workers
  - [WebSockets](http/websocket.md) — Upgrade a route, connect over WS or WSS and exchange messages
  - [Server-sent events](http/sse.md) — Stream events, reconnect and resume from a committed ID
- [WebRTC DataChannels](rtc.md) — Exchange descriptions, open channels, send messages and restart ICE
- [Drop browser file transfer](drop.md) — Share files with a browser and resume interrupted transfers
- [Panic](panic.md) — Assertions and the fatal error handler
- [Compiler Macros](compiler.md) — Attribute/deprecation helpers
- [Opaque Handle Wrapper](handle.md) — RAII for `XDEF_HANDLE` typedefs
