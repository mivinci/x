# AsyncFd

## Introduction

`xpp::io::AsyncFd` wraps a nonblocking file descriptor registered with the
current `xpp` event loop. Construction registers the descriptor once, and the
registration lives in shared `Arc`-owned state on that loop. Moving the
wrapper transfers that state unchanged, and pending operations retain it.

`readable()` and `writable()` return `Promise<void>` readiness waits. The free
functions `read()` and `write()` try the syscall directly first, and wait for
readiness only when it fails with `EAGAIN`/`EWOULDBLOCK`.

Read and write are independent directions. Each direction permits one pending
waiter. A second wait or direct operation in the same direction returns a
Promise rejected with `std::logic_error` without replacing or disturbing the
first.

## Complete C++11 example

This standalone program opens a POSIX `socketpair(2)` without relying on the
Linux/BSD-only `SOCK_NONBLOCK` flag, puts the descriptor in non-blocking mode
with `fcntl(2)`, and runs the async read from top-level code:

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

## Example — `co_await` (C++20)

```cpp
xpp::Promise<void> read_socket() {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) co_return;
  for (int i = 0; i < 2; ++i) {
    int flags = fcntl(sv[i], F_GETFL, 0);
    if (flags < 0 || fcntl(sv[i], F_SETFL, flags | O_NONBLOCK) < 0) {
      close(sv[0]);
      close(sv[1]);
      co_return;
    }
  }

  xpp::io::AsyncFd io(sv[0], true); // own == true: destructor closes sv[0]

  write(sv[1], "hello", 5);
  char buf[64] = {};
  ssize_t n = co_await xpp::io::read(io, buf, sizeof(buf));
  // n == 5

  close(sv[1]);
  co_return;
}
```

## Key Design Points

1. **Register once** — `AsyncFdState` registers once on
   the current event loop: `xEventAdd(fd, 0, ...)` for a raw descriptor, or an
   existing `xSocket` registration for an adopted socket. The initial interest
   mask is 0. `readable()`/`writable()` and direct operations arm only the
   requested direction with `xEventMod`/`xSocketSetMask`. When the backend
   reports readiness, the waiter resolves and the next wait explicitly re-arms
   the direction.

2. **Direct-operation fast path** — `read()`/`write()` try the syscall
   immediately. A result `>= 0` (including EOF `0`), or a final error other
   than `EAGAIN`/`EWOULDBLOCK` (such as `EBADF`), resolves the Promise without
   a readiness wait. `EINTR` is retried. Only `EAGAIN`/`EWOULDBLOCK` enters
   `FdOperation`, which arms readiness, retries the syscall after notification,
   and re-arms when the retry is still `EAGAIN`.

3. **One waiter per direction, independent directions** — `AsyncFdState` has
   separate reader and writer slots. A readiness waiter occupies its direction
   until it resolves or its Promise is dropped. A direct operation occupies
   its direction from arming readiness through each notification and syscall
   retry until it completes or its Promise is dropped, including across
   repeated `EAGAIN` re-arms. An immediately successful fast-path syscall does
   not hold a direction slot. A second wait or direct operation in the same
   direction is rejected with `std::logic_error`. Read and write do not
   conflict.

4. **Drop and rebuild** — dropping a pending readiness Promise expires its
   weak resolver and releases the direction slot. Dropping a pending
   `FdOperation` releases its active flag and wait. Either way a later wait
   in that direction succeeds.

5. **Explicit descriptor ownership** — `own` defaults to `false`: `close()`
   and the destructor deregister and settle waits, but leave the descriptor
   open for the caller. With `own == true`, `close()` and the destructor call
   `::close(fd)`. If construction throws with `own == true`, the constructor
   closes `fd` before propagating the exception. An adopted `xSocket` is
   released through its socket owner rather than by an independent
   `::close(fd)`.

6. **Owner-loop operation** — construction, waits, retries, and `close()` run
   on the owning event-loop thread. Moves transfer the shared
   `Arc<AsyncFdState>`. The atomic active flag makes dropping a pending
   Promise from another thread safe.

## Architecture

```text
read(io, buf, len)
    ├── io closed ───────────────→ resolve(-1)
    ├── read slot busy ──────────→ reject(std::logic_error)
    ├── ::read(fd, buf, len)
    │     ├── n >= 0 or non-EAGAIN → resolve(n)
    │     └── EAGAIN/EWOULDBLOCK ─→ FdOperation
    │                                  ├── arm read readiness
    │                                  ├── event → retry ::read
    │                                  ├── EAGAIN → arm again
    │                                  ├── close() → resolve(-1)
    │                                  └── loop shutdown → TaskCancelled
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
| `AsyncFd(fd, own = false)` | | Register `fd` once on the current event loop. A negative `fd` produces an already-closed wrapper. `own == false` (default) keeps descriptor ownership with the caller; `own == true` transfers it. A failed registration leaves waits/operations rejecting with `std::runtime_error`; construction throws `std::runtime_error` if an adopted `xSocket` cannot be configured |
| `readable()` | `Promise<void>` | Wait for readability. Resolves on the next readiness report, or immediately if already closed. A duplicate pending read-direction wait or direct read rejects with `std::logic_error`; failed registration rejects with `std::runtime_error`; an open registration used on a different event loop rejects with `std::logic_error` |
| `writable()` | `Promise<void>` | Wait for writability. Resolves on the next readiness report, or immediately if already closed. A duplicate pending write-direction wait or direct write rejects with `std::logic_error`; failed registration rejects with `std::runtime_error`; an open registration used on a different event loop rejects with `std::logic_error` |
| `close()` | `void` | Settle pending and future waits and release the registration. For a raw descriptor, calls `::close(fd)` only when `own == true`; an adopted `xSocket` is released through its socket owner. Idempotent |
| `fd()` | `int` | Raw descriptor, or `-1` after `close()`, owner-loop shutdown, or when moved from |
| `is_closed()` | `bool` | True after `close()`, when moved from, or after owner-loop shutdown |

### Free Functions

| Function | Returns | Description |
| -------- | --------- | ------------- |
| `read(io, buf, len)` | `Promise<ssize_t>` | Try `::read` immediately; on `EAGAIN`/`EWOULDBLOCK` wait for readability and retry. Resolves `-1` if `io` is closed before the attempt or before a retry; a duplicate in-flight read rejects with `std::logic_error`; failed registration rejects with `std::runtime_error`; a different event loop rejects with `std::logic_error` |
| `write(io, buf, len)` | `Promise<ssize_t>` | Try `::write` immediately; on `EAGAIN`/`EWOULDBLOCK` wait for writability and retry. Same close, duplicate-slot, registration-failure, and loop-binding behavior as `read()` |

## Usage Examples

### Basic read — `.await()`

```cpp
xpp::io::AsyncFd io(fd);
char buf[1024];
ssize_t n = xpp::io::read(io, buf, sizeof(buf)).await();
```

### Read with `then()` chain

```cpp
xpp::io::read(io, buf, 1024).then([](ssize_t n) {
  return n;
}).await();
```

### Parallel read and write waits

```cpp
auto read_wait  = io.readable();
auto write_wait = io.writable(); // independent slots; both armed
```

### Duplicate same-direction wait

```cpp
auto first  = io.readable();
auto second = io.readable(); // awaiting second throws std::logic_error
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
io.close(); // pending resolves; later readable()/writable() resolve immediately
// own == false (default): the caller must still ::close(fd)
// own == true: close() and the destructor already closed fd
```

## Behavior Details

### Duplicate waits and direction independence

`readable()` and `writable()` each occupy their direction slot until the
waiter resolves or the returned Promise is destroyed. A direct `read()` or
`write()` also holds the corresponding slot while its `FdOperation` is pending,
including between a readiness notification and the syscall retry and across
repeated `EAGAIN` re-arms.

A second wait or operation in the same direction receives a Promise rejected
with `std::logic_error`; it does not replace the existing resolver or
operation. A readability wait and a writability wait (or read and write
operations) can be pending together.

### Syscall results and re-arming

`read()` and `write()` retry `EINTR` internally. A successful syscall, EOF, or
another error (for example `EBADF`) is returned directly. On `EAGAIN` or
`EWOULDBLOCK`, the operation arms its direction and waits for a readiness
notification. Readiness is a hint: the next syscall may still return `EAGAIN`,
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

- Pending `readable()`/`writable()` waiters resolve.
- Pending `read()`/`write()` operations resolve with `-1` without invoking the
  syscall again.
- Later `readable()`/`writable()` resolve immediately, and later
  `read()`/`write()` resolve with `-1`. A read on a closed borrowed descriptor
  does not consume data from that descriptor.

`fd` is invalidated before waiters are woken, so a queued retry cannot touch a
borrowed descriptor number that the caller may have closed or reused. With
`own == true`, `close()` also calls `::close(fd)`. With `own == false`, the
caller remains responsible for closing the descriptor, and the borrowed
descriptor must stay open until `close()` or wrapper destruction runs.

### Owning loop shutdown

Each registered `AsyncFdState` is tracked by the owning loop. When that loop is
destroyed, its cancel hook calls `close(true)`:

- Outstanding readiness waits and direct I/O operations reject with
  `xpp::TaskCancelled`.
- A direct operation that already received a readiness notification but has not
  polled again also throws `xpp::TaskCancelled`.
- An owned descriptor is closed; a borrowed descriptor remains open for the
  caller. Wrapper state is closed, so `fd()` becomes `-1` and
  `is_closed()` becomes true.
- Because the registration is closed, later `readable()`/`writable()` resolve
  immediately and later `read()`/`write()` resolve with `-1`.

### Registration failure and event-loop binding

Registration happens once in the constructor. A negative `fd` produces an
already-closed wrapper: `is_closed()` is true, `readable()`/`writable()` resolve
immediately, and `read()`/`write()` resolve with `-1` without a syscall. If no
event loop is bound to the current thread, the loop scheduler is stopping, or
`xEventAdd` fails, the registration is marked failed: `readable()`,
`writable()`, `read()`, and `write()` return Promises rejected with
`std::runtime_error` rather than waiting forever. If an adopted `xSocket`
cannot be configured, construction throws `std::runtime_error`.

A new wait or direct operation on an open registration performed on an event
loop other than the owning loop returns a Promise rejected with
`std::logic_error`. If a pending direct operation still needs a retry (its
registration is open), a blocking `.await()` issued on another loop throws
`xpp::BlockingAwaitError` before running the syscall or changing the wrapped
state; a scheduled task rejects with `std::logic_error`. The original pending
Promise remains intact. On the same thread, a synchronous caller can restore
the owning `WaitScope` and retry the named Promise; a scheduled task stays on
its current executor and cannot drive it.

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

`PromiseResolver<void>` holds an `ArcWeak<ResolveState>`. If a Promise is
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
| Fast path | try syscall, zero overhead | try syscall, zero overhead |
| fd ownership | optional (`own`, default caller owns) | owned by `AsyncFd<T>` |
| Duplicate wait | per direction, rejects `std::logic_error` | single waiter per direction |
