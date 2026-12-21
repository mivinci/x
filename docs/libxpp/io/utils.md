# I/O Utilities

Include `<xpp/io/utils.h>`. Readers provide `read(void*, size_t)` and writers provide `write(const void*, size_t)`. Both return `xpp::Promise<ssize_t>`. C++20 checks these signatures with the `AsyncReader` and `AsyncWriter` concepts. C++11 uses the same operations through templates.

## Exact transfers

| Operation | Completion |
| --- | --- |
| `read_exact(reader, dst, len)` | Fills exactly `len` bytes and leaves the next frame in the stream |
| `write_all(writer, src, len)` | Submits all `len` bytes, retrying short writes. Call `flush()` separately for a buffered writer |

Both return `xpp::Promise<xpp::io::Result<void>>`. I/O starts on the first poll. Keep the endpoint and the buffer alive and unmoved until the promise completes or is dropped. Each operation holds at most one pending read or write. After 64 consecutive ready transfers, it yields before starting another.

A zero length succeeds immediately, even with a null buffer. A nonzero length with a null buffer produces `InvalidInput`. A negative byte count produces `Other`. A zero write produces `WriteZero`. EOF produces `EndOfStream` before the first byte or `UnexpectedEof` after a partial read. An endpoint that reports more bytes than requested violates the API and raises `std::logic_error`. See [I/O errors](error.md).

Cancellation drops the pending child. Bytes already read into the destination or delivered to the writer stay transferred. Retrying the whole operation can skip or duplicate data. A framed protocol can close the connection when a transfer times out.

### One frame with a two-byte pipe

This complete example transfers four bytes through a pipe that can buffer only two. The reader and writer progress together, so neither side needs a blocking wait inside a callback.

```cpp
#include <cstring>
#include <tuple>
#include <utility>

#include <xpp/event.h>
#include <xpp/io/simplex.h>
#include <xpp/io/utils.h>
#include <xpp/promise_combinators.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto pipe = xpp::io::simplex(2);
    char frame[4] = {};
    auto input = xpp::io::read_exact(pipe.first, frame, sizeof(frame))
        .then([&](xpp::io::Result<void> result) {
            return result.is_ok() && std::memcmp(frame, "ping", sizeof(frame)) == 0;
        });
    auto output = xpp::io::write_all(pipe.second, "ping", sizeof(frame));
    auto done = xpp::all(std::move(input), std::move(output)).await();
    return std::get<0>(done) && std::get<1>(done).is_ok() ? 0 : 1;
}
```

In a C++20 coroutine, the frame can live in the coroutine itself. This function reads and echoes one four-byte frame, propagating either transfer error.

```cpp
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>

xpp::Promise<xpp::io::Result<void>> echo_one(xpp::net::TcpStream &stream) {
    char frame[4];
    auto input = co_await xpp::io::read_exact(stream, frame, sizeof(frame));
    if (input.is_err()) co_return input;
    co_return co_await xpp::io::write_all(stream, frame, sizeof(frame));
}
```

## Reading through EOF

`read_all` and `copy` own an 8 KiB scratch buffer and borrow their endpoints. Keep the reader and writer alive and unmoved while the operation is pending. Use `.await()` at a synchronous entry point or in an independent `xpp::fiber`. Return a promise from an ordinary task or continuation, or use `co_await` in a coroutine.

The TCP examples below expect a local server on port 9090 that sends data and then closes its write side. [Take](take.md) limits how much to consume from a longer stream. See [TCP result handling](../net/tcp.md#result-unwrapping) and [file operations](../fs.md) for error handling.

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

Reads the entire byte stream into an `xpp::Vec<uint8_t>`. A zero or negative read returns the bytes collected so far. Use `read_exact` for a known length when the caller must detect truncation.

The reader must have `read(void*, size_t) → Promise<ssize_t>`. Compatible with `TcpStream`, `fs::File` (cursor mode), and any user-defined type matching the signature.

### copy

```cpp
template <class R, class W>
Promise<void> copy(R &reader, W &writer);
```

Pipes all content from reader to writer. Uses an 8 KiB buffer.

The reader must have `read(void*, size_t) → Promise<ssize_t>`. The writer must have `write(const void*, size_t) → Promise<ssize_t>`.

`copy` retries short writes and resumes at the first unsent byte. It completes on read EOF (`0`). A negative read count or a zero or negative write count throws `std::runtime_error`. An I/O operation reporting more bytes than requested throws `std::logic_error`. Dropping the copy discards any buffered suffix. When one task copies eagerly ready sources such as `repeat()` to `sink()`, the implementation yields after every 64 completed child transfers so other tasks and cancellation can run.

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
