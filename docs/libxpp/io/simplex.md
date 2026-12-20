# Simplex

## Introduction

`xpp::io::simplex(size)` creates a unidirectional in-memory pipe — a `SimplexReader` and `SimplexWriter` sharing a single ring buffer. Simpler than `duplex()` which provides two buffers for bidirectional communication. Like Go's `io.Pipe`.

The pair owns an `Arc`-shared ring buffer, retained by pending operations as well, so neither endpoint needs to outlive the other. `size` must be positive; `simplex(0)` throws `std::invalid_argument`. The capacity is the maximum buffered byte count; `write()` can accept at most the free capacity and resolves to the number of bytes accepted. A full or empty buffer suspends until the other direction makes progress, and the shared ring buffer allows one pending read and one pending write; a second pending waiter in the same slot throws `std::logic_error`. Buffers passed to `read()`/`write()` are borrowed and must remain valid until completion or cancellation.

Call `writer.close()` explicitly to signal EOF and wake waiters. Further non-empty writes resolve to `-1`. Reads drain the buffered bytes before returning `0` for EOF. A zero-length operation on a valid endpoint resolves to `0`. A moved-from endpoint returns `-1`.

Direct `read()` and `write()` operations retain the ring buffer across moves or destruction of an endpoint. The [transfer helpers](utils.md) `read_all()` and `copy()` borrow the endpoints for repeated calls. Keep those endpoints alive and unmoved until the transfer completes or is cancelled.

Use `.await()` at a synchronous entry point or in an independent `xpp::fiber`. In a task or continuation, return the promise or chain it with `.then()`. In a C++20 coroutine, use `co_await`. See [Waiting for a promise](../promise/await.md).

## Example — `.await()`

```cpp
#include <xpp/io/simplex.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

auto pipe = xpp::io::simplex(4096);
xpp::io::SimplexReader &reader = pipe.first;
xpp::io::SimplexWriter &writer = pipe.second;

writer.write("hello", 5).await();
writer.close();

char buf[8];
ssize_t n = reader.read(buf, 8).await();  // n == 5, buf == "hello"
reader.read(buf, 8).await();   // returns 0 (EOF)
```

## Example — `co_await` (C++20)

```cpp
auto pipe = xpp::io::simplex(4096);
xpp::io::SimplexReader &reader = pipe.first;
xpp::io::SimplexWriter &writer = pipe.second;

co_await writer.write("hello", 5);
writer.close();

char buf[8];
ssize_t n = co_await reader.read(buf, 8);  // n == 5, buf == "hello"
co_await reader.read(buf, 8);   // returns 0 (EOF)
```

## How it works

```text
simplex(4096)
├── Arc<RingBuf> (4096 bytes, positive capacity)
├── SimplexReader → reads from buffer, 0 on drained EOF
└── SimplexWriter → writes up to free capacity, close() signals EOF

write(buf, len):
  if free capacity == 0 → suspend (no wait if closed: return -1)
  otherwise copy min(len, free capacity) → wake reader; resolve count
read(buf, len):
  if buffered count == 0 → suspend, or return 0 when closed
  otherwise copy min(len, buffered count) → wake writer; resolve count
close():
  set closed flag → wake both slots; non-empty writes return -1; reads drain then return 0
```

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `simplex(size)` | `pair<SimplexReader, SimplexWriter>` | Create unidirectional pipe with positive `size`-byte capacity |
| `SimplexReader::read(buf, len)` | `Promise<ssize_t>` | Read up to `len` bytes; suspends when empty, returns 0 on EOF |
| `SimplexWriter::write(buf, len)` | `Promise<ssize_t>` | Write up to `len` bytes; suspends when full, returns accepted count |
| `SimplexWriter::flush()` | `Promise<void>` | No-op (writes go directly to the ring buffer) |
| `SimplexWriter::close()` | `void` | Close the write end and signal EOF after buffered data drains |

## Usage Examples

### Testing read_all — `.await()`

```cpp
xpp::EventLoop loop;
xpp::WaitScope scope(loop);

auto pipe = xpp::io::simplex(256);
xpp::io::SimplexReader &reader = pipe.first;
xpp::io::SimplexWriter &writer = pipe.second;
writer.write("hello world", 11).await();
writer.close();

auto data = xpp::io::read_all(reader).await();
// data.size() == 11, data.len() == 11, data == "hello world"
```

### Testing read_all — `co_await` (C++20)

```cpp
auto pipe = xpp::io::simplex(256);
auto &reader = pipe.first; // C++11 references, not structured bindings
auto &writer = pipe.second;
co_await writer.write("hello world", 11);
writer.close();
auto data = co_await xpp::io::read_all(reader);
```

### Testing copy — `.await()`

Include `<xpp/io/sink.h>` and `<xpp/io/utils.h>`. A `Sink` accepts and discards every byte until the reader reaches EOF.

```cpp
auto pipe = xpp::io::simplex(256);
xpp::io::SimplexReader &reader = pipe.first;
xpp::io::SimplexWriter &writer = pipe.second;
writer.write("ping", 4).await();
writer.close();

auto dst = xpp::io::sink();
xpp::io::copy(reader, dst).await();  // reads "ping" and discards
```

### Testing copy — `co_await` (C++20)

```cpp
auto pipe = xpp::io::simplex(256);
auto &reader = pipe.first;
auto &writer = pipe.second;
co_await writer.write("ping", 4);
writer.close();
auto dst = xpp::io::sink();
co_await xpp::io::copy(reader, dst);
```
