# Filesystem

`xpp::fs::File` is a POSIX C++ wrapper around libx's `xfs` module. It
provides Promise-returning file operations that compose with `.then()`,
`co_await`, `.await()`, and fibers. Filesystem syscalls run on a worker
thread or thread pool; event-loop callbacks only publish Promise results.

The wrapper exposes two I/O styles on the same handle:

- positional I/O with an `off_t` (`pread`/`pwrite`, cursor unchanged)
- cursor I/O without an offset (uses an internal cursor, unchanged kernel
  file position)

The file descriptor is owned by `File`. `File` is move-only, and its
destructor closes an open descriptor synchronously.

## Standalone C++11 Example

This program uses `.await()` only from `main`, which has an entered event
loop. It creates a file, reads it with the internal cursor, checks a
positional read, and exercises failure reporting.

```cpp
#include <cassert>
#include <cstdio>
#include <cstring>
#include <unistd.h>

#include <fcntl.h>
#include <xpp/event.h>
#include <xpp/fs/file.h>
#include <xpp/promise.h>

int main() {
  char path[80];
  std::snprintf(path, sizeof(path), "/tmp/xpp_fs_cpp11_%ld.txt", static_cast<long>(getpid()));
  std::remove(path);

  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  auto writer = xpp::fs::File::create(path).await();
  assert(writer.is_open());

  const char text[] = "hello\n";
  writer.write_all(text, sizeof(text) - 1).await();
  writer.close().await();
  assert(!writer.is_open());
  assert(writer.raw_fd() == -1);

  auto reader = xpp::fs::File::open(path).await();
  assert(reader.is_open());

  char first[3] = {};
  char rest[16] = {};
  assert(reader.read(first, sizeof(first)).await() == 3);
  assert(reader.read(rest, sizeof(rest)).await() == 3);
  assert(std::memcmp(first, "hel", 3) == 0);
  assert(std::memcmp(rest, "lo\n", 3) == 0);

  char head[3] = {};
  assert(reader.read(head, sizeof(head), 0).await() == 3);
  assert(std::memcmp(head, "hel", 3) == 0);
  assert(reader.read(rest, sizeof(rest)).await() == 0);

  auto file_stat = reader.stat().await();
  auto path_stat = xpp::fs::stat(path).await();
  assert(file_stat.size == 6 && path_stat.size == 6);
  // file_stat.mtime/ctime are in seconds; path_stat values are in milliseconds.

  char absent[96];
  std::snprintf(absent, sizeof(absent), "%s.missing", path);
  auto missing = xpp::fs::File::open(absent).await();
  assert(!missing.is_open() && missing.raw_fd() == -1);

  auto bad_io = xpp::fs::File::open(path, O_WRONLY).await();
  assert(bad_io.is_open());
  ssize_t error = bad_io.read(head, sizeof(head), 0).await();
  assert(error < 0);

  reader.close().await();
  xpp::fs::remove_file(path).await();
  assert(!xpp::fs::exists(path).await());
  return 0;
}
```

## Standalone C++20 Example

This program uses `co_await` inside a coroutine and `.await()` only at the
top level in `main`.

```cpp
#include <cassert>
#include <cstdio>
#include <cstring>
#include <unistd.h>

#include <xpp/event.h>
#include <xpp/fs/file.h>
#include <xpp/promise.h>

xpp::Promise<void> round_trip(const char *path) {
  auto out = co_await xpp::fs::File::create(path);
  assert(out.is_open());

  char data[] = "coroutine";
  auto pending = out.write_all(data, sizeof(data) - 1);
  std::memset(data, 'x', sizeof(data) - 1);
  co_await std::move(pending);
  co_await out.close();

  auto in = co_await xpp::fs::File::open(path);
  assert(in.is_open());

  char buf[16] = {};
  ssize_t n = co_await in.read(buf, sizeof(buf), 0);
  assert(n == 9);
  assert(std::memcmp(buf, "coroutine", 9) == 0);

  auto st = co_await in.stat();
  assert(st.size == 9);
  co_await in.close();
}

int main() {
  char path[80];
  std::snprintf(path, sizeof(path), "/tmp/xpp_fs_cpp20_%ld.txt", static_cast<long>(getpid()));
  std::remove(path);

  xpp::EventLoop loop;
  if (!loop) return 1;
  xpp::WaitScope scope(loop);

  xpp::Promise<void> task = round_trip(path);
  task.await();
  std::remove(path);
  return 0;
}
```

Use `.await()` from a synchronous top-level caller or an xpp fiber. Inside
tasks, event callbacks, promise continuations, and coroutines, return a
`Promise<T>` or use `co_await`; a blocking `.await()` raises
`xpp::BlockingAwaitError` there. An asynchronous `xfs` submission also
requires an entered event loop on the submitting thread.

## Opening, `is_open`, and Errors

`File::open(path)` uses `O_RDONLY` with mode 0. `File::open(path, flags,
mode)` forwards POSIX flags and mode (`0644` by default). `File::create`
uses `O_WRONLY | O_CREAT | O_TRUNC`.

An OS open failure in `File::open` or `File::create` resolves to a
`File` whose `is_open()` is false and `raw_fd()` is `-1`:

```cpp
auto file = xpp::fs::File::open("/no/such/file").await();
bool opened = file.is_open(); // false; no exception from the OS failure
```

`is_open()` reports wrapper ownership state:

- true after a successful `open`/`create` or `from_raw_fd(fd)` with `fd >= 0`
- false for a default-constructed, failed-open, moved-from, or `close()`-marked
  handle
- `close()` clears `is_open()` and sets `raw_fd()` to `-1` immediately, before
  the asynchronous close finishes
- `is_open()` is not an OS health check; a raw invalid non-negative descriptor
  still reports open

`from_raw_fd(fd)` takes ownership without duplicating or validating the
descriptor. It starts the internal cursor at 0 rather than reading the
descriptor's current kernel file offset. Closing or destroying that `File`
closes `fd`; do not also close `fd` elsewhere.

Missing loop bindings and submission failures reject the operation with
`std::runtime_error`. Destruction of the loop can reject outstanding
`xfs` requests with `xpp::TaskCancelled`. The result of an OS call depends on
the operation. See [Failure reporting](#return-values-and-failure-reporting).

## Cursor and Offset Order

`read(buf, len)` and `write(buf, len)` use the handle's internal
`m_cursor`, which starts at 0. When called, they sample the cursor and pass
that value as the offset to a single `pread` or `pwrite`:

```text
start at cursor 0
read(buf, 3)    -> pread(offset 0), 3 bytes; cursor becomes 3 on completion
read(buf, 8)    -> pread(offset 3), n bytes; cursor becomes 3 + n on completion
```

The worker syscall is submitted immediately when the Promise is created.
The cursor advances only in the completion continuation, by a positive
transferred count when that continuation is driven. Dropping a cursor
Promise before driving it does not advance the cursor even if the syscall
already completed. A negative result never changes the cursor.

Serialize cursor operations. Do not start the next cursor read/write until
the previous Promise has completed or was dropped. Concurrent cursor
operations sample the same cursor value and update it in completion order,
so their byte totals do not represent one sequential stream.

`read(buf, len, offset)` and `write(buf, len, offset)` use the supplied
offset for `pread`/`pwrite` and never change `m_cursor` or the kernel file
position. They may run concurrently with each other. A short transfer can
return fewer bytes than requested; retry at `offset + n` or, for cursor I/O,
after the returned Promise settles.

`read_all()`, `read_to_string()`, and `write_all()` always access offset 0
and leave `m_cursor` unchanged. There is no seek, cursor setter, or
cursor query. `from_raw_fd` ignores the kernel position, so positional I/O
from `File` is independent of prior `read`/`write` calls on the raw `fd`.

## Borrowed Buffers, Copying, and Duplicated Descriptors

Direct read/write overloads borrow the caller's storage; they do not copy
it:

- `read(void *buf, size_t len[, off_t offset])` and
  `read(Span<uint8_t>, off_t)` borrow a writable destination buffer.
- `write(const void *buf, size_t len[, off_t offset])`,
  `write(Span<const uint8_t>, off_t)`, and `write(const std::string&, off_t)`
  borrow readable source storage. For the string overload, do not mutate,
  reallocate, or destroy the string while the operation is pending.

Keep a borrowed buffer alive and accessible until its Promise settles or
is destroyed. Destroying a Promise cancels its request; a successful
`xFsReqCancel` waits for an already-running syscall to release the request
and buffer before returning. If dispatch already won, the completion
callback runs later without touching the destroyed Promise. Cancellation
cannot undo a syscall that already wrote or renamed data.

Direct `read`/`write` calls do not duplicate the descriptor and capture
`this` in the cursor continuation. Keep that `File` open and unmoved until
each direct operation settles or its Promise is dropped. Do not call
`close()` on the original handle while one is pending.

`write_all` and the free `write(path, buf, len)` copy the input bytes
synchronously before returning. The caller may immediately reuse or
destroy the source buffer afterwards. `write_all(const std::string&)`
delegates to the same copy.

The adapter copies each path, including the rename target and its trailing NUL,
into its own `xpp::Vec<char>` during submission. The caller may reuse the `const char *` storage
after the call returns.

`sync_all()`, `File::stat()`, `read_all()`, `read_to_string()`, and
`write_all()` duplicate the descriptor synchronously with
`fcntl(fd, F_DUPFD_CLOEXEC, 1)` and let the worker own the duplicate. The
duplicate shares the open file description with the original descriptor.
The worker closes only its duplicate when work finishes. As a result, the
caller may close or destroy the original `File` after these calls return.
Descriptor duplication failures throw `std::system_error` synchronously.
On a closed file, this applies to `write_all` and `sync_all`. The read helpers
return empty data and `stat` returns its error sentinel. The free `write`
function retains the newly created file until the worker finishes.

## Return Values and Failure Reporting

Direct `read`/`write` Promise results are `ssize_t`:

- `>= 0` is the number of bytes transferred; 0 is EOF for reads
- a worker system-call failure is `-xErrno`, specifically
  `-xErrno_SysError` for the failing POSIX call, not `-errno`. The worker's
  `errno` is not captured or propagated
- cursor `read`/`write` on a handle with `is_open() == false` resolves to
  `-1` without submitting a request
- explicit-offset `read`/`write` do not check `is_open()`; an invalid
  descriptor reaches the worker and resolves to a negative `xErrno` (or
  another syscall failure)

`Stat` uses `size == -1` as its error sentinel; other fields are 0 on
error. `exists(path)` returns false for any failed `stat`, including
permission errors, and true for an existing file, directory, or valid
symlink target.

| Operation | Result on failure |
| --- | --- |
| `File::write_all()`, `sync_all()` | A failed worker syscall rejects with `std::system_error` |
| `write(path, buf, len)` | Creation failure rejects with `std::runtime_error` and write failure rejects with `std::system_error` |
| `close()`, `create_dir`, `remove_file`, `remove_dir`, `rename` | A failed request rejects with `std::runtime_error` |
| `File::stat()`, `stat(path)` | `Stat{-1, 0, 0, 0}` |
| `read_all()`, `read_to_string()`, `read(path)` | Empty or truncated data |

The bulk read helpers take one size snapshot with `fstat` and read up to
that size. They return the bytes collected before EOF or a read error.
`read_to_string()` treats those bytes as opaque.

`write_all()` starts at offset 0 and advances through short writes.
A failed write or zero progress rejects the promise. Any prefix already
written stays in the file. The cursor and any existing trailing bytes
are preserved. Both bulk write functions reject a null input of nonzero
length synchronously with `std::invalid_argument`.

`close()` transfers the descriptor to the close request and marks the
handle closed immediately. Dropping a queued close still releases the
descriptor. Closing an already-closed handle returns a ready promise.
The destructor and move assignment close synchronously and ignore errors.

## Stat Time Units

The two APIs currently expose different units for the same kernel fields:

| API | `mtime` / `ctime` |
| --- | --- |
| `File::stat()` (`fstat` worker) | seconds since the Unix epoch (`st_mtime`, `st_ctime`) |
| free `stat(path)` (`xfs` `xFsOpStat`) | milliseconds since the Unix epoch (`seconds * 1000`, whole-second resolution) |

`size` is bytes and `mode` is the raw `st_mode` value (permissions and file
type bits); there are no `is_dir`/`is_file` helpers. On error both return
`size == -1`, `mode == 0`, `mtime == 0`, `ctime == 0`. See
[Stat](#stat) for the field table.

## Available Methods and Limits

`File` provides only the methods listed below, plus move construction and
move assignment. Free functions cover common path operations.

Limitations to account for:

- POSIX-only API. The header includes POSIX file headers directly and has
  no Windows descriptor abstraction.
- No seek, cursor getter/setter, explicit truncate, size getter, chmod/chown,
  directory listing, recursive copy/remove, locking, memory mapping, or
  public duplication API.
- No `File::open(std::string)` overload and no path-level
  `read_to_string` helper.
- `read`/`write` issue one syscall and may transfer fewer bytes than
  requested. Neither `write_all` nor free `write` accepts an offset.
- Bulk reads can return partial data after a read error. Use positional
  reads when the caller must distinguish an error from EOF.

- The internal cursor is wrapper state, not the kernel file position. The
  handle's fields (`m_open`, `m_fd`, `m_cursor`) are unsynchronized; use a
  handle from one thread at a time and serialize cursor I/O.
- `Promise<T>` is single-consumer and move-only; do not poll the same
  Promise from multiple threads.
- `File` methods are available in C++11; `co_await`/`co_return` require
  C++20 coroutine support.

## API Reference

### File

| Method | Returns | Description |
| --- | --- | --- |
| `open(path)` | `Promise<File>` | Read-only (`O_RDONLY`, mode 0) |
| `open(path, flags, mode = 0644)` | `Promise<File>` | Open with POSIX flags and mode |
| `create(path, mode = 0644)` | `Promise<File>` | `O_WRONLY \| O_CREAT \| O_TRUNC` |
| `from_raw_fd(fd)` | `File` | Own `fd` without duplication; cursor starts at 0 |
| `read(buf, len)` | `Promise<ssize_t>` | Read at internal cursor, then advance on completion |
| `read(buf, len, offset)` | `Promise<ssize_t>` | Read at explicit offset; cursor unchanged |
| `read(Span<uint8_t>, offset)` | `Promise<ssize_t>` | Span overload of positional read |
| `write(buf, len)` | `Promise<ssize_t>` | Write at internal cursor, then advance on completion |
| `write(buf, len, offset)` | `Promise<ssize_t>` | Write at explicit offset; cursor unchanged |
| `write(Span<const uint8_t>, offset)` | `Promise<ssize_t>` | Span overload of positional write |
| `write(const std::string&, offset)` | `Promise<ssize_t>` | Borrow string data for positional write |
| `write_all(buf, len)` | `Promise<void>` | Copy input, `pwrite` from offset 0 |
| `write_all(const std::string&)` | `Promise<void>` | Copy string, `pwrite` from offset 0 |
| `close()` | `Promise<void>` | Mark closed now, close descriptor asynchronously |
| `sync_all()` | `Promise<void>` | `fsync` using a duplicated descriptor |
| `stat()` | `Promise<Stat>` | `fstat`; time fields in seconds; sentinel on error |
| `read_all()` | `Promise<Vec<uint8_t>>` | Read from offset 0 using `fstat` size; cursor unchanged |
| `read_to_string()` | `Promise<std::string>` | Read opaque bytes from offset 0; cursor unchanged |
| `raw_fd()` | `int` | Owned descriptor, or `-1` if closed/moved-from |
| `is_open()` | `bool` | Wrapper ownership state, not an OS health check |

### Free Functions

| Function | Returns | Description |
| --- | --- | --- |
| `stat(path)` | `Promise<Stat>` | Metadata by path; time fields in milliseconds |
| `exists(path)` | `Promise<bool>` | `stat(path)` success (`size >= 0`); false on any error |
| `read(path)` | `Promise<Vec<uint8_t>>` | Open read-only and read all; errors return empty/truncated |
| `write(path, buf, len)` | `Promise<void>` | Copy input, create/truncate, write from offset 0 |
| `create_dir(path, mode = 0755)` | `Promise<void>` | Create directory; rejects on failure |
| `remove_file(path)` | `Promise<void>` | Unlink; rejects on failure |
| `remove_dir(path)` | `Promise<void>` | Remove empty directory; rejects on failure |
| `rename(old_path, new_path)` | `Promise<void>` | Rename; paths copied during submission; rejects on failure |

### Stat

| Field | Type | Description |
| --- | --- | --- |
| `size` | `off_t` | File size in bytes; `-1` on error |
| `mode` | `int` | Raw `st_mode` permissions and type bits |
| `mtime` | `uint64_t` | Modification time; seconds for `File::stat()`, milliseconds for `stat(path)` |
| `ctime` | `uint64_t` | Status-change time; seconds for `File::stat()`, milliseconds for `stat(path)` |

## Implementation Notes

### Two Paths

```text
File::open/create, read/write, close, stat(path), mkdir/unlink/rmdir/rename
    -> FsAdapterBase -> xFsReqSubmitManaged -> xfs worker pool
    -> event-loop callback -> PromiseResolver

File::stat/read_all/read_to_string/write_all/sync_all
    -> duplicate fd (except free write keeps Arc<File>)
    -> xpp::work -> worker syscall loop -> PromiseResolver
```

Direct adapters own an `xFsReq` and its path storage. The libx operation
and adapter each hold a reference to the in-flight request. Loop
destruction invokes the adapter cleanup hook; cancellation returns
ownership so the request can be retired safely. `FsIoAdapter` converts a
worker `xErrno` result to `-xErrno`; `FsVoidAdapter` rejects a failed request;
`FsStatAdapter` converts failures to `{-1, 0, 0, 0}`.

`File::write_all` and the free `write` copy input storage before offloading
the `pwrite` loop. `File::read_all` and `read_to_string` size their output
from one `fstat` and issue a `pread` loop. These operations do not use the
cursor.

### Cursor Update in a Continuation

The cursor overloads capture `this` in `.then([this](ssize_t n) { ... })`.
The worker performs positional I/O; only that continuation updates
`m_cursor`, and only by a positive `n` when the Promise is driven. This is
why cursor operations must be serialized and why a `File` used by an
unsettled direct operation must outlive that Promise.

### Close Ownership

`File::close()` marks `m_open = false` and `m_fd = -1` before returning the
Promise, then hands the descriptor to `FsCloseAdapter`. If its Promise is
dropped while the request is still queued, request cleanup submits a
synchronous close; if the worker is already running or dispatch has
claimed the request, that close completes normally. `close_sync()` uses a
callback-free `xFsReqSubmit` and needs no entered loop.

## See Also

- [Promise overview](promise/)
- [Waiting for a promise](promise/await.md)
- [C++20 coroutines](promise/coroutine.md)
- [C filesystem requests](../libx/fs/)
