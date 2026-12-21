# libxpp

libxpp is a header-only C++11 binding for libx. Asynchronous operations return `Promise<T>`. Use `.then()` in C++11 or `co_await` in C++20 to compose the same operations.

## At a Glance

The example uses the same worker operation and result type with both language standards. The optional fiber section runs when `XPP_FIBER` is enabled.

```cpp
#include <cassert>
#include <utility>

#include <xpp/arc.h>
#include <xpp/fiber.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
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
    xpp::EventLoop loop;
    if (!loop) return 1;
    xpp::WaitScope scope(loop);

    int result = compute(fetch_value()).await();
    assert(result == 42);
    auto count = checked_count(result);
    if (count.is_err()) return 2;
    xpp::Option<xpp::Arc<int>> cached(xpp::Arc<int>::make(count.unwrap()));
    assert(cached && *cached.as_deref() == 42);

#if XPP_FIBER
    int sum = xpp::fiber([]() -> int {
        int a = xpp::work([] { return 10; }).await();
        int b = xpp::work([] { return 32; }).await();
        return a + b;
    }).await();
    assert(sum == result);
#endif
}
```

`fetch_value()` submits the worker before either version of `compute` receives its promise. The chain runs its callback once the input is ready. The coroutine starts on its first poll and suspends if it needs to wait for the input.

Use synchronous `.await()` at the application entry point or directly in an independent fiber. Ordinary tasks return a promise or a `.then()` chain. Coroutines use `co_await`. A blocking wait on a callback stack throws `BlockingAwaitError` before polling. See [Waiting for a promise](promise/await.md).

## Build the example applications

From the repository root, select the C++ standard in a separate build directory. Each source provides a C++11 `.then()` implementation and a C++20 `co_await` implementation. The examples are explicit CMake targets.

```sh
cmake -S . -B build11 -G Ninja -DCMAKE_CXX_STANDARD=11 -DXPP_FIBER=OFF
cmake --build build11 --target xpp_framed_echo xpp_file_transfer xpp_http_batch xpp_stream_proxy
cmake -S . -B build20 -G Ninja -DCMAKE_CXX_STANDARD=20
cmake --build build20 --target xpp_framed_echo xpp_file_transfer xpp_http_batch xpp_stream_proxy
```

The programs live in `build11/libxpp/` and `build20/libxpp/`. Both servers bind to IPv4 loopback, print their address and stop on SIGINT or SIGTERM. Omit the listen port to let the OS choose it.

- `xpp_framed_echo [port]` reads a four-byte big-endian length and echoes the prefix and payload. Each connection reuses one buffer and accepts frames up to 1 MiB. See [exact transfers](io/utils.md).
- `xpp_file_transfer host:port file [file ...]` opens up to two files at a time and verifies every echoed frame against the input. Each file gets five seconds starting when it acquires a [permit](promise/tasks.md). The first failure or timeout signals [cancellation](channels/cancellation_token.md) to queued and active siblings. The program collects all reports and exits with a failure status if any transfer failed.
- `xpp_stream_proxy upstream-port [port]` forwards GET and POST to an HTTP server on `127.0.0.1`. It streams request and response bodies, preserves the upstream status and forwards selected headers. A downstream disconnect cancels the pending upstream transfer. See [streaming bodies](http/body.md).
- `xpp_http_batch URL [URL ...]` runs at most two GET attempts at once. Each 500 ms deadline covers the request and body read. Timeouts and HTTP 502, 503 and 504 trigger up to two retries with delays of 25 and 50 ms. Results print in completion order. See [task groups and permits](promise/tasks.md).

Start the echo server in one terminal and run the client in another from the repository root. The client uses [`io::copy<65536>`](io/utils.md#reading-through-eof) to send frames of up to 64 KiB. An empty input verifies zero bytes. The two builds use the same wire format.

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

## Design

- **Scheduling** — Each event loop owns a ready queue shared by fibers and spawned promises. `Runtime` runs multiple loops. A task stays on the loop that accepted it.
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
  - [Task groups and concurrency limits](promise/tasks.md) — `JoinSet` and `Semaphore`
  - [Deferred Resolution](promise/deferred.md) — `async()`, `PromiseResolver`, cross-thread
  - [Timers & Timeouts](promise/timers.md) — `after()` and `timeout()`
  - [Combinators](promise/combinators.md) — `all()`, `race()`, `timeout()`, `repeat_while()`
  - [Utilities (try\_next)](promise/utils.md) — `try_next()`, sequential fall-through
  - [Custom Adapters](promise/adapter.md) — `adapt()`, `work()`, Adapter contract
  - [Internals](promise/internals.md) — PromiseNode hierarchy, poll-based model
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
- [Vec](vec.md) — Contiguous growable array (Rust Vec)
- [Enum](enum.md) — Type-safe tagged union
- [Timer](timer.md) — Callback-based timer with pause/resume
- [Filesystem](fs.md) — Async file I/O (`File`, `stat`, `exists`, `create_dir`, `rename`)
- [I/O](io/) — Reactive async I/O for non-blocking fds (`AsyncFd`, `read`, `write`, `Error`)
- [Net](net/) — Async TCP/UDP/DNS/URL/TLS (`TcpStream`, `TcpListener`, `UdpSocket`, `lookup_host`, `Url`, `TlsContext`)
- [HTTP](http/) — Serve a router on a bound TCP listener, stream bodies and send client requests
- [Panic](panic.md) — Assert macros
- [Compiler Macros](compiler.md) — Attribute/deprecation helpers
- [Opaque Handle Wrapper](handle.md) — RAII for `XDEF_HANDLE` typedefs
