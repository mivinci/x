# I/O

The byte-stream APIs in `xpp::io`, [files](../fs.md), [TCP](../net/tcp.md) and [HTTP bodies](../http/body.md) use `xpp::Promise<xpp::io::Result<size_t>>` for a single transfer. Check the [result](error.md) before using the count. A successful transfer can be short. For a nonempty stream read, `Ok(0)` means EOF. A [UDP](../net/udp.md) datagram can be empty.

| Goal | API |
| --- | --- |
| Read or write a fixed number of bytes | [`read_exact` and `write_all`](utils.md#exact-transfers) |
| Read four-byte length-prefixed TCP frames | [`length_delimited`](../net/tcp.md#length-prefixed-frames) |
| Collect through EOF or stream to a writer | [`read_all` and `copy`](utils.md#reading-through-eof) |
| Report progress and enforce a maximum stream size | [`copy_counted`](utils.md#byte-counts-and-limits) |
| Wrap a non-blocking descriptor | [AsyncFd](async_fd.md) |
| Coalesce small transfers | [BufReader](buf_reader.md) and [BufWriter](buf_writer.md) |
| Bound a read | [Take](take.md) |
| Move data between tasks in memory | [Simplex](simplex.md) and [Duplex](duplex.md) |
| Combine or separate read and write halves | [Join](join.md) and [Split](split.md) |
| Generate or discard test data | [Empty](empty.md), [Repeat](repeat.md) and [Sink](sink.md) |

## Read from a descriptor

This C++11 example creates a POSIX socket pair and transfers ownership to two `AsyncFd` wrappers. Both wrappers register on the current loop. The first read starts before the write, so it takes the readiness path. Their promises borrow the buffers until completion or cancellation.

```cpp
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <xpp/event.h>
#include <xpp/io/async_fd.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    int sockets[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) return 1;
    for (int fd : sockets) {
        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            ::close(sockets[0]);
            ::close(sockets[1]);
            return 1;
        }
    }
    xpp::io::AsyncFd reader(sockets[0], true);
    xpp::io::AsyncFd writer(sockets[1], true);
    char byte = 0;
    auto pending = xpp::io::read(reader, &byte, 1);
    auto sent = xpp::io::write(writer, "x", 1).await();
    if (!sent || *sent != 1) return 2;
    auto received = pending.await();
    return received && *received == 1 && byte == 'x' ? 0 : 3;
}
```

## Send buffered data between tasks

The producer waits for all bytes to enter the buffer and then flushes it. Its final `then` closes the pipe on either result so the reader can reach EOF even after a write error. Both tasks run on the same event loop.

```cpp
#include <utility>

#include <xpp/c_string.h>
#include <xpp/event.h>
#include <xpp/io/buf_reader.h>
#include <xpp/io/buf_writer.h>
#include <xpp/io/simplex.h>
#include <xpp/io/utils.h>
#include <xpp/task/spawn.h>

int main() {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    const xpp::CStr message("hello, xpp!");
    auto pipe = xpp::io::simplex(4);
    xpp::io::BufReader<xpp::io::SimplexReader> reader(std::move(pipe.first));
    xpp::io::BufWriter<xpp::io::SimplexWriter> writer(std::move(pipe.second));

    auto consumer = xpp::spawn_local([&] { return xpp::io::read_all(reader); });
    auto producer = xpp::spawn_local([&] {
        return xpp::io::write_all(writer, message.c_str(), message.len())
            .and_then([&] { return writer.flush(); })
            .then([&](xpp::io::Result<void> result) {
                writer.inner().close();
                return result;
            });
    });

    auto sent = producer.join().await();
    const auto bytes = consumer.join().await();
    if (!sent || !bytes) return 1;
    return bytes->as_span() == message.as_bytes() ? 0 : 2;
}
```

`CStr::len()` and `as_bytes()` exclude the trailing NUL. The two spans compare both length and contents without copying the bytes.

Both examples use [`.await()`](../promise/await.md) at a synchronous entry point. Inside an ordinary task or continuation, return the next promise. In C++20 use `co_await`. Blocking inside an event callback, ordinary task, continuation or coroutine is a [contract violation](error.md#runtime-failures-and-contract-violations). To handle cancellation, call `.into_result()` before waiting.
