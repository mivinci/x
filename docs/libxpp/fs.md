# Filesystem

Include `<xpp/fs/file.h>` and link `xfs`. Submit work through `xpp::Runtime::block_on`. It drives a root task on the runtime's event loop. `xpp::EventLoop` with `xpp::WaitScope` remains the lower-level entry for driving a loop directly. Every path-taking operation accepts `xpp::Path`, `xpp::PathBuf`, `xpp::OsStr`, a native `OsChar *` (on Windows, `wchar_t *`) or a narrow C string. The wrapper copies the path during submission, including both names in `rename`, so the caller need not keep a borrowed path alive after the call.

Native paths use the operating system's filesystem encoding. Unix uses the original path bytes and Windows submits wide native units. A native `Path`, `PathBuf` or `OsStr` containing an interior NUL returns `io::ErrorKind::InvalidInput` before submission. A narrow C `const char *` is consumed only up to its first NUL, so later bytes cannot be checked. On Windows, mixing a wide native path with a narrow C string in `rename` also returns `InvalidInput` before submission. Other Windows name restrictions and filesystem failures come from the OS and propagate as their actual errors.

Every asynchronous filesystem operation returns `xpp::Promise<xpp::io::Result<T>>`. A successful read from an empty file yields `Ok(0)` or an empty collection. A missing file yields `Err` with `ErrorKind::NotFound`. Check the result before using the file or its contents. See [I/O errors](io/error.md) and [result continuations](promise/then.md).

## Read text with C++11

This program prints the number of bytes in a UTF-8 file. It builds a `PathBuf` from the argument and passes `as_path()`. Names containing non-UTF-8 bytes on Unix or full Unicode on Windows work correctly. `runtime.block_on` submits the read task. `and_then` skips the read on an open error. `map_ok` runs only after successful validation. The worker owns a duplicate descriptor, so the local `File` can go out of scope after `read_to_string()` returns.

```cpp
#include <cstdio>

#include <xpp/fs/file.h>
#include <xpp/path.h>
#include <xpp/runtime.h>

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
#else
int main(int argc, char **argv) {
#endif
    if (argc != 2) return 2;
    xpp::PathBuf path(argv[1]);
    xpp::Runtime runtime;

    auto length = runtime.block_on([&path] {
        return xpp::fs::File::open(path.as_path())
            .and_then([](xpp::fs::File file) { return file.read_to_string(); })
            .map_ok([](xpp::String text) { return text.len(); });
    });
    if (!length) {
        std::fprintf(stderr, "%s\n", length.unwrap_err().message());
        return 1;
    }
    std::printf("%zu\n", *length);
    return 0;
}
```

For arbitrary bytes, use `fs::read(path)` or `file.read_all()`. Invalid UTF-8 produces `InvalidData` only when converting to text.

## Copy a file with C++20

This program opens a new destination with `O_EXCL`. It submits the copy task through `runtime.block_on`. The coroutine keeps both files in place across every suspension. `io::copy` uses a bounded buffer, retries short writes and propagates a failure from either endpoint. The explicit `close()` makes a final close error observable.

```cpp
#include <fcntl.h>

#include <cstdio>
#include <utility>

#include <xpp/fs/file.h>
#include <xpp/io/utils.h>
#include <xpp/path.h>
#include <xpp/runtime.h>

xpp::Promise<xpp::io::Result<void>> copy_new(xpp::PathBuf source, xpp::PathBuf destination) {
    auto input = co_await xpp::fs::File::open(source);
    if (!input) co_return xpp::err(input.unwrap_err());
    auto output = co_await xpp::fs::File::open(destination, O_WRONLY | O_CREAT | O_EXCL);
    if (!output) co_return xpp::err(output.unwrap_err());
    auto copied = co_await xpp::io::copy(*input, *output);
    if (!copied) co_return copied;
    co_return co_await output->close();
}

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
#else
int main(int argc, char **argv) {
#endif
    if (argc != 3) return 2;
    xpp::PathBuf source(argv[1]);
    xpp::PathBuf destination(argv[2]);
    xpp::Runtime runtime;
    auto result = runtime.block_on([&] {
        return copy_new(std::move(source), std::move(destination));
    });
    if (!result) {
        std::fprintf(stderr, "%s\n", result.unwrap_err().message());
        return 1;
    }
    return 0;
}
```

A failed copy can leave a partial destination. To guarantee durability before reporting success, check `sync_all()` before closing.

## File ownership and positioning

`File` is move-only. A default-constructed, closed or moved-from file reports `is_open() == false` and `raw_fd() == -1`. `raw_fd()` and `File::from_raw_fd(fd)` use a POSIX fd on POSIX and a Windows CRT descriptor on Windows. `File::from_raw_fd(fd)` takes ownership of that existing descriptor, including descriptor zero. `raw_fd()` borrows it. Destruction and move assignment close the previously owned descriptor synchronously.

The logical cursor starts at zero. `read(buf, len)` and `write(buf, len)` submit a positional operation at the current cursor. Their continuation advances the cursor by the successful count when the result is consumed. If `len` exceeds `max(off_t)` minus the current cursor, `read(buf, len)` and `write(buf, len)` return an `Err` whose `raw_os_error()` is `EOVERFLOW` before submission, leaving the file and cursor unchanged. Finish one cursor operation before starting the next. Two outstanding operations can observe the same offset. Keep the `File` open and unmoved until the continuation completes.

The overloads with an explicit offset allow independent operations. They leave the logical cursor in place. Keep the descriptor open and each borrowed buffer alive until completion or cancellation. A positional write taking a string borrows its storage too. Use the three-argument form `write(data, len, offset)` for a literal at an explicit offset. The two-argument form `write("abc", 3)` writes three bytes at the cursor.

## File API

The result column gives `T` in `Promise<io::Result<T>>`.

| Operation | T | Behavior |
| --- | --- | --- |
| `File::open(path)` | `File` | Open for reading |
| `File::open(path, flags, mode = 0644)` | `File` | Pass POSIX flags and creation mode |
| `File::create(path, mode = 0644)` | `File` | Open for writing and create or truncate |
| `read(buf, len)`, `write(buf, len)` | `size_t` | One transfer at the cursor, possibly short |
| `read(buf, len, offset)`, `write(buf, len, offset)` | `size_t` | One positional transfer |
| `read(Span<uint8_t>, offset)`, `write(Span<const uint8_t>, offset)` | `size_t` | Borrow the span's storage |
| `write(string, offset)` | `size_t` | Borrow `xpp::String` or `std::string` |
| `read_all()` | `Vec<uint8_t>` | Read from offset zero up to the size reported by `fstat` |
| `read_to_string()` | `xpp::String` | Read the same bytes and validate UTF-8 |
| `write_all(buf, len)`, `write_all(string)` | `void` | Copy the input during the call and write it from offset zero, retrying short writes |
| `stat()` | `fs::Stat` | Query descriptor metadata |
| `sync_all()` | `void` | Run `fsync` |
| `close()` | `void` | Transfer the descriptor immediately and close it once. Repeated close succeeds |

The bulk methods, `stat()` and `sync_all()` duplicate the descriptor during submission. The original handle can then move or close. These operations leave the cursor in place. `File::write_all` overwrites a prefix and preserves any existing suffix. Use `fs::write` to replace the contents of a path.

`File::read_all` targets files with a meaningful size. Concurrent truncation can yield early EOF. A read failure after partial progress returns `Err`. For a stream, use [`io::read_all(reader)`](io/utils.md#reading-through-eof) with a sequential reader.

## Path operations

The wrapper copies paths during the call, including both paths for `rename`. A null pointer or a native path with an interior NUL returns `InvalidInput` before submission. A narrow C string has no length. It ends at its first NUL, so a later interior NUL cannot reach validation. A well-formed path that does not name an existing entry returns `NotFound` when the operation needs that entry. The following functions live in `xpp::fs`. Their path arguments accept `Path`, `PathBuf`, `OsStr`, a native `OsChar *` or a narrow C string.

| Operation | T | Behavior |
| --- | --- | --- |
| `stat(path)` | `Stat` | Query metadata by path |
| `exists(path)` | `bool` | `Ok(false)` for `ENOENT` or `ENOTDIR`. Other failures, including denied access, return `Err` |
| `read(path)` | `Vec<uint8_t>` | Open and read from offset zero |
| `write(path, buf, len)` | `void` | Copy the input, create or truncate the file and write all bytes |
| `create_dir(path, mode = 0755)` | `void` | Create a single directory |
| `remove_file(path)` | `void` | Unlink the path |
| `remove_dir(path)` | `void` | Remove an empty directory |
| `rename(old_path, new_path)` | `void` | Rename a path |

`Stat` contains `size`, `mode`, `mtime` and `ctime`. `File::stat()` reports timestamps in seconds since the Unix epoch. `fs::stat(path)` reports milliseconds at whole-second resolution. `ctime` records the last metadata change. See [native strings and paths](path.md#c-boundary-rules) for the encoding and NUL rules shared with `Path`.

## Submission and cancellation

- Open, close, direct reads and writes, and path metadata changes submit [libx filesystem requests](../libx/fs/) during the call. A dropped request retires its borrowed buffers before returning. Cancellation can wait for an active system call. Destroying the loop rejects an undelivered request with `xpp::TaskCancelled`.
- `fs::read` and `fs::write` submit the open or create step immediately. Polling the chain after a successful open starts the bulk step. Creation or truncation can therefore happen before the first poll.
- Bulk operations, `File::stat()` and `sync_all()` publish their results from the worker. A retained promise can deliver that result after the loop drains its workers during teardown. Dropping the promise skips a queued callable that has yet to start. Work already running can finish, and bytes already written stay written.
- `close()` relinquishes ownership immediately. If the request is dropped before the worker takes it, the wrapper still closes the descriptor. Await the result to observe errors.
- A missing loop returns `Err` with `raw_xerrno() == xErrno_InvalidContext`. A rejected worker submission also returns `Err`. When a system call fails, `raw_os_error()` reports the worker's saved `errno`. On Windows the filesystem bridge submits the original wide path. Characters outside the ANSI code page remain addressable.

Use [`timeout`](promise/timers.md) to bound a wait and [`CancellationToken`](channels/cancellation_token.md) to signal related tasks. Cancellation is cooperative. Retrying a partially completed write requires knowing which bytes reached the file.
