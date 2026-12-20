# Duplex

## Introduction

`xpp::io::duplex(size)` creates a pair of connected `DuplexStream`s backed by two internal ring buffers. Each half satisfies both `AsyncReader` and `AsyncWriter` — writing to one side makes data readable on the other. Like tokio's `DuplexStream` or Go's `net.Pipe`.

The pair owns an `Arc`-shared pair of ring buffers, retained by pending operations as well, so neither endpoint needs to outlive the other. `size` is the capacity of each direction's ring buffer and must be positive; `duplex(0)` throws `std::invalid_argument`. Each `write()` accepts at most the free space in the destination buffer and resolves to the number accepted. Each direction's receive buffer has one waiter slot for reads and one for writes; a second pending waiter in the same slot throws `std::logic_error`. Buffers passed to `read()`/`write()` are borrowed and must remain valid until completion or cancellation.

Call `close()` explicitly to close this side's write direction and wake waiters. Later non-empty writes resolve to `-1`. The peer drains buffered bytes before seeing `0` for EOF. A zero-length operation on a valid stream resolves to `0`. A moved-from stream returns `-1`.

Direct `read()` and `write()` operations retain the shared buffers across moves or destruction of an endpoint. The [transfer helpers](utils.md) `read_all()` and `copy()` borrow the streams for repeated calls. Keep those streams alive and unmoved until the transfer completes or is cancelled.

Use `.await()` at a synchronous entry point or in an independent `xpp::fiber`. In a task or continuation, return the promise or chain it with `.then()`. In a C++20 coroutine, use `co_await`. See [Waiting for a promise](../promise/await.md).

## Example — `.await()`

```cpp
#include <xpp/io/duplex.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

auto pair = xpp::io::duplex(4096);
xpp::io::DuplexStream &a = pair.first;
xpp::io::DuplexStream &b = pair.second;

// a → b
a.write("ping", 4).await();
char buf[8];
b.read(buf, 8).await();  // buf = "ping"
```

## Example — `co_await` (C++20)

```cpp
auto pair = xpp::io::duplex(4096);
auto &a = pair.first;
auto &b = pair.second;
co_await a.write("ping", 4);
char buf[8];
co_await b.read(buf, 8);  // buf = "ping"
```

## How it works

```text
duplex(4096)
├── side[0]: A's receive buffer (B writes here, A reads)
├── side[1]: B's receive buffer (A writes here, B reads)
├── DuplexStream(idx=0) → reads from side[0], writes to side[1]
└── DuplexStream(idx=1) → reads from side[1], writes to side[0]

write(buf, len):
  if opposite buffer is closed → return -1
  if free space == 0 → suspend
  otherwise copy min(len, free space) → wake opposite reader; resolve count
read(buf, len):
  if buffered count == 0 → suspend, or return 0 when closed
  otherwise copy min(len, buffered count) → wake writer; resolve count
close():
  set this side's write target closed → wake opposite reader/writer;
  later non-empty writes on this side return -1; opposite reads drain then return 0
```

Writing suspends when the destination buffer is full; reading suspends when the source buffer is empty. Waiters are registered in the shared ring-buffer slots, not with a `PromiseResolver`; the loop polling the promise drives progress, and a wake schedules a repoll.

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `duplex(size)` | `pair<DuplexStream, DuplexStream>` | Create connected pair with positive `size`-byte capacity per direction |
| `DuplexStream::read(buf, len)` | `Promise<ssize_t>` | Read from this side. Suspends when empty, returns 0 on EOF |
| `DuplexStream::write(buf, len)` | `Promise<ssize_t>` | Write to the other side. Suspends when full, returns accepted count |
| `DuplexStream::flush()` | `Promise<void>` | No-op (data flows directly to buffer) |
| `DuplexStream::close()` | `void` | Close write direction. Other side sees EOF on read |

## Usage Examples

### Bidirectional echo — `.await()`

```cpp
xpp::EventLoop loop;
xpp::WaitScope scope(loop);

auto pair = xpp::io::duplex(256);
xpp::io::DuplexStream &client = pair.first;
xpp::io::DuplexStream &server = pair.second;

client.write("ping", 4).await();
char buf[8];
server.read(buf, 8).await();        // server reads "ping"
server.write("pong", 4).await();    // server responds
client.read(buf, 8).await();        // client reads "pong"
```

### Bidirectional echo — `co_await` (C++20)

```cpp
auto pair = xpp::io::duplex(256);
auto &client = pair.first;
auto &server = pair.second;
co_await client.write("ping", 4);
char buf[8];
co_await server.read(buf, 8);       // server reads "ping"
co_await server.write("pong", 4);   // server responds
co_await client.read(buf, 8);       // client reads "pong"
```

### Test I/O utilities without TCP — `.await()`

```cpp
auto pair = xpp::io::duplex(4096);
xpp::io::DuplexStream &a = pair.first;
xpp::io::DuplexStream &b = pair.second;

// Producer
b.write("hello world", 11).await();
b.close();

// Consumer with BufReader
xpp::io::BufReader<xpp::io::DuplexStream> buf(std::move(a));
auto data = xpp::io::read_all(buf).await();
// data == "hello world" (xpp::Vec<uint8_t>, length 11)
```

### Test I/O utilities without TCP — `co_await` (C++20)

```cpp
auto stream_pair = xpp::io::duplex(4096);
auto first = std::move(stream_pair.first);
auto second = std::move(stream_pair.second);

auto wp = [&]() -> xpp::Promise<void> {
    co_await second.write("hello world", 11);
    second.close();
};
auto rp = [&]() -> xpp::Promise<void> {
    xpp::io::BufReader<xpp::io::DuplexStream> buf(std::move(first));
    auto data = co_await xpp::io::read_all(buf);
    (void)data;
};
co_await xpp::all(rp(), wp());
```
