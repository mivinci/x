# I/O Utilities

## Introduction

`xpp::io::read_all` and `xpp::io::copy` are template utility functions that work on any type with `read(void*, size_t) → Promise<ssize_t>` and `write(const void*, size_t) → Promise<ssize_t>` — duck-typed, no traits or inheritance required. Both use an 8KB internal buffer (matching Rust's `DEFAULT_BUF_SIZE`) and are poll-driven in C++11 and C++20; there is no internal `.await()`.

The operation owns its buffer and at most one pending child read or write. The reader and writer are borrowed and must remain alive and unmoved until the returned promise completes or is destroyed. Buffers borrowed by the underlying endpoint must also remain valid until their operation completes.

Use `.await()` at a synchronous entry point or in an independent `xpp::fiber`. Return or chain the promise in an ordinary `spawn` task or `.then()` callback. In a C++20 coroutine use `co_await`.

The TCP examples expect a local server on port 9090 that sends data on connection and then closes its write side. Both helpers wait for EOF. For a stream that stays open, wrap the reader in [Take](take.md) with the expected byte count. The examples assume a successful connection and writable output paths. See [TCP result handling](../net/tcp.md#result-unwrapping) and [file operations](../fs.md) for error handling.

## Example — `.await()`

```cpp
#include <xpp/fs/file.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

// Copy from TcpStream to File
auto stream = std::move(xpp::net::TcpStream::connect("127.0.0.1:9090").await()).unwrap();
auto file = xpp::fs::File::create("output.bin").await();

xpp::io::copy(stream, file).await();
```

## Example — `co_await` (C++20)

```cpp
auto stream = std::move(co_await xpp::net::TcpStream::connect("127.0.0.1:9090")).unwrap();
auto file = co_await xpp::fs::File::create("output.bin");
co_await xpp::io::copy(stream, file);
```

## API Reference

### read_all

```cpp
template <class R>
Promise<xpp::Vec<uint8_t>> read_all(R &reader);
```

Reads the entire byte stream into an `xpp::Vec<uint8_t>`. Stops when `read` returns ≤ 0: `0` is EOF, and a negative count also ends the result without throwing. Uses an 8KB buffer. The reader is borrowed; keep it alive until the promise completes.

The reader must have `read(void*, size_t) → Promise<ssize_t>`. Compatible with `TcpStream`, `fs::File` (cursor mode), and any user-defined type matching the signature.

### copy

```cpp
template <class R, class W>
Promise<void> copy(R &reader, W &writer);
```

Pipes all content from reader to writer. Uses an 8KB buffer.

The reader must have `read(void*, size_t) → Promise<ssize_t>`. The writer must have `write(const void*, size_t) → Promise<ssize_t>`.

`copy` retries short writes and resumes at the first unsent byte. It completes on read EOF (`0`). A negative read count or a zero or negative write count throws `std::runtime_error`; an I/O operation reporting more bytes than requested throws `std::logic_error`. Within a live copy, a failed write leaves the buffered suffix intact for the next poll; cancelling or dropping the copy destroys that internal suffix. When one task copies eagerly ready sources such as `repeat()` to `sink()`, the implementation yields after every 64 completed child transfers so other tasks and cancellation can run.

## Usage Examples

### Read the entire stream — `.await()`

Include `<cstdio>` for `std::fwrite` and `stdout`.

```cpp
auto stream = std::move(xpp::net::TcpStream::connect("127.0.0.1:9090").await()).unwrap();
auto data = xpp::io::read_all(stream).await();
if (!data.empty()) std::fwrite(data.data(), 1, data.size(), stdout);
```

### Read the entire stream — `co_await` (C++20)

```cpp
xpp::Promise<void> fetch() {
    auto stream = std::move(co_await xpp::net::TcpStream::connect("127.0.0.1:9090")).unwrap();
    auto data = co_await xpp::io::read_all(stream);
    if (!data.empty()) std::fwrite(data.data(), 1, data.size(), stdout);
}
```

### Copy from TcpStream to File — `.await()`

```cpp
auto stream = std::move(xpp::net::TcpStream::connect("127.0.0.1:9090").await()).unwrap();
auto file = xpp::fs::File::create("response.txt").await();
xpp::io::copy(stream, file).await();
```

### Copy from TcpStream to File — `co_await` (C++20)

```cpp
xpp::Promise<void> download() {
    auto stream = std::move(co_await xpp::net::TcpStream::connect("127.0.0.1:9090")).unwrap();
    auto file = co_await xpp::fs::File::create("response.txt");
    co_await xpp::io::copy(stream, file);
}
```

### Read from File cursor — `.await()`

```cpp
auto file = xpp::fs::File::open("data.txt").await();
char buf[16];
ssize_t n = file.read(buf, sizeof(buf)).await();  // cursor advance
auto rest = xpp::io::read_all(file).await();       // cursor to EOF
```

### Read from File cursor — `co_await` (C++20)

```cpp
xpp::Promise<void> process() {
    auto file = co_await xpp::fs::File::open("data.txt");
    char buf[16];
    ssize_t n = co_await file.read(buf, sizeof(buf));
    auto rest = co_await xpp::io::read_all(file);
}
```
