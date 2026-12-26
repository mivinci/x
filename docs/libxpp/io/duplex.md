# Duplex

## Introduction

`xpp::io::duplex(size)` creates two connected, move-only `DuplexStream`
objects. Each is both an `AsyncReader` and an `AsyncWriter`. A write to one
stream supplies the other stream's next read. Use the pair to test a protocol
in memory without opening sockets.

Each direction has its own `size`-byte ring buffer. `duplex(0)` is fatal by
default and throws `std::invalid_argument` with xpp exceptions enabled.
For a one-way pipe, see [simplex](simplex.md).

```text
client.write() ──▶ server's receive buffer ──▶ server.read()
client.read()  ◀── client's receive buffer ◀── server.write()
```

## Send a request and read the reply — `.await()`

The client closes its write direction after sending `"ping"`. The server
reads the request, observes EOF and can still send `"pong"` back.

```cpp
#include <xpp/io/duplex.h>
#include <xpp/io/utils.h>
#include <xpp/span.h>

int main() {
  auto  pair   = xpp::io::duplex(4);
  auto &client = pair.first;
  auto &server = pair.second;

  auto sent = client.write("ping", 4).await();
  if (sent.is_err() || *sent != 4) return 1;
  if (client.flush().await().is_err()) return 2;
  client.close();

  using View = xpp::Span<const char>;
  char buf[4];
  auto request = server.read(buf, sizeof(buf)).await();
  if (request.is_err() || View(buf, *request) != View("ping", 4)) return 3;
  auto eof = server.read(buf, sizeof(buf)).await();
  if (eof.is_err() || *eof != 0) return 4;

  if (xpp::io::write_all(server, "pong", 4).await().is_err()) return 5;
  server.close();
  if (xpp::io::read_exact(client, buf, sizeof(buf)).await().is_err()) return 6;
  return View(buf) == View("pong", 4) ? 0 : 7;
}
```

## How it works

The transfers above finish on their first poll. When a transfer needs to
wait, drive the pair on one event loop. A nonempty read on an empty open
direction waits for the peer to write or close. A nonempty write to a full
buffer waits for the peer to read or for the writer to close. A successful
transfer returns `Ok(n)` and wakes the opposite waiter. A read takes at most
the available bytes. A write accepts at most the free space. Use
[`read_exact` and `write_all`](utils.md) to retry short transfers.

Each ring has a slot for one pending read and one pending write. A wake
schedules a new poll. The slot stays occupied until the operation completes
or is dropped. Polling another transfer that needs the same slot is a
[contract violation](error.md#runtime-failures-and-contract-violations).
The two rings can make progress independently.

### Close and errors

- `close()` closes only the caller's write direction and wakes both waiters
  on that ring. Calling it again is harmless. Destroying a stream alone
  leaves the direction open, so a peer waiting for EOF can stay pending.
- A pending write wakes and reports `ErrorKind::BrokenPipe` on its next
  poll. Until then, a competing write can still hit the occupied slot.
  Later nonempty writes with valid buffers also report `BrokenPipe`. The
  peer can drain the buffer. A nonempty read then returns `Ok(0)` for EOF.
- On a valid stream a zero-length request returns `Ok(0)`, even after close.
  A null buffer with positive length gives `ErrorKind::InvalidInput` before
  the operation checks the ring.
- Reads and writes on a moved-from stream report `ErrorKind::BrokenPipe`,
  even for a zero-length request. Calling `close()` on that stream has no
  effect. `flush()` always succeeds immediately. The peer can read bytes
  as soon as a write succeeds.

### Ownership and borrowing

Both streams and their direct read and write promises retain the two buffers
through `xpp::Arc`. An outstanding operation survives moving or destroying its
stream. Keep the caller's byte buffer valid until completion or cancellation.
A read needs a writable destination and a write needs an unchanged source.

`read_exact`, `write_all`, `read_all` and `copy` borrow their endpoints across
calls. Keep them alive and unmoved until the transfer finishes or is dropped.
Use [`.await()`](../promise/await.md) from a synchronous entry point or an
independent `xpp::fiber`. Return or chain a promise in a task or continuation.

## Exchange two messages — `co_await` (C++20)

Each message is larger than the buffer. Poll the reads and writes together
so both sides can free space. `xpp::all` returns a tuple with a separate
`io::Result<void>` for each transfer.

```cpp
#include <xpp/event.h>
#include <xpp/io/duplex.h>
#include <xpp/io/utils.h>
#include <xpp/promise.h>
#include <xpp/span.h>

xpp::Promise<xpp::io::Result<void>> exchange(char (&request)[4], char (&reply)[4]) {
  auto [client, server] = xpp::io::duplex(2);

  auto [sent, received, answered, reply_read] = co_await xpp::all(
    xpp::io::write_all(client, "ping", 4), xpp::io::read_exact(server, request, 4),
    xpp::io::write_all(server, "pong", 4), xpp::io::read_exact(client, reply, 4));
  if (sent.is_err()) co_return sent;
  if (received.is_err()) co_return received;
  if (answered.is_err()) co_return answered;
  co_return reply_read;
}

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  char request[4], reply[4];
  if (exchange(request, reply).await().is_err()) return 2;
  using View = xpp::Span<const char>;
  if (View(request) != View("ping", 4)) return 3;
  return View(reply) == View("pong", 4) ? 0 : 4;
}
```

## Collect a buffered stream — `.await()`

[`BufReader`](buf_reader.md) takes ownership of the receiving stream.
`read_all` borrows the buffered reader and collects bytes up to EOF.
Check the result before accessing the `xpp::Vec<uint8_t>`.

```cpp
#include <utility>

#include <xpp/c_string.h>
#include <xpp/io/buf_reader.h>
#include <xpp/io/duplex.h>
#include <xpp/io/utils.h>

int main() {
  auto pair = xpp::io::duplex(16);
  if (xpp::io::write_all(pair.second, "hello world", 11).await().is_err()) return 1;
  pair.second.close();

  xpp::io::BufReader<xpp::io::DuplexStream> reader(std::move(pair.first));

  const auto bytes = xpp::io::read_all(reader).await();
  if (bytes.is_err()) return 2;
  return bytes->as_span() == xpp::CStr("hello world").as_bytes() ? 0 : 3;
}
```

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `duplex(size)` | `xpp::Pair<DuplexStream, DuplexStream>` | Create connected streams with `size` bytes of capacity per direction. |
| `DuplexStream::read(buf, len)` | `Promise<io::Result<size_t>>` | Read up to `len` bytes from the peer. |
| `DuplexStream::write(buf, len)` | `Promise<io::Result<size_t>>` | Write up to `len` bytes to the peer. |
| `DuplexStream::flush()` | `Promise<io::Result<void>>` | Succeed immediately, even if the peer has yet to read. |
| `DuplexStream::close()` | `void` | Close the write direction and keep the read direction open. |
