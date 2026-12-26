# Sink

## Introduction

`xpp::io::sink()` creates a stateless `Sink` writer that discards its input,
like `/dev/null`. Use it to drain a reader, measure read throughput or supply
a writer when output is optional. It satisfies `AsyncWriter` in C++20.

A direct `write()` checks the arguments and returns a ready promise. A valid
write succeeds with `Ok(len)`. The sink neither reads nor retains the bytes.
A zero-length write accepts a null pointer and returns `Ok(0)`. With a
positive length a null pointer gives `ErrorKind::InvalidInput`.
`flush()` succeeds immediately because the sink buffers no data.

## Discard a message — `.await()`

```cpp
#include <xpp/io/sink.h>

int main() {
  auto sink    = xpp::io::sink();
  auto written = sink.write("hello", 5).await();
  if (written.is_err() || *written != 5) return 1;
  if (sink.flush().await().is_err()) return 2;

  auto invalid = sink.write(nullptr, 1).await();
  if (invalid.is_ok() || invalid.unwrap_err().kind() != xpp::io::ErrorKind::InvalidInput) return 3;
}
```

## Keep a header and discard the rest — `.await()`

[`read_exact`](utils.md) reads all four header bytes, retrying short reads.
`copy` then drains the remaining bytes into the sink. Close the pipe's
writer so the copy can reach EOF. For a message on a persistent connection,
wrap its body in [`Take`](take.md) to stop at the message boundary.

```cpp
#include <xpp/io/simplex.h>
#include <xpp/io/sink.h>
#include <xpp/io/utils.h>
#include <xpp/span.h>

int main() {
  auto pipe = xpp::io::simplex(16);
  if (xpp::io::write_all(pipe.second, "HEADpayload", 11).await().is_err()) return 1;
  pipe.second.close();

  char header[4];
  auto read = xpp::io::read_exact(pipe.first, header, sizeof(header)).await();
  if (read.is_err() || xpp::Span<const char>(header) != xpp::Span<const char>("HEAD", 4)) return 2;

  auto sink   = xpp::io::sink();
  auto copied = xpp::io::copy(pipe.first, sink).await();
  if (copied.is_err()) return 3;

  auto eof = pipe.first.read(header, sizeof(header)).await();
  if (eof.is_err() || *eof != 0) return 4;
}
```

`copy` borrows both endpoints. Keep them alive and unmoved until completion
or cancellation. Its `Promise<io::Result<void>>` can stay pending while the
reader waits for input. It resolves with `Ok` at EOF or `Err` on failure,
including a read failure after earlier bytes were discarded.

## Supply a writer to a generic copy — `co_await` (C++20)

`copy` retries short writes and leaves flushing to the caller. When wrapping
a sink in [`BufWriter`](buf_writer.md), flush the wrapper to send its last
buffered bytes to the sink. Here the same function can copy to any
`AsyncWriter` and the caller checks the flush separately.

```cpp
#include <xpp/io/buf_writer.h>
#include <xpp/io/repeat.h>
#include <xpp/io/sink.h>
#include <xpp/io/take.h>
#include <xpp/io/utils.h>

template <xpp::io::AsyncReader R, xpp::io::AsyncWriter W>
xpp::Promise<xpp::io::Result<void>> forward_bytes(R &reader, W &writer) {
  co_return co_await xpp::io::copy(reader, writer);
}

int main() {
  xpp::io::Take<xpp::io::Repeat>    input(xpp::io::repeat('x'), 1024);
  xpp::io::BufWriter<xpp::io::Sink> output(xpp::io::sink());

  auto copied = forward_bytes(input, output).await();
  if (copied.is_err() || input.remaining() != 0) return 1;
  return output.flush().await().is_ok() ? 0 : 2;
}
```

For a throughput test, copy a [bounded repeat reader](repeat.md) directly
to a sink. The byte limit determines how much data the copy processes.

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `sink()` | `Sink` | Create a writer that discards its input. |
| `Sink::write(buf, len)` | `Promise<io::Result<size_t>>` | Resolve with the full count or an input error. |
| `Sink::flush()` | `Promise<io::Result<void>>` | Resolve immediately with `Ok`. |
