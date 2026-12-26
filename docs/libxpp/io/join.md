# Join

## Introduction

`xpp::io::join(reader, writer)` combines two endpoints into a single
`Join<R, W>`. Reads go to `reader`. Writes, flushes and closes go to
`writer`. The two endpoints can belong to the same [simplex](simplex.md)
pipe or to completely independent streams.

## Combine the ends of a pipe — `.await()`

Both ends share one buffer, so the joined stream reads back its own writes.
The message fits in the pipe. For a larger message, poll the reader and
writer together to give the writer room to finish.

```cpp
#include <utility>

#include <xpp/io/join.h>
#include <xpp/io/simplex.h>
#include <xpp/span.h>

int main() {
  auto pipe   = xpp::io::simplex(8);
  auto stream = xpp::io::join(std::move(pipe.first), std::move(pipe.second));

  const xpp::Span<const char> message("hello", 5);
  auto written = stream.write(message.data(), message.size()).await();
  if (written.is_err() || *written != message.size()) return 1;
  if (stream.flush().await().is_err()) return 2;
  stream.close();

  char buf[8];
  auto read = stream.read(buf, sizeof(buf)).await();
  if (read.is_err() || xpp::Span<const char>(buf, *read) != message) return 3;

  auto eof = stream.read(buf, sizeof(buf)).await();
  if (eof.is_err() || *eof != 0) return 4;
}
```

## How it works

`Join` owns its reader and writer by value and is move-only. Pass
`std::move(reader)` and `std::move(writer)` to transfer existing endpoints.
C++11 checks the operations as they are used. C++20 checks `AsyncReader`
and `AsyncWriter`. The writer concept requires only `write()`. To call
`flush()` or `close()`, choose a writer that provides the corresponding
method.

The inner operations determine when a promise becomes ready, how many bytes
it transfers and which errors it reports. A short transfer succeeds with
`Ok(n)`. A nonempty read at EOF succeeds with `Ok(0)`. For example, after
the close above, a further nonempty write fails with `ErrorKind::BrokenPipe`.
A writer on an unrelated stream has no effect on the reader's EOF.

`Join` passes native I/O errors through unchanged, including errors from
`flush()`. If the writer buffers data, await the flush and check for errors
before closing. `close()` calls the writer's `close()` directly. For older
custom endpoints, the adapter maps negative counts to `ErrorKind::Other`
and a completed void flush to `Ok`.

### Lifetimes

Forwarding a call gives the promise only the lifetime guarantees of the inner
operation. If it borrows its endpoint, keep the `Join` alive and unmoved
until the promise completes or is dropped. The [transfer helpers](utils.md)
always borrow the `Join`. Keep read destinations writable and write sources
readable and unchanged for the duration of the operation.

Use [`.await()`](../promise/await.md) at a synchronous entry point or in an
independent `xpp::fiber`. Ordinary tasks and continuations can return the
promise or chain another operation. A blocking wait there throws
`xpp::BlockingAwaitError`.

## Read from a pipe and write to a sink — `co_await` (C++20)

Here the input comes from a pipe. The [sink](sink.md) discards the outgoing
acknowledgement. Only the original pipe writer can signal EOF to `read_all`.
The coroutine propagates I/O errors and returns the collected bytes on success.

```cpp
#include <cstdint>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/io/join.h>
#include <xpp/io/simplex.h>
#include <xpp/io/sink.h>
#include <xpp/io/utils.h>
#include <xpp/vec.h>

template <xpp::io::AsyncReadWriter Stream>
xpp::Promise<xpp::io::Result<xpp::Vec<uint8_t>>> receive(Stream &stream) {
  auto bytes = co_await xpp::io::read_all(stream);
  if (bytes.is_err()) co_return bytes;

  auto sent = co_await xpp::io::write_all(stream, "ok", 2);
  if (sent.is_err()) co_return xpp::err(sent.unwrap_err());
  co_return bytes;
}

int main() {
  auto pipe = xpp::io::simplex(8);
  if (xpp::io::write_all(pipe.second, "payload", 7).await().is_err()) return 1;
  pipe.second.close();

  auto stream = xpp::io::join(std::move(pipe.first), xpp::io::sink());
  const auto bytes = receive(stream).await();
  if (bytes.is_err()) return 2;
  if (stream.flush().await().is_err()) return 3;
  return bytes->as_span() == xpp::CStr("payload").as_bytes() ? 0 : 4;
}
```

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `join(reader, writer)` | `Join<R, W>` | Own both endpoints in one move-only object. |
| `Join::read(buf, len)` | `Promise<io::Result<size_t>>` | Read up to `len` bytes from the reader. |
| `Join::write(buf, len)` | `Promise<io::Result<size_t>>` | Write up to `len` bytes to the writer. |
| `Join::flush()` | `Promise<io::Result<void>>` | Forward a flush to the writer. |
| `Join::close()` | `void` | Close the writer. |
