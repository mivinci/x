# <p align="center"><img src="docs/logo.png" alt="x" width="160"></p>

<p align="center">
  Foundation libraries for programming in C/C++ —<br>
  event loop, async I/O, channels, TLS, fibers, and more.
</p>

```cpp
#include <cstdio>
#include <utility>

#include <xpp/runtime.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task.h>

xpp::Promise<void> produce(xpp::sync::mpsc::Sender<int> tx, int first) {
  for (int i = first; i < first + 10; ++i) co_await tx.send(i);
}

int main() {
  auto runtime = xpp::Runtime::builder().workers(2).build();
  if (!runtime) return 1;
  int sum = runtime->block_on([] {
    return xpp::task::scope([](xpp::task::Scope group) -> xpp::Promise<int> {
      auto [tx, rx] = xpp::sync::mpsc::channel<int>(8);
      group.spawn(produce, tx, 1);
      group.spawn(produce, std::move(tx), 11);

      int total = 0;
      while (auto value = co_await rx.recv()) total += value.unwrap();
      co_return total;
    });
  });
  std::printf("sum = %d\n", sum);  // 210
}
```

The two producers own the last senders. The receiver drains the channel as they run, then sees the end of the stream. The scope waits for both producers and their cleanup before `block_on` returns.

The [runtime builder](docs/libxpp/promise/executor.md#start-a-runtime) starts two workers here. Omit `.workers(2)` to drive one loop on the calling thread. `xpp::spawn` submits independent work that can move between workers. `xpp::spawn_local` pins work to the current loop. Use `group.spawn` or `group.spawn_local` to share a scope's lifetime and cancellation.

In C++11, return a `Promise` or a `.then()` chain from a task. C++20 also supports `co_await`. Use synchronous `.await()` at an application entry point or inside an `xpp::fiber`. See [the C++11 runtime example](libxpp/examples/runtime.cpp), [task scopes](docs/libxpp/promise/structured.md) and [synchronous waits](docs/libxpp/promise/await.md).

## Libraries

| Library | Language | Description |
|---------|----------|-------------|
| **libxpp** | C++11 | Fibers, `Promise<T>`, `Stream<T>`, [Service](docs/libxpp/service.md), channels, I/O, [QUIC streams](docs/libxpp/quic.md), [WebTransport](docs/libxpp/webtransport.md), HTTP, [WebSockets](docs/libxpp/http/websocket.md), [server-sent events](docs/libxpp/http/sse.md), [WebRTC DataChannels](docs/libxpp/rtc.md), smart pointers |
| **libx** | C99 | Event loop, async I/O, [QUIC v1](docs/libx/quic.md), HTTP/1.1, HTTP/2, [HTTP/3](docs/libx/http/server.md#http3), WebSocket, [ICE and WebRTC](docs/libx/rtc.md), DNS, filesystem |

## Quick Start

Each release ships one [XPP SDK](docs/packages.md), `xpp-<version>.tar.gz`.
Extract it and point `CMAKE_PREFIX_PATH` at the directory containing `include/`
and `lib/`. Choose the components your program uses.

```cmake
find_package(x CONFIG REQUIRED COMPONENTS runtime)
target_link_libraries(app PRIVATE xpp::runtime)
```

For a standalone C++11 program, use `xpp::core` and `xpp::serde`. To build only
these components from source, select them at configure time.

```bash
cmake -S . -B build-core -DX_COMPONENTS="core;serde"
cmake --build build-core --target x_package
```

For the default build with tests, install the dependencies for your platform.

```bash
# macOS
brew install llhttp nghttp2 openssl

# Linux
sudo apt install cmake libnghttp2-dev libssl-dev
```

```bash
cmake -S . -B build
cmake --build build -j 4
ctest --test-dir build --output-on-failure
```

The [test runner](docs/libxpp/testing.md) ships with the C++11 headers.
Run `build/libx/x/base/xbase_test --list` to discover cases or
`build/libx/x/base/xbase_test --filter='EventLifecycle.*'` to select a suite.

The default build includes [WebRTC DataChannels](docs/libxpp/rtc.md) with in-tree SCTP.
Build `xpp_rtc_echo` for a browser echo session or `xpp_drop` for [file sharing](docs/libxpp/drop.md).

Build `xpp_bt_download` for [BitTorrent downloads](docs/libxpp/bt.md) from a torrent
file or magnet link. The [C99 protocol cores](docs/libx/bt.md) expose BitTorrent
and uTP separately for applications that supply their own I/O.

To run the [SQL example](libxpp/examples/sql.cpp), configure with
`-DX_SQL_SQLITE=ON` and build `cmake --build build --target xpp_sql_example`.
See the [SQL guide](docs/libxpp/sql.md) for pool configuration, drivers and transactions.

To install just the runtime, configure a separate directory with
`-DX_COMPONENTS=runtime`, build it, then run `cmake --install` on that directory.
Applications can use the same targets from a [relocated SDK or source checkout](docs/packages.md#use-an-installed-package).

## CMake Options

| Option | Default | Description |
|--------|---------|-------------|
| `X_COMPONENTS` | empty | Select a semicolon-separated list of [components](docs/packages.md#select-components) and their dependencies |
| `X_PACKAGE_VERSION` | `0.0.0` | Numeric project version used for CMake lookup and the SDK archive |
| `X_PACKAGE_PREFIXES` | empty | Additional installation prefixes to include in the [same SDK](docs/packages.md#build-the-sdk) |
| `X_BUILD_STATIC` | `OFF` | Build static libraries |
| `X_BUILD_TESTS` | `ON` for the default top-level build | Build tests. Explicit component lists and subprojects default to `OFF`. |
| `XPP_BUILD_TESTS` | `X_BUILD_TESTS` | Build the C++ tests and runner self-tests. |
| `X_SQL_POSTGRES` | `OFF` | PostgreSQL via libpq, linked with `xpp::pg` |
| `X_SQL_SQLITE` | `OFF` | SQLite 3.37 or later, linked with `xpp::sqlite` |
| `X_SQL_MYSQL` | `OFF` | MySQL or MariaDB Connector/C, linked with `xpp::mysql` |
| `X_QUIC` | `OFF` | Build [standalone QUIC](docs/libx/quic.md#build) with OpenSSL 3.5+ and ngtcp2 1.24+ on Linux and macOS |
| `X_HTTP3` | `OFF` | Enable the [HTTP/3 client](docs/libxpp/http/client.md#http3) and [paired HTTPS and HTTP/3 listener](docs/libxpp/http/server.md#http3) with `X_QUIC=ON`, TCP TLS and nghttp3 1.12+. |
| `X_WEBTRANSPORT` | `OFF` | Enable [WebTransport](docs/libxpp/webtransport.md) over HTTP/3 with `X_HTTP3=ON` and `X_QUIC=ON`. Includes the draft02 handshake, reliable streams and HTTP Datagrams. |
| `X_TLS_BACKEND` | `auto` | Select `auto`, `openssl`, `mbedtls` or `none`. WebRTC requires DTLS. The `none` build supports native ICE, plaintext HTTP/1.1 and h2c. |
| `X_DEBUG_LEVEL` | `0` | Debug log verbosity (0–3) |
| `XPP_BUILD_CHECK` | `OFF` | Build [xpp-check](tools/xpp-check/README.md) to check supported task submissions with Clang |
| `XPP_FIBER` | `ON` | Stackful fiber scheduling for `Promise::await()` |
| `X_TRACING` | `OFF` | Native runtime events, spans and the [Flight Recorder](docs/libxpp/tracing.md#flight-recorder) for rolling Perfetto snapshots |
| `X_SIMULATION` | `OFF` | [Deterministic simulation tests](docs/libxpp/promise/simulation.md) with virtual workers, time, TCP, UDP, DNS and schedule replay on POSIX |
| `XPP_ENABLE_EXCEPTIONS` | `OFF` | Enable C++ exception propagation through xpp. The default policy supports `-fno-exceptions` and [checked async errors](docs/libxpp/promise/error.md). |
| `CMAKE_CXX_STANDARD` | not set | Optional C++ standard override; `xpp` requires C++11, and `co_await` examples/tests need C++20 (test scripts pass `20`) |

## Documentation

See [GitHub Pages](https://mivinci.github.io/x/) for module-level API reference.

## License

MIT
