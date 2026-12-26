# AsyncFd

## Introduction

`xpp::io::AsyncFd` wraps a nonblocking file descriptor registered with the
current `xpp` event loop. Construction registers the descriptor once, and the
registration lives in shared `Arc`-owned state on that loop. Moving the
wrapper transfers that state unchanged, and pending operations retain it.

`readable()` and `writable()` return `Promise<io::Result<void>>`. The free
functions `read()` and `write()` return `Promise<io::Result<size_t>>`. They try
the syscall immediately and wait for readiness on `EAGAIN` or `EWOULDBLOCK`.
Keep each borrowed buffer valid until completion or until you drop the promise.
A null buffer with a nonzero length returns `ErrorKind::InvalidInput` before
any I/O. A zero-length transfer still invokes the underlying operation.

Check `is_err()` after awaiting. On failure, `unwrap_err()` gives the
[error](error.md) captured at the operation. Use `raw_os_error()` for a
syscall error and `raw_xerrno()` for a libx error. Other work on the same
thread can change `errno` while a promise is pending.

Read and write are independent directions. Each permits one pending waiter.
A duplicate operation in that direction or a new operation on the wrong
loop returns a promise rejected for a
[contract violation](error.md#runtime-failures-and-contract-violations).
Awaiting it is fatal by default, even through `.into_result()`. With xpp
exceptions enabled, the wait throws `std::logic_error`.

## Complete C++11 example

This program opens a POSIX `socketpair(2)`, sets nonblocking mode with
`fcntl(2)` and transfers ownership of both endpoints to `AsyncFd`. It starts a
read before sending a byte, so the read takes the readiness path.

```cpp
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstddef>

#include <xpp/event.h>
#include <xpp/io/async_fd.h>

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

  xpp::io::AsyncFd reader(sv[0], true);
  xpp::io::AsyncFd writer(sv[1], true);
  char byte = 0;
  auto pending = xpp::io::read(reader, &byte, 1);
  auto sent = xpp::io::write(writer, "x", 1).await();
  if (sent.is_err() || sent.unwrap() != 1) return 2;
  auto received = pending.await();
  if (received.is_err() || received.unwrap() != 1) return 3;
  return byte == 'x' ? 0 : 4;
}
```

## Example — `co_await` (C++20)

The caller keeps the descriptor and the destination alive while this coroutine
is suspended. Returning the result directly preserves EOF and syscall errors.

```cpp
#include <xpp/io/async_fd.h>

xpp::Promise<xpp::io::Result<size_t>> read_byte(xpp::io::AsyncFd &io, char &byte) {
  co_return co_await xpp::io::read(io, &byte, 1);
}
```

## Key Design Points

1. **Register once** — `AsyncFdState` registers once on
   the current event loop. It uses `xEventAdd(fd, 0, ...)` for a raw descriptor
   and reuses the `xSocket` registration for an adopted socket. The initial interest
   mask is 0. `readable()`/`writable()` and direct operations arm only the
   requested direction with `xEventMod`/`xSocketSetMask`. When the backend
   reports readiness, the waiter resolves and the next wait explicitly re-arms
   the direction.

2. **Direct-operation fast path** — `read()`/`write()` try the syscall
   immediately. A successful call resolves with `Ok(n)`, including `Ok(0)`
   for EOF on a nonempty stream read. A final failure resolves with `Err`.
   `EINTR` is retried immediately. Only `EAGAIN`/`EWOULDBLOCK` enters
   `FdOperation`, which arms readiness, retries the syscall after notification,
   and re-arms when the retry is still `EAGAIN`.

3. **One waiter per direction, independent directions** — `AsyncFdState` has
   separate reader and writer slots. A readiness waiter occupies its direction
   until it resolves or its Promise is dropped. A direct operation occupies
   its direction from arming readiness through each notification and syscall
   retry until it completes or its Promise is dropped, including across
   repeated `EAGAIN` re-arms. An immediately successful fast-path syscall does
   not hold a direction slot. A duplicate wait or direct operation leaves
   the first one pending. Read and write do not conflict.

4. **Drop and rebuild** — dropping a pending readiness Promise expires its
   weak resolver and releases the direction slot. Dropping a pending
   `FdOperation` releases its active flag and wait. Either way a later wait
   in that direction succeeds.

5. **Explicit descriptor ownership** — With the default `own == false`,
   `close()` and the destructor deregister and settle waits, leaving the
   descriptor open for the caller. With `own == true`, `close()` and the destructor call
   `::close(fd)`. With xpp exceptions enabled, the constructor closes an
   owned `fd` before propagating a construction exception. An adopted `xSocket` is
   released by its socket owner.

6. **Owner-loop operation** — construction, waits, retries, and `close()` run
   on the owning event-loop thread. Moves transfer the shared
   `Arc<AsyncFdState>`. The atomic active flag lets another thread drop
   a pending transfer safely.

## Architecture

```text
read(io, buf, len)
    ├── io closed ───────────────→ Err(EBADF)
    ├── registration failed ─────→ Err(io::Error)
    ├── busy or wrong loop ──────→ rejected promise (contract violation)
    ├── null buffer, len > 0 ────→ Err(InvalidInput)
    ├── ::read(fd, buf, len)
    │     ├── n >= 0 ────────────→ Ok(size_t(n))
    │     ├── EINTR ─────────────→ retry immediately
    │     ├── other final error ─→ Err(io::Error)
    │     └── EAGAIN/EWOULDBLOCK ─→ FdOperation
    │                                  ├── arm read readiness
    │                                  ├── readiness error → Err(io::Error)
    │                                  ├── event → retry ::read
    │                                  ├── EAGAIN → arm again
    │                                  ├── close() → Err(EBADF)
    │                                  └── loop shutdown → cancellation
```

```text
AsyncFd ──→ Arc<AsyncFdState> ──→ owner event loop
              ├── registration: xEventSource or adopted xSocket
              ├── reader slot: waiter/active state
              ├── writer slot: waiter/active state
              └── interests: currently armed read/write directions
```

## API Reference

### AsyncFd

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `AsyncFd(fd, own = false)` | | Register a nonblocking descriptor on the current loop. A negative descriptor creates a closed wrapper. |
| `readable()` | `Promise<io::Result<void>>` | Wait for the next read notification or explicit close. |
| `writable()` | `Promise<io::Result<void>>` | Wait for the next write notification or explicit close. |
| `close()` | `void` | Deregister once. Readiness waits resolve with `Ok` and pending transfers return `Err(EBADF)`. Closes the raw descriptor if `own` is true. |
| `fd()` | `int` | Raw descriptor, or `-1` after close, shutdown or move. |
| `is_closed()` | `bool` | True after close, shutdown or move. |

### Free Functions

| Function | Returns | Description |
| -------- | --------- | ------------- |
| `read(io, buf, len)` | `Promise<io::Result<size_t>>` | Try `::read` immediately. Wait and retry on `EAGAIN` or `EWOULDBLOCK`. |
| `write(io, buf, len)` | `Promise<io::Result<size_t>>` | Try `::write` immediately. A short write succeeds with the number of bytes written. |

## Usage Examples

### Basic read — `.await()`

```cpp
xpp::io::AsyncFd io(fd);
char buf[1024];
auto result = xpp::io::read(io, buf, sizeof(buf)).await();
if (result.is_err()) return 1;
size_t n = result.unwrap();
```

### Read with a continuation

`map_ok` transforms the byte count on success and forwards a read error.

```cpp
auto eof = xpp::io::read(io, buf, sizeof(buf))
               .map_ok([](size_t n) { return n == 0; })
               .await();
if (eof.is_err()) return 1;
bool at_end = eof.unwrap();
```

### Parallel read and write waits

```cpp
auto read_wait  = io.readable();
auto write_wait = io.writable(); // independent slots; both armed
```

### Duplicate same-direction wait

```cpp
auto first  = io.readable();
auto second = io.readable(); // rejected as a contract violation
// first remains armed and still resolves when the fd becomes readable
```

### Dropping a waiter and rebuilding

```cpp
{
  auto stale = io.readable();
} // stale is destroyed; its slot is released
auto fresh = io.readable(); // succeeds and arms a new wait
```

### Close settles pending and future waits

```cpp
xpp::io::AsyncFd io(fd);
auto pending = io.readable();
io.close();
if (pending.await().is_err()) return 1;
if (io.writable().await().is_err()) return 2;
// This wrapper borrowed fd. The caller still owns it.
```

## Behavior Details

### Duplicate waits and direction independence

`readable()` and `writable()` each occupy their direction slot until the
waiter resolves or the returned Promise is destroyed. A direct `read()` or
`write()` also holds the corresponding slot while its `FdOperation` is pending,
including between a readiness notification and the syscall retry and across
repeated `EAGAIN` re-arms.

A duplicate wait or operation in the same direction leaves the existing
resolver or operation in place. A readability wait and a writability wait
(or read and write operations) can be pending together.

### Syscall results and re-arming

`read()` and `write()` retry `EINTR` internally. On `EAGAIN` or
`EWOULDBLOCK`, the operation arms its direction and waits for a readiness
notification. The next syscall may still return `EAGAIN`,
for example when another nonblocking user consumed a borrowed descriptor's
data. `FdOperation` re-arms while keeping its direction slot until the
operation completes or its Promise is dropped.

The event source is edge-triggered with an initial interest mask of 0. Arms set
only directions with an outstanding waiter. When an event arrives, `notify`
clears the delivered direction before resolving its waiter, so an idle
writable descriptor does not keep the loop busy. On poll/WSAPoll backends,
`xEventMod` also cancels a suspended interest and explicitly re-arms it on the
next wait.

### Close semantics

`close()` marks the registration closed, removes the event source (or destroys
an adopted socket), sets `fd` to `-1`, and then settles waiters:

- Pending and future `readable()` and `writable()` calls resolve with `Ok`.
- Pending and future transfers return `Err` with `raw_os_error() == EBADF`.
  A transfer that completed immediately keeps its original result even when
  the wrapper closes before the caller awaits it.

`fd` is invalidated before waiters are woken, so a queued retry cannot touch a
borrowed descriptor number that the caller may have closed or reused. With
`own == true`, `close()` also calls `::close(fd)`. With `own == false`, the
caller remains responsible for closing the descriptor, and the borrowed
descriptor must stay open until `close()` or wrapper destruction runs.

### Owning loop shutdown

Each registered `AsyncFdState` is tracked by the owning loop. When that loop is
destroyed, its cancel hook calls `close(true)`:

- Loop shutdown cancels pending readiness waits and transfers, including a
  transfer awaiting its next poll after a readiness notification. Use
  [`std::move(pending).into_result().await()`](../promise/error.md#handle-a-runtime-failure)
  to observe `xpp::AsyncError::Cancelled` in the outer result.
- An owned descriptor is closed; a borrowed descriptor remains open for the
  caller. Wrapper state is closed, so `fd()` becomes `-1` and
  `is_closed()` becomes true.
- Later readiness waits succeed immediately and later transfers return `EBADF`.

### Registration failure and event-loop binding

Registration happens once in the constructor. Creating a wrapper around
a valid descriptor outside a current loop makes subsequent waits and
transfers return `Err` with `xErrno_InvalidContext`. A stopping scheduler
reports `xErrno_Cancelled`. A failed `xEventAdd` reports `xErrno_SysError`.
Rearming and updating the interest mask propagate the libx error code.
TCP connect and accept also report errors from adopting an existing socket.

Submit waits and transfers on the owning loop. A new operation on another
loop rejects with the same contract violation as a duplicate wait.

A pending transfer that still needs a syscall retry also requires its owner
loop. Polling it on another loop is fatal by default. With xpp exceptions
enabled, a scheduled task gets `std::logic_error` and a blocking `.await()`
on the owning thread throws `xpp::BlockingAwaitError` before the retry.
The synchronous caller can restore the owning `WaitScope` and retry the
named promise.

### Move and destruction

`AsyncFd` owns an `Arc<AsyncFdState>`; the event callback's `arg` points to
that state, not to the wrapper. Move construction and move assignment transfer
the shared state unchanged. The existing registration and pending waits and
operations continue to refer to it. The moved-from wrapper is empty:
`fd() == -1`, `is_closed() == true`, and its `readable()`/`writable()` resolve
immediately.
Move assignment closes the destination's existing registration before adopting
the source.

Destroying a wrapper calls `close()` on its registration, settling pending
waits and releasing resources. Pending operations retain an `Arc<AsyncFdState>`
reference, so they observe the closed state before any retry.

### Promise resolver safety

`PromiseResolver<io::Result<void>>` holds an `ArcWeak<ResolveState>`. If a Promise is
destroyed before the event fires, `upgrade()` fails and resolving is a no-op.
`FdOperation`'s destructor releases the direction slot and clears its active
flag; the operation also holds `Arc<AsyncFdState>` so the registration outlives
any queued continuation.

## Comparison

| Feature | `xpp::io::AsyncFd` | tokio `PollEvented` / `IoSource` |
| --------- | --------------------- | ----------------------------------- |
| Registration | once; shared `Arc` state survives moves | once (persistent) |
| Readiness tracking | per-direction armed interest mask, cleared on notification | `atomic` + mutex |
| Wait mechanism | `PromiseResolver` + `FdOperation` retry | `Waker` (custom PromiseNode) |
| Thread safety | owner-loop single-thread; off-thread promise drop safe | multi-thread |
| Fast path | immediate syscall | try syscall, zero overhead |
| fd ownership | optional (`own`, default caller owns) | owned by `AsyncFd<T>` |
| Duplicate wait | per direction, rejected as a contract violation | single waiter per direction |
