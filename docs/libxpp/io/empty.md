# Empty

## Introduction

`xpp::io::empty()` creates an `Empty` reader that is already at EOF. Use it
as a placeholder for optional input or to test how a reader handles an empty
stream. It satisfies `AsyncReader` in C++20.

`read()` returns a ready promise containing `Ok(0)` on every call. `Empty`
ignores both arguments, even a null destination with a positive length. It
leaves the buffer untouched and retains no reference to it.

## Read at EOF — `.await()`

A direct read at EOF succeeds. [`read_exact`](utils.md) needs the requested
number of bytes, so it reports `ErrorKind::EndOfStream` when EOF arrives
before the first byte.

```cpp
#include <xpp/io/empty.h>
#include <xpp/io/utils.h>

int main() {
  auto reader = xpp::io::empty();
  char byte   = 'x';
  auto read   = reader.read(&byte, 1).await();
  if (read.is_err() || *read != 0 || byte != 'x') return 1;

  auto exact = xpp::io::read_exact(reader, &byte, 1).await();
  if (exact.is_ok() || exact.unwrap_err().kind() != xpp::io::ErrorKind::EndOfStream) return 2;
}
```

## Collect empty input — `.await()`

A [`Take`](take.md) reader stops at EOF even if it has bytes left in its
limit. `read_all` borrows the reader and returns a successful result
containing an empty `xpp::Vec<uint8_t>`.

```cpp
#include <xpp/io/empty.h>
#include <xpp/io/take.h>
#include <xpp/io/utils.h>

int main() {
  xpp::io::Take<xpp::io::Empty> reader(xpp::io::empty(), 8);

  auto bytes = xpp::io::read_all(reader).await();
  if (bytes.is_err() || !bytes->empty()) return 1;
  return reader.remaining() == 8 ? 0 : 2;
}
```

## Supply a default reader — `co_await` (C++20)

The same function can collect data from any `AsyncReader`. Keep the reader
alive and unmoved until the operation completes or is dropped. Returning the
result preserves any read error.

```cpp
#include <cstdint>

#include <xpp/io/empty.h>
#include <xpp/io/utils.h>
#include <xpp/vec.h>

template <xpp::io::AsyncReader R>
xpp::Promise<xpp::io::Result<xpp::Vec<uint8_t>>> collect(R &reader) {
  co_return co_await xpp::io::read_all(reader);
}

int main() {
  auto reader = xpp::io::empty();
  auto bytes  = collect(reader).await();
  if (bytes.is_err()) return 1;
  return bytes->empty() ? 0 : 2;
}
```

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `empty()` | `Empty` | Create a stateless reader at EOF. |
| `Empty::read(buf, len)` | `Promise<io::Result<size_t>>` | Resolve immediately with `Ok(0)`. |
