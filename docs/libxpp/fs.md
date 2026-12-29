# Filesystem

Include `<xpp/fs/file.h>` and link `xfs`. After [starting a runtime](promise/executor.md#start-a-runtime), use `runtime->block_on` to drive a root task on its event loop. `xpp::EventLoop` with `xpp::WaitScope` remains the lower-level entry for driving a loop directly.

Use `xpp::PathBuf` to own a native path and `xpp::Path` to borrow one. Unix preserves the original bytes, including non-UTF-8 names. Windows submits native UTF-16 units. The wrapper copies each path during the call, including both names in `rename`. See [path operations](#path-operations) for accepted arguments and validation.

Every asynchronous filesystem operation returns `xpp::Promise<xpp::io::Result<T>>`. A successful read from an empty file yields `Ok(0)` or an empty collection. Opening a missing file for reading yields `Err` with `ErrorKind::NotFound`. These [I/O errors](io/error.md) are values in both exception modes. For a rejected promise, see [submission and cancellation](#submission-and-cancellation).

## Read text with C++11

This program prints the number of bytes in a UTF-8 file. It builds a `PathBuf` from the native argument and passes `as_path()`. The [result continuations](promise/then.md) skip the read on an open error and count bytes only after successful UTF-8 validation. The worker owns a duplicate descriptor, so the local `File` can go out of scope after `read_to_string()` returns.

```cpp
#include <cstdio>

#include <xpp/fs/file.h>
#include <xpp/path.h>
#include <xpp/runtime.h>
#include <xpp/string.h>

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
#else
int main(int argc, char **argv) {
#endif
    if (argc != 2) return 2;
    xpp::PathBuf path(argv[1]);
    auto runtime = xpp::Runtime::builder().build();
    if (!runtime) return 1;

    auto outcome = runtime->block_on([&path] {
        return xpp::fs::File::open(path.as_path())
            .and_then([](xpp::fs::File file) { return file.read_to_string(); })
            .map_ok([](xpp::String text) { return text.len(); })
            .into_result();
    });
    if (!outcome) return 3;
    const auto &length = *outcome;
    if (!length) {
        std::fprintf(stderr, "%s\n", length.unwrap_err().message());
        return 1;
    }
    std::printf("%zu\n", *length);
    return 0;
}
```

The outer result reports a runtime failure such as cancellation. The inner `io::Result<size_t>` reports the byte count or an I/O error. Invalid UTF-8 in the file contents produces `InvalidData`. For arbitrary bytes, use `fs::read(path)` or `file.read_all()`.

## Copy a file with C++20

This program opens a new destination with `O_EXCL`. It submits the copy task through `runtime->block_on`. The coroutine keeps both files in place across every suspension. `io::copy` uses a bounded buffer, retries short writes and propagates a failure from either endpoint. The explicit `close()` makes a final close error observable.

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
    auto runtime = xpp::Runtime::builder().build();
    if (!runtime) return 1;
    auto result = runtime->block_on([&] {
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

The overloads with an explicit offset allow independent operations. They leave the logical cursor in place. Keep the descriptor open and each borrowed buffer alive until completion or cancellation. For `write(text, offset)`, pass a named `xpp::String` or an `xpp::Str` slice and keep the backing storage alive and unmodified. The compiler rejects a temporary `String` here. Use `write("abc", 3, offset)` for a literal at an explicit offset. The two-argument form `write("abc", 3)` writes three bytes at the cursor.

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
| `write(text, offset)` | `size_t` | Borrow a `String` lvalue or a `Str` slice |
| `read_all()` | `Vec<uint8_t>` | Read from offset zero up to the size reported by `fstat` |
| `read_to_string()` | `xpp::String` | Read the same bytes and validate UTF-8 |
| `write_all(buf, len)`, `write_all(text)` | `void` | Copy bytes, a `String`, a `Str` or a C string during the call and write from offset zero, retrying short writes |
| `stat()` | `fs::Stat` | Query descriptor metadata |
| `sync_all()` | `void` | Run `fsync` |
| `close()` | `void` | Transfer the descriptor immediately and close it once. Repeated close succeeds |

Both `write` and `write_all` use the full byte length of a `String` or `Str`, including embedded NULs. `write_all(const char *)` stops at the first NUL and returns `InvalidInput` for a null pointer.

The bulk methods, `stat()` and `sync_all()` duplicate the descriptor during submission. The original handle can then move or close. These operations leave the cursor in place. `File::write_all` overwrites a prefix and preserves any existing suffix. Use `fs::write` to replace the contents of a path.

`File::read_all` targets files with a meaningful size. Concurrent truncation can yield early EOF. A read failure after partial progress returns `Err`. For a stream, use [`io::read_all(reader)`](io/utils.md#reading-through-eof) with a sequential reader.

## Path operations

The `File` factories and the functions below in `xpp::fs` accept `Path`, `PathBuf`, `OsStr`, a native `const OsChar *` or a narrow `const char *`. On Windows, `OsChar` is `wchar_t`. A null pointer or an interior NUL in a length-delimited path returns `io::ErrorKind::InvalidInput` before submission. Pointer arguments end at the first NUL. On Windows, `rename` also returns `InvalidInput` when one path is wide and the other is narrow.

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

The xpp headers default to `XPP_HAS_EXCEPTIONS=0`, even when the compiler supports exceptions. If loop teardown cancels an undelivered filesystem request, `std::move(pending).into_result().await()` returns an outer `Err(xpp::AsyncError::Cancelled)` in either mode. Directly awaiting that rejected promise is fatal by default. With `XPP_ENABLE_EXCEPTIONS=1`, it throws `xpp::TaskCancelled`. See [promise error handling](promise/error.md#handle-a-runtime-failure).

- Open, close, direct reads and writes, and path metadata changes submit [libx filesystem requests](../libx/fs/) during the call. A dropped request retires its borrowed buffers before returning. Cancellation can wait for an active system call.
- `fs::read` and `fs::write` submit the open or create step immediately. Polling the chain after a successful open starts the bulk step. Creation or truncation can therefore happen before the first poll.
- Bulk operations, `File::stat()` and `sync_all()` publish their results from the worker. A retained promise can deliver that result after the loop drains its workers during teardown. Dropping the promise skips a queued callable that has yet to start. Work already running can finish, and bytes already written stay written.
- `close()` relinquishes ownership immediately. If the request is dropped before the worker takes it, the wrapper still closes the descriptor. Await the result to observe errors.
- A missing loop returns `Err` with `raw_xerrno() == xErrno_InvalidContext`. A rejected worker submission also returns `Err`. When a system call fails, `raw_os_error()` reports the worker's saved `errno`. On Windows the filesystem bridge submits the original wide path. Characters outside the ANSI code page remain addressable.

Use [`timeout`](promise/timers.md) to bound a wait and [`CancellationToken`](channels/cancellation_token.md) to signal related tasks. Cancellation is cooperative. Retrying a partially completed write requires knowing which bytes reached the file.
