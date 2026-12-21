# Repeat

## Introduction

`xpp::io::repeat(byte)` creates an infinite `Repeat` reader. Each nonempty
read into a valid buffer fills it with the same byte. The default byte is
zero. Use it for padding or as a predictable input for benchmarks.

`Repeat` stores one byte and satisfies `AsyncReader` in C++20. It fills the
destination with `std::memset` during the call to `read()` and returns a
ready promise containing `Ok(len)`. The direct operation retains no pointer
to the destination. A zero-length request succeeds with `Ok(0)` and the next
read can still produce bytes. A null destination with positive length gives
`ErrorKind::InvalidInput`.

## Fill a buffer — `.await()`

```cpp
#include <xpp/io/repeat.h>

int main() {
  auto reader = xpp::io::repeat('A');
  char buf[16];
  auto read = reader.read(buf, sizeof(buf)).await();
  if (read.is_err() || *read != sizeof(buf)) return 1;
  for (char byte : buf) {
    if (byte != 'A') return 2;
  }
}
```

## Copy one MiB — `.await()`

[`copy` and `read_all`](utils.md) run until EOF. An unbounded `Repeat`
keeps producing bytes, so `copy` would run indefinitely and `read_all` would
keep growing its output. Wrap the source in [`Take`](take.md) to set a byte
limit. The [sink](sink.md) discards the output.

```cpp
#include <xpp/io/repeat.h>
#include <xpp/io/sink.h>
#include <xpp/io/take.h>
#include <xpp/io/utils.h>

int main() {
  xpp::io::Take<xpp::io::Repeat> source(xpp::io::repeat(), 1024 * 1024);

  auto dst    = xpp::io::sink();
  auto copied = xpp::io::copy(source, dst).await();
  if (copied.is_err()) return 1;
  return source.remaining() == 0 ? 0 : 2;
}
```

`Take` owns the reader. `copy` borrows the source and destination and
returns `Promise<io::Result<void>>`. Keep both endpoints alive and unmoved until
completion or cancellation. A large copy can yield to the scheduler even
when each individual read and write is ready immediately.

## Generate zero padding — `co_await` (C++20)

For a fixed buffer, `read_exact` stops as soon as the buffer is full.
The caller keeps the destination writable until the coroutine completes.

```cpp
#include <cstddef>

#include <xpp/io/repeat.h>
#include <xpp/io/utils.h>

xpp::Promise<xpp::io::Result<void>> pad(void *buf, size_t len) {
  auto zeros = xpp::io::repeat();
  co_return co_await xpp::io::read_exact(zeros, buf, len);
}

int main() {
  char buf[1024];
  if (pad(buf, sizeof(buf)).await().is_err()) return 1;
  for (char byte : buf) {
    if (byte != 0) return 2;
  }
}
```

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `repeat(byte = 0)` | `Repeat` | Create an infinite reader of a single `uint8_t` value. |
| `Repeat::read(buf, len)` | `Promise<io::Result<size_t>>` | Fill `len` bytes and resolve immediately with the count or an input error. |
