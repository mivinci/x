# <p align="center"><img src="docs/logo.png" alt="x" width="160"></p>

<p align="center">
  Foundation libraries for programming in C/C++ —<br>
  event loop, async I/O, channels, TLS, fibers, and more.
</p>

```cpp
#include <cstdio>
#include <utility>

#include <xpp/event.h>
#include <xpp/promise.h>
#include <xpp/spawn.h>
#include <xpp/sync/mpsc.h>

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto [tx, rx] = xpp::sync::mpsc::channel<int>(8);

  // Consumer task — drains the channel, prints sum
  auto consumer = xpp::spawn([rx = std::move(rx)]() mutable -> xpp::Promise<void> {
    int sum = 0;
    while (auto val = co_await rx.recv()) {
      sum += val.unwrap();           // suspends until data arrives
    }
    printf("sum: %d\n", sum);        // 210
  });

  // Two producer tasks send concurrently over the same channel
  auto p1 = xpp::spawn([tx]() mutable -> xpp::Promise<void> {
    for (int i =  1; i <= 10; i++) co_await tx.send(i);
  });
  auto p2 = xpp::spawn([tx]() mutable -> xpp::Promise<void> {
    for (int i = 11; i <= 20; i++) co_await tx.send(i);
  });

  // Wait for producers, then signal consumer
  xpp::all(std::move(p1), std::move(p2))
      .then([tx = std::move(tx)]() mutable { tx.close(); })
      .await();

  consumer.await();
}
```

Inside a task, return a `Promise` or a `.then()` chain in C++11, or use `co_await` in C++20. Synchronous `.await()` belongs at the application entry point or inside an independent `xpp::fiber`. It throws `xpp::BlockingAwaitError` inside ordinary tasks, `xpp::work` callbacks, continuations, event callbacks and coroutines, even for a ready promise.

See [Waiting for a promise](docs/libxpp/promise/await.md) and [Executors and tasks](docs/libxpp/promise/executor.md).

## Libraries

| Library | Language | Description |
|---------|----------|-------------|
| **libxpp** | C++11 | Fibers, `Promise<T>`, `Stream<T>`, channels, I/O, [QUIC streams](docs/libxpp/quic.md), HTTP, [WebSockets](docs/libxpp/http/websocket.md), [server-sent events](docs/libxpp/http/sse.md), [WebRTC DataChannels](docs/libxpp/p2p.md), smart pointers |
| **libx** | C99 | Event loop, async I/O, [QUIC v1](docs/libx/quic.md), HTTP/1.1, HTTP/2, [HTTP/3](docs/libx/http/server.md#http3), WebSocket, WebRTC, P2P, DNS, filesystem |

## Quick Start

```bash
# macOS
brew install googletest llhttp nghttp2 libusrsctp

# Linux
sudo apt install cmake libgtest-dev libnghttp2-dev libssl-dev libusrsctp-dev
```

```bash
cmake -B build && cmake --build build -j
cd build && ctest
```

## CMake Options

| Option | Default | Description |
|--------|---------|-------------|
| `X_BUILD_STATIC` | `OFF` | Build static libraries |
| `X_BUILD_TESTS` | `ON` | Build tests |
| `X_QUIC` | `OFF` | Build [standalone QUIC](docs/libx/quic.md#build) with OpenSSL 3.5+ and ngtcp2 1.24+ on Linux and macOS |
| `X_HTTP3` | `OFF` | Serve [HTTP/3 alongside HTTPS](docs/libxpp/http/server.md#http3) with `X_QUIC=ON`, TCP TLS and nghttp3 1.12+. [Client support](docs/libxpp/http/client.md#http3) depends on libcurl. |
| `X_TLS_BACKEND` | `auto` | TLS backend: `auto`, `openssl`, `mbedtls`, `none` |
| `X_DEBUG_LEVEL` | `0` | Debug log verbosity (0–3) |
| `XPP_FIBER` | `ON` | Stackful fiber scheduling for `Promise::await()` |
| `CMAKE_CXX_STANDARD` | not set | Optional C++ standard override; `xpp` requires C++11, and `co_await` examples/tests need C++20 (test scripts pass `20`) |

## Documentation

See [GitHub Pages](https://mivinci.github.io/x/) for module-level API reference.

## License

MIT
