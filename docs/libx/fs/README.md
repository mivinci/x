# Filesystem requests

`<x/fs/fs.h>` exposes synchronous and asynchronous filesystem operations through `xFsReq`. Initialize the structure to zero, set the operation and its inputs, then submit one request at a time. A callback selects asynchronous execution on the current event loop's worker pool.

`xFsReq` stores paths as `const char *` for compatibility. Its last Windows field is `const wchar_t *wide_path`. Zero-initialize `xFsReq` on every platform, including Windows. When `path` is non-null, the operation uses that narrow path in the process ANSI code page even if `wide_path` is also set. When `path` is null and `wide_path` is non-null, the operation uses the wide path. Unicode filenames should use `wide_path` instead. On Unix the narrow path is the native byte sequence. The C API expects NUL-terminated path buffers and does not validate interior NUL bytes.

## Submission and ownership

| Call | Result | Who owns the request next |
| --- | --- | --- |
| `xFsReqSubmit(req)` with `cb == NULL` | The operation's `xErrno` | The caller, immediately on return |
| `xFsReqSubmit(req)` with a callback | `xErrno_Pending` on acceptance | The loop borrows it until delivery, successful cancellation or loop destruction |
| `xFsReqSubmitManaged(req, on_cancel)` | Same submission rules | On loop destruction, an undelivered asynchronous request reaches `on_cancel(req)` after the worker releases it |
| `xFsReqCancel(req)` | `xErrno_Ok` if cancellation wins | The caller can reuse or release the request and its buffers on return |

Enter the target loop before asynchronous submission. The worker performs the filesystem call and the owner dispatches `req->cb(req)` once. The caller supplies the request, paths, open file and I/O storage. Keep these alive and avoid modifying them while borrowed. Callback code can reuse the request for the next operation.

A failed submission schedules neither callback. `xErrno_InvalidArg` covers a null request. An allocation or work submission failure returns `xErrno_NoMemory`. Check the return code before waiting for a callback. Inspect `req->result` for the operation's outcome. A worker's thread-local `errno` is unavailable on the loop thread.

## Operations

| `op` | Required inputs | Outputs on success |
| --- | --- | --- |
| `xFsOpOpen` | `path` (or Windows `wide_path`), `flags`, `mode` | `out_file` |
| `xFsOpClose` | `file` | `retval` |
| `xFsOpRead` | `file`, writable `buf`, `len`, `offset` | `retval` bytes read, `done = true` |
| `xFsOpWrite` | `file`, readable `buf`, `len`, `offset` | `retval` bytes written, `done = true` |
| `xFsOpStat` | `path` (or Windows `wide_path`) | `stat.size`, `stat.mode`, `stat.mtime`, `stat.ctime` |
| `xFsOpMkdir` | `path` (or Windows `wide_path`), `mode` | `retval` |
| `xFsOpUnlink`, `xFsOpRmdir` | `path` (or Windows `wide_path`) | `retval` |
| `xFsOpRename` | Use `path` or `wide_path` for the original name and `buf` for the new NUL-terminated name. When the original uses `wide_path`, `buf` is a `const wchar_t *` in the same wide encoding. | `retval` |

`xFile` is an opaque handle. On POSIX use `xFsFileFromFd(fd)` and `xFsFileFd(file)` to convert descriptors, including descriptor zero. On Windows the same pair converts CRT file descriptors. Win32 `HANDLE` values use a different API. A null handle maps to `-1`. These conversions borrow the descriptor without taking ownership. On a failed system call, `os_error` records the worker's `errno` on POSIX or the `errno` value mapped from a Win32 error on Windows. Each execution clears this field first.

Transfers use explicit byte offsets. A single read or write can transfer fewer bytes than requested. The two `xFsStat` time fields hold milliseconds since the Unix epoch. Use `arg` for callback context and leave `_work` and `_private` to the library. A path operation with both `path` and `wide_path` null is rejected with `xErrno_InvalidArg`.

## Asynchronous open and close

This C99 example opens its own executable on POSIX. The request and callback state live in `main` through loop destruction. If submitting the close fails, the callback closes the file synchronously.

```c
#include <fcntl.h>
#include <x/base/event.h>
#include <x/fs/fs.h>

static void closed(xFsReq *req) {
    int *status = req->arg;
    *status = req->result == xErrno_Ok ? 0 : 1;
}

static void opened(xFsReq *req) {
    if (req->result != xErrno_Ok) return;
    req->op = xFsOpClose;
    req->file = req->out_file;
    req->cb = closed;
    if (xFsReqSubmit(req) != xErrno_Pending) {
        req->cb = NULL;
        xFsReqSubmit(req);
    }
}

int main(int argc, char **argv) {
    if (argc < 1) return 1;
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);
    int status = 1;
    xFsReq req = {0};
    req.op = xFsOpOpen;
    req.path = argv[0];
    req.flags = O_RDONLY;
    req.cb = opened;
    req.arg = &status;
    if (xFsReqSubmit(&req) == xErrno_Pending)
        xEventLoopRun(loop, X_RUN_DEFAULT);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return status;
}
```

## Cancellation and shutdown

A successful `xFsReqCancel` suppresses both completion and cleanup callbacks. A worker already in a system call can finish before cancellation returns. Cancellation waits until the worker has released the borrowed storage. A write, rename or other filesystem side effect may already have occurred. The library closes a successfully opened file whose result cannot be delivered.

If dispatch or a previous cancellation has claimed the request, `xFsReqCancel` returns `xErrno_InvalidState`. A racing caller must keep the request alive through the cancellation call and coordinate with the callback before freeing it. Passing `NULL` returns `xErrno_InvalidArg`.

The following example submits a managed request and cancels it on the owner thread before dispatch. If cancellation succeeds, the same storage is immediately available for a synchronous stat.

```c
#include <x/base/event.h>
#include <x/fs/fs.h>

static void record_delivery(xFsReq *req) {
    int *count = req->arg;
    ++*count;
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);
    int count = 0;
    xFsReq req = {0};
    req.op = xFsOpStat;
    req.path = ".";
    req.cb = record_delivery;
    req.arg = &count;
    int ok = xFsReqSubmitManaged(&req, record_delivery) == xErrno_Pending;
    if (ok) ok = xFsReqCancel(&req) == xErrno_Ok;
    if (ok) {
        req.cb = NULL;
        ok = xFsReqSubmit(&req) == xErrno_Ok;
    }
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return ok && count == 0 ? 0 : 1;
}
```

See [Event loop and worker callbacks](../base/event.md) and [C++ filesystem promises](../../libxpp/fs.md).
