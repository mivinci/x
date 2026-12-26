# I/O errors

`xpp::io::Result<T>` is an alias for `xpp::Result<T, xpp::io::Error>`. A fallible asynchronous read returns `Promise<io::Result<size_t>>`. Check the result before using the count. When the destination has room, `Ok(0)` indicates EOF. A failed read returns `Err(error)`, including when an earlier read succeeded.

Use `kind()` to decide what to do. Use `message()` for diagnostics and the raw accessors to inspect the original code. The error travels with the result, so it survives suspension and thread changes.

## Runtime failures and contract violations

Use [`.into_result()`](../promise/error.md#handle-a-runtime-failure) to handle runtime failures in either mode. For example, `reader.read(buf, len).into_result().await()` returns `xpp::Result<xpp::io::Result<size_t>, xpp::AsyncError>`. Check the outer result for cancellation (`xpp::AsyncError::Cancelled`), then the inner result for an I/O error or byte count.

By default, xpp disables exception propagation and supports `-fno-exceptions`. Directly awaiting a rejected promise is fatal in this mode. With [xpp exceptions enabled](../promise/error.md#choose-an-exception-mode) (`-DXPP_ENABLE_EXCEPTIONS=1`), a direct wait rethrows the failure, such as `xpp::TaskCancelled`.

I/O contract violations are [fatal by default](../panic.md#fatal-error-handler), even with `.into_result()`. With xpp exceptions enabled, polling an occupied slot or reporting more bytes than requested throws `std::logic_error`. A blocking wait inside an ordinary task, callback or coroutine throws `xpp::BlockingAwaitError` in that mode.

## Handle a missing path

This C++11 program prints the size of a file, treats a missing path as an expected outcome and reports other failures. An empty file prints a size of zero.

```cpp
#include <cstdio>

#include <xpp/event.h>
#include <xpp/fs/file.h>
#include <xpp/io/error.h>

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto metadata = xpp::fs::stat(argv[1]).await();
    if (metadata) {
        std::printf("%lld\n", static_cast<long long>(metadata->size));
        return 0;
    }
    auto error = metadata.unwrap_err();
    if (error.kind() == xpp::io::ErrorKind::NotFound) {
        std::puts("missing");
        return 0;
    }
    std::fprintf(stderr, "%s\n", error.message());
    return 1;
}
```

## ErrorKind

| Variant | Meaning or typical source |
| --- | --- |
| `InvalidInput` | Malformed address, null buffer with a positive length, or `EINVAL` |
| `InvalidData` | Failed decoding, such as invalid UTF-8 in `File::read_to_string()` |
| `NotFound` | Missing path, `ENOENT` or `xErrno_NotFound` |
| `AlreadyExists` | A path already exists, `EEXIST` |
| `BadDescriptor` | Invalid or closed descriptor, `EBADF` |
| `IsDirectory` | A file operation received a directory, `EISDIR` |
| `NotDirectory` | A path component must be a directory, `ENOTDIR` |
| `PermissionDenied` | `EACCES` or `EPERM` |
| `OutOfMemory` | `ENOMEM` or `xErrno_NoMemory` |
| `LimitExceeded` | [`copy_counted`](utils.md#byte-counts-and-limits) observed another byte beyond the permitted total |
| `HostNotFound` | A DNS lookup failed or found no results |
| `AddrInUse` | `EADDRINUSE` or `xErrno_AlreadyExists` |
| `AddrNotAvailable` | `EADDRNOTAVAIL` |
| `ConnectionRefused` | `ECONNREFUSED` |
| `ConnectionReset` | `ECONNRESET` |
| `BrokenPipe` | `EPIPE` |
| `TimedOut` | `ETIMEDOUT` or `xErrno_Timeout` |
| `EndOfStream` | EOF before the first byte of a nonempty `read_exact` |
| `UnexpectedEof` | EOF after a partial `read_exact` |
| `WriteZero` | A nonempty write made no progress during a transfer |
| `Other` | An uncategorized error or a negative count from a legacy endpoint |

In a length-prefixed protocol, `EndOfStream` at the start of a header can mean a clean shutdown. Once a header announces a nonempty payload, either EOF result indicates an incomplete frame. See [exact transfers](utils.md#exact-transfers).

## Error sources

An `Error` stores one 32-bit code. `kind()` derives the category from it. `message()` uses the system message for an OS error and the category description otherwise. An unrecognized OS or libx error keeps its raw code.

| Constructor | `raw_os_error()` | `raw_xerrno()` |
| --- | --- | --- |
| `Error::from_errno(e)` with a positive OS error | `e` | `xErrno_Ok` |
| `Error::from_xerrno(e)` with a libx error | `0` | `e` |
| `Error::from_kind(k)` | `0` | `xErrno_Ok` |

`from_errno` accepts positive codes below `0x40000000`. A zero, a negative return value such as `-1`, or a code outside that range produces `Other` with no raw error. `from_xerrno(xErrno_Ok)` also produces `Other`. Represent success with `Ok`. When adapting a system call, save `errno` immediately on failure.

```cpp
#include <cerrno>

#include <xpp/io/error.h>
#include <xpp/panic.h>

int main() {
    using xpp::io::Error;
    using xpp::io::ErrorKind;
    auto system = Error::from_errno(ECONNREFUSED);
    XPP_ASSERT(system.kind() == ErrorKind::ConnectionRefused &&
               system.raw_os_error() == ECONNREFUSED, "expected the original OS error");
    auto dns = Error::from_xerrno(xErrno_DnsNotFound);
    XPP_ASSERT(dns.kind() == ErrorKind::HostNotFound && dns.raw_xerrno() == xErrno_DnsNotFound,
               "expected the original DNS error");
    auto data = Error::from_kind(ErrorKind::InvalidData);
    XPP_ASSERT(data.raw_os_error() == 0 && data.raw_xerrno() == xErrno_Ok,
               "a kind alone has no raw error code");
}
```
