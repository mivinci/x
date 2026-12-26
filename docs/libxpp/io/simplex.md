# Simplex

## Introduction

`xpp::io::simplex(size)` creates a one-way in-memory pipe. The `SimplexWriter`
writes into a ring buffer and the `SimplexReader` reads the bytes in order.
Use [duplex](duplex.md) when both ends need to send data.

`size` is the maximum number of buffered bytes. `simplex(0)` is fatal by
default and throws `std::invalid_argument` with xpp exceptions enabled.
A successful read or write returns `Ok(n)`, where
`n` is the number of bytes transferred. Check the [I/O result](error.md)
before using the count. A write can succeed with a short count even when the
pipe starts empty.

## Write, close and drain — `.await()`

Here the message fits in one write. `close()` signals the end of the stream.
The reader gets the five buffered bytes before it sees EOF. Use the returned
count to compare just the bytes read, even when the buffer is larger.

```cpp
#include <xpp/io/simplex.h>
#include <xpp/span.h>

int main() {
  auto  pipe   = xpp::io::simplex(5);
  auto &reader = pipe.first;
  auto &writer = pipe.second;

  const xpp::Span<const char> message("hello", 5);
  auto written = writer.write(message.data(), message.size()).await();
  if (written.is_err() || *written != message.size()) return 1;
  if (writer.flush().await().is_err()) return 2;
  writer.close();

  char buf[8];
  auto read = reader.read(buf, sizeof(buf)).await();
  if (read.is_err() || xpp::Span<const char>(buf, *read) != message) return 3;

  auto eof = reader.read(buf, sizeof(buf)).await();
  if (eof.is_err() || *eof != 0) return 4;

  auto closed = writer.write("!", 1).await();
  if (closed.is_ok() || closed.unwrap_err().kind() != xpp::io::ErrorKind::BrokenPipe) return 5;
}
```

## How it works

```text
SimplexWriter ──write──▶ ring buffer ──read──▶ SimplexReader
                         size bytes
```

The example above finishes each operation on its first poll. When an
operation needs to wait, drive both ends on the same event loop. A read
takes up to the available byte count and wakes a waiting writer. A write
uses up to the free space and wakes a waiting reader. A nonempty read waits
on an empty open pipe. A nonempty write waits on a full open pipe.

The ring has one slot for a pending read and one for a pending write. A wake
schedules another poll. The operation keeps its slot until it completes or is
dropped, including the time between the wake and the next poll. Polling a
second transfer that needs the same slot is a
[contract violation](error.md#runtime-failures-and-contract-violations).

Call `writer.close()` explicitly. Dropping the writer alone can leave the
reader waiting indefinitely. Closing the pipe wakes both slots and is safe
to repeat. A pending write keeps its slot until it polls again or is dropped.
Once a nonempty write with a valid buffer reaches the closed ring, it fails
with `ErrorKind::BrokenPipe`. This includes a write created before `close()`
and first polled afterwards. Once the pipe drains, a nonempty read returns
`Ok(0)` for EOF.

On a valid endpoint, a zero-length request succeeds with `Ok(0)` even after
close. A null buffer with positive length gives `ErrorKind::InvalidInput`.
A moved-from endpoint reports `ErrorKind::BrokenPipe` for reads or writes,
including zero-length requests. Calling `close()` on a moved-from writer
has no effect. `flush()` always succeeds immediately. Bytes become available
as soon as the write succeeds.

## Ownership and borrowing

The endpoints share the ring through `xpp::Arc`. Copies share the same bytes,
waiter slots and close state. Direct read and write promises retain the ring
across a move or destruction of an endpoint. Keep the destination writable and
the source readable and unchanged until the operation completes or is dropped.

The [transfer helpers](utils.md) borrow the endpoints for repeated calls.
Keep those endpoints alive and unmoved until completion or cancellation.
Use [`.await()`](../promise/await.md) at a synchronous entry point or in an
independent `xpp::fiber`. Return or chain the promise in a task or continuation.

## Collect a message larger than the pipe — `co_await` (C++20)

`write_all` retries short writes. With a four-byte pipe the reader must make
space before the writer can finish. `xpp::all` polls both operations together.
The producer closes the pipe even on error so `read_all` can finish.

`read_all` returns `Promise<io::Result<xpp::Vec<uint8_t>>>`. A read failure
returns `Err` even after some bytes have arrived. A write failure can leave
the reader with a shorter message, so check both results.

```cpp
#include <xpp/c_string.h>
#include <xpp/event.h>
#include <xpp/io/simplex.h>
#include <xpp/io/utils.h>
#include <xpp/promise.h>

xpp::Promise<xpp::io::Result<void>> send_message(xpp::io::SimplexWriter &writer) {
  auto result = co_await xpp::io::write_all(writer, "hello world", 11);
  writer.close();
  co_return result;
}

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  auto [reader, writer] = xpp::io::simplex(4);
  const auto [sent, bytes] = xpp::all(send_message(writer), xpp::io::read_all(reader)).await();
  if (sent.is_err() || bytes.is_err()) return 2;
  if (bytes->as_span() != xpp::CStr("hello world").as_bytes()) return 3;
}
```

## Copy to a sink — `.await()`

`copy` drains the pipe into a [sink](sink.md). Its `Promise<io::Result<void>>`
resolves with `Ok` at EOF or `Err` on a read or write failure.

```cpp
#include <xpp/io/simplex.h>
#include <xpp/io/sink.h>
#include <xpp/io/utils.h>

int main() {
  auto pipe = xpp::io::simplex(4);
  auto sent = xpp::io::write_all(pipe.second, "ping", 4).await();
  if (sent.is_err()) return 1;
  pipe.second.close();

  auto dst    = xpp::io::sink();
  auto copied = xpp::io::copy(pipe.first, dst).await();
  return copied.is_ok() ? 0 : 2;
}
```

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `simplex(size)` | `xpp::Pair<SimplexReader, SimplexWriter>` | Create a pipe with positive capacity. |
| `SimplexReader::read(buf, len)` | `Promise<io::Result<size_t>>` | Read up to `len` bytes. |
| `SimplexWriter::write(buf, len)` | `Promise<io::Result<size_t>>` | Write up to `len` bytes into free space. |
| `SimplexWriter::flush()` | `Promise<io::Result<void>>` | Succeed immediately, even on a closed or moved-from writer. |
| `SimplexWriter::close()` | `void` | Signal EOF after the buffered bytes drain. |
