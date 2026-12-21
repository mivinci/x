# I/O

## Introduction

`xpp::io` provides reactive async I/O for non-blocking file descriptors, plus a structured error type shared across all I/O modules (net, fs, etc.).

```cpp
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <xpp/event.h>
#include <xpp/io/async_fd.h>
#include <xpp/io/error.h>

int main() {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return 1;
  for (int i = 0; i < 2; ++i) {
    int flags = fcntl(sv[i], F_GETFL, 0);
    if (flags < 0 || fcntl(sv[i], F_SETFL, flags | O_NONBLOCK) < 0) {
      close(sv[0]);
      close(sv[1]);
      return 1;
    }
  }

  xpp::EventLoop loop;
  if (!loop) {
    close(sv[0]);
    close(sv[1]);
    return 1;
  }
  xpp::WaitScope scope(loop);

  {
    xpp::io::AsyncFd io(sv[0]); // own == false: caller keeps ownership

    const char message[] = "hello";
    ssize_t sent = ::write(sv[1], message, sizeof(message) - 1);
    if (sent != 5) return 1;
    char buf[64] = {};
    ssize_t n = xpp::io::read(io, buf, sizeof(buf)).await();
    if (n != 5 || buf[0] != 'h' || buf[4] != 'o') return 1;

    io.close(); // settles waits; does not close sv[0]
  }
  close(sv[0]);
  close(sv[1]);
  return 0;
}
```

This complete C++11 program uses a POSIX `socketpair(2)` without relying on the
Linux/BSD-only `SOCK_NONBLOCK` flag. It uses only headers and the existing
`xbase` library, creates the event loop, puts the descriptor in non-blocking
mode with `fcntl(2)`, performs one async read, and closes both descriptors.

The examples on these pages use C++11 syntax unless a section is explicitly
labeled C++20. Both C++11 and C++20 builds run the I/O operations as
poll-driven promises. Calling synchronous `.await()` from an ordinary `spawn`
task, a `.then()` callback, an event callback, or a C++20 coroutine is rejected
with `xpp::BlockingAwaitError`; return or chain the promise, use `co_await` in
C++20, or move sequential waits to the top-level stack or an independent
`xpp::fiber`.

## C++11 in-memory example

This complete program uses only headers and the existing `xbase` library. It
returns promises from two ordinary `spawn` tasks, chains `.then()`, and waits
only at top level:

```cpp
#include <cassert>
#include <cstring>
#include <utility>

#include <xpp/event.h>
#include <xpp/io/buf_reader.h>
#include <xpp/io/buf_writer.h>
#include <xpp/io/simplex.h>
#include <xpp/io/utils.h>
#include <xpp/spawn.h>

int main() {
  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  const char message[] = "hello, xpp!";
  const auto length = sizeof(message) - 1;
  auto pipe = xpp::io::simplex(256);
  xpp::io::BufReader<xpp::io::SimplexReader> reader(std::move(pipe.first));
  xpp::io::BufWriter<xpp::io::SimplexWriter> writer(std::move(pipe.second));

  auto consumer = xpp::spawn([&] { return xpp::io::read_all(reader); });
  auto producer = xpp::spawn([&] {
    return writer.write(message, length).then([&](ssize_t n) {
      assert(n == static_cast<ssize_t>(length));
      return writer.flush().then([&] { writer.inner().close(); });
    });
  });

  auto bytes = consumer.await();
  producer.await();
  assert(bytes.len() == length);
  assert(std::memcmp(bytes.data(), message, length) == 0);
  return 0;
}
```

## Modules

- [AsyncFd](async_fd.md) — Reactive I/O wrapper: register fd once, `readable()`/`writable()` as `Promise<void>`, fast-path `read()`/`write()`.
- [I/O Error](error.md) — `io::Error`: niche-optimized (4-byte) error type with `ErrorKind`, `raw_os_error()`, `raw_xerrno()`. Mirrors Rust's `std::io::Error`.

- [Utilities](utils.md) — Use `read_exact` and `write_all` for a known byte count, `read_all` to collect a stream, and `copy` to pipe it to a writer. Each operation borrows its endpoints until completion or cancellation.
- [BufReader](buf_reader.md) — `BufReader<R>`: buffered async reader. Reduces per-call Promise overhead for small reads.
- [BufWriter](buf_writer.md) — `BufWriter<W>`: buffered async writer. Coalesces small writes and requires an explicit `flush()`.
- [Take](take.md)
- [Empty](empty.md)
- [Sink](sink.md)
- [Duplex](duplex.md)
- [Simplex](simplex.md)
- [Repeat](repeat.md)
- [Join](join.md)
- [Split](split.md) — `split()`: shared read and write halves over one stream.
