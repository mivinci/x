# Filesystem

Include `<xpp/fs/file.h>` and link `xfs`. The C++ wrapper uses POSIX descriptors and the current event loop's worker pool. Bind an `xpp::EventLoop` with `xpp::WaitScope` before submitting work.

Every asynchronous filesystem operation returns `xpp::Promise<xpp::io::Result<T>>`. A successful read from an empty file yields `Ok(0)` or an empty collection. A missing file yields `Err` with `ErrorKind::NotFound`. Check the result before using the file or its contents. See [I/O errors](io/error.md) and [result continuations](promise/then.md).

## Read text with C++11

This program prints the number of bytes in a UTF-8 file. `and_then` skips the read on an open error. `map_ok` runs only after successful validation. The worker owns a duplicate descriptor, so the local `File` can go out of scope after `read_to_string()` returns.

```cpp
#include <cstdio>

#include <xpp/event.h>
#include <xpp/fs/file.h>

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);

    auto length = xpp::fs::File::open(argv[1])
        .and_then([](xpp::fs::File file) { return file.read_to_string(); })
        .map_ok([](xpp::String text) { return text.len(); })
        .await();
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

This program opens a new destination with `O_EXCL`. The coroutine keeps both files in place across every suspension. `io::copy` uses a bounded buffer, retries short writes and propagates a failure from either endpoint. The explicit `close()` makes a final close error observable.

```cpp
#include <fcntl.h>

#include <cstdio>

#include <xpp/event.h>
#include <xpp/fs/file.h>
#include <xpp/io/utils.h>

using Done = xpp::io::Result<void>;
using xpp::fs::File;

xpp::Promise<Done> copy_new(const char *source, const char *destination) {
    auto input = co_await File::open(source);
    if (!input) co_return Done(xpp::err, input.unwrap_err());
    auto output = co_await File::open(destination, O_WRONLY | O_CREAT | O_EXCL);
    if (!output) co_return Done(xpp::err, output.unwrap_err());
    auto copied = co_await xpp::io::copy(*input, *output);
    if (!copied) co_return copied;
    co_return co_await output->close();
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto result = copy_new(argv[1], argv[2]).await();
    if (!result) {
        std::fprintf(stderr, "%s\n", result.unwrap_err().message());
        return 1;
    }
    return 0;
}
```

A failed copy can leave a partial destination. To guarantee durability before reporting success, check `sync_all()` before closing.

## File ownership and positioning

`File` is move-only. A default-constructed, closed or moved-from file reports `is_open() == false` and `raw_fd() == -1`. `File::from_raw_fd(fd)` takes ownership of an existing descriptor, including descriptor zero. `raw_fd()` borrows it. Destruction and move assignment close the previously owned descriptor synchronously.

The logical cursor starts at zero. `read(buf, len)` and `write(buf, len)` submit a positional operation at the current cursor. Their continuation advances the cursor by the successful count when the result is consumed. Finish one cursor operation before starting the next. Two outstanding operations can observe the same offset. Keep the `File` open and unmoved until the continuation completes.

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

The wrapper copies paths during the call, including both paths for `rename`. On POSIX a path is a NUL-terminated byte string. The following functions live in `xpp::fs`.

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

`Stat` contains `size`, `mode`, `mtime` and `ctime`. `File::stat()` reports timestamps in seconds since the Unix epoch. `fs::stat(path)` reports milliseconds at whole-second resolution. `ctime` records the last metadata change.

## Submission and cancellation

- Open, close, direct reads and writes, and path metadata changes submit [libx filesystem requests](../libx/fs/) during the call. A dropped request retires its borrowed buffers before returning. Cancellation can wait for an active system call. Destroying the loop rejects an undelivered request with `xpp::TaskCancelled`.
- `fs::read` and `fs::write` submit the open or create step immediately. Polling the chain after a successful open starts the bulk step. Creation or truncation can therefore happen before the first poll.
- Bulk operations, `File::stat()` and `sync_all()` publish their results from the worker. A retained promise can deliver that result after the loop drains its workers during teardown. Dropping the promise skips a queued callable that has yet to start. Work already running can finish, and bytes already written stay written.
- `close()` relinquishes ownership immediately. If the request is dropped before the worker takes it, the wrapper still closes the descriptor. Await the result to observe errors.
- A missing loop returns `Err` with `raw_xerrno() == xErrno_InvalidContext`. A rejected worker submission also returns `Err`. When a system call fails, `raw_os_error()` reports the worker's saved `errno`.

Use [`timeout`](promise/timers.md) to bound a wait and [`CancellationToken`](channels/cancellation_token.md) to signal related tasks. Cancellation is cooperative. Retrying a partially completed write requires knowing which bytes reached the file.
