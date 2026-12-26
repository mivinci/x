# I/O Utilities

Include `<xpp/io/utils.h>`. Readers provide `read(void*, size_t)` and writers provide `write(const void*, size_t)`. Both return `xpp::Promise<xpp::io::Result<size_t>>`. C++20 checks these signatures with the `AsyncReader` and `AsyncWriter` concepts. C++11 uses the same operations through templates.

## Exact transfers

| Operation | Completion |
| --- | --- |
| `read_exact(reader, dst, len)` | Fills exactly `len` bytes and leaves the next frame in the stream |
| `write_all(writer, src, len)` | Submits all `len` bytes, retrying short writes. Call `flush()` separately for a buffered writer |

Both return `xpp::Promise<xpp::io::Result<void>>`. I/O starts on the first poll. Keep the endpoint and the buffer alive and unmoved until the promise completes or is dropped. Each operation holds at most one pending read or write. After 64 consecutive ready transfers, it yields before starting another.

A zero length succeeds immediately, even with a null buffer. A nonzero length with a null buffer produces `InvalidInput`. A failed read or write propagates its `io::Error`. A zero write produces `WriteZero`. EOF produces `EndOfStream` before the first byte or `UnexpectedEof` after a partial read. Reporting more bytes than requested is a [contract violation](error.md#runtime-failures-and-contract-violations).

Cancellation drops the pending child. Bytes already read into the destination or delivered to the writer stay transferred. Retrying the whole operation can skip or duplicate data. A framed protocol can close the connection when a transfer times out.

### One frame with a two-byte pipe

This complete example transfers four bytes through a pipe that can buffer only two. The reader and writer progress together, so neither side needs a blocking wait inside a callback.

```cpp
#include <utility>

#include <xpp/event.h>
#include <xpp/io/simplex.h>
#include <xpp/io/utils.h>
#include <xpp/promise.h>
#include <xpp/span.h>
#include <xpp/tuple.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto pipe = xpp::io::simplex(2);
    const xpp::Span<const char> ping("ping", 4);
    char frame[4] = {};
    auto input = xpp::io::read_exact(pipe.first, frame, sizeof(frame))
        .then([&](xpp::io::Result<void> result) {
            return result.is_ok() && xpp::Span<const char>(frame) == ping;
        });
    auto output = xpp::io::write_all(pipe.second, ping.data(), ping.size());
    auto done = xpp::all(std::move(input), std::move(output)).await();
    return xpp::get<0>(done) && xpp::get<1>(done).is_ok() ? 0 : 1;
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

These utilities start on the first poll and borrow their endpoints until completion or cancellation. A read yielding `Ok(0)` signals EOF. An error from either endpoint ends the operation with that error, even after earlier reads or writes succeeded. Dropping the promise cancels the pending child and discards its buffered suffix. Bytes already delivered to the writer stay delivered.

| Operation | Return type | Storage |
| --- | --- | --- |
| `read_all(reader)` | `Promise<io::Result<Vec<uint8_t>>>` | An 8 KiB read buffer plus the accumulated bytes |
| `copy(reader, writer)` | `Promise<io::Result<void>>` | One reusable 8 KiB buffer |
| `copy<Capacity>(reader, writer)` | `Promise<io::Result<void>>` | One reusable buffer of `Capacity` bytes, a positive compile-time constant |
| `copy_counted(reader, writer, max_bytes, progress)` | `Promise<io::Result<uint64_t>>` | One reusable buffer, 8 KiB by default or `copy_counted<Capacity>` |

`read_all` reads from the current position. Use [`Take`](take.md) to bound memory use on an open-ended stream. This C++11 example reads four bytes from an infinite reader.

```cpp
#include <xpp/c_string.h>
#include <xpp/io/repeat.h>
#include <xpp/io/take.h>
#include <xpp/io/utils.h>

int main() {
    xpp::io::Take<xpp::io::Repeat> input(xpp::io::repeat('x'), 4);
    const auto bytes = xpp::io::read_all(input).await();
    if (!bytes) return 1;
    return bytes->as_span() == xpp::CStr("xxxx").as_bytes() ? 0 : 1;
}
```

`copy` retries short writes before reading another chunk. A zero-byte write on a nonempty chunk returns `WriteZero`. A buffered writer may still hold data after `copy` succeeds. Check [`flush()`](buf_writer.md) when the next step depends on delivery. The promise yields after 64 consecutive ready transfers to let sibling tasks run.

This example uses a four-byte buffer to exercise the final short read. A larger buffer can reduce the number of worker submissions for [files](../fs.md) at the cost of more memory per active copy.

```cpp
#include <xpp/event.h>
#include <xpp/io/repeat.h>
#include <xpp/io/sink.h>
#include <xpp/io/take.h>
#include <xpp/io/utils.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    xpp::io::Take<xpp::io::Repeat> input(xpp::io::repeat(42), 11);
    auto output = xpp::io::sink();
    auto copied = xpp::io::copy<4>(input, output)
        .and_then([&output] { return output.flush(); })
        .await();
    return copied && input.remaining() == 0 ? 0 : 1;
}
```

See the [C++20 file copy](../fs.md#copy-a-file-with-c20) for a coroutine that keeps both endpoints alive across suspensions.

## Byte counts and limits

`io::copy_counted(reader, writer)` returns the total number of bytes accepted by the writer through EOF. The optional third argument sets the maximum, defaulting to `UINT64_MAX`. The optional fourth argument is a callback that receives the cumulative `uint64_t` count after each successful, nonempty write, including short writes. It runs on the polling thread. The copy stores the callback by value and accepts move-only callables.

At exactly the limit, the operation reads one more byte to distinguish EOF from excess input. EOF succeeds. An extra byte is consumed and discarded, and the copy returns [`LimitExceeded`](error.md). With a limit of zero only an empty input succeeds. A peer that keeps the stream open can leave this final read pending. Use [`timeout`](../promise/timers.md#apply-a-timeout) to bound the wait. Use [`Take`](take.md) to read just a prefix and leave the next byte available.

```cpp
#include <cstdint>

#include <xpp/io/repeat.h>
#include <xpp/io/sink.h>
#include <xpp/io/take.h>
#include <xpp/io/utils.h>

int main() {
    xpp::io::Take<xpp::io::Repeat> input(xpp::io::repeat('x'), 11);
    auto output = xpp::io::sink();
    uint64_t accepted = 0;
    auto copied = xpp::io::copy_counted<4>(input, output, 11,
        [&](uint64_t total) { accepted = total; }).await();
    if (!copied) return 1;
    return *copied == 11 && accepted == 11 ? 0 : 1;
}
```

The callback sees 4, 8 and 11. On a later error or cancellation the last count still describes accepted writes. A buffered writer may require a separate flush. The [HTTP downloader](../#download-files) uses a temporary file and publishes it only after EOF and a successful close.

## Custom endpoints

Legacy readers and writers returning `Promise<ssize_t>` also work with these utilities. A negative count becomes `ErrorKind::Other` because the original thread's `errno` is unavailable to the continuation. Return `io::Result<size_t>` from new endpoints to preserve error details. An excessive byte count is fatal by default and throws `std::logic_error` with xpp exceptions enabled.
