# command.h — Async Command Executor

## Introduction

`command.h` provides an asynchronous command executor that spawns child processes over `xEventLoop` with stdout/stderr capture, streaming, or discard modes. On POSIX it uses `fork()` and `execvp()` with independent process groups for timeout and cancellation. Each child's event loop watches for exit and collects the status with `waitpid()`.

## Design Philosophy

1. **Event-Loop Integrated** — Commands are spawned asynchronously and their lifecycle (I/O readiness, timeout, exit) is managed entirely through the event loop. No blocking `waitpid()` polling is needed.

2. **Independent Process Groups** — Each child is placed in its own process group via `setpgid()`. This ensures that `killpg()` on timeout/cancellation kills the entire process tree (including any grandchildren), avoiding orphaned processes.

3. **Flexible Output Handling** — Three output modes (Capture, Stream, Discard) cover the full spectrum from "I need the full output" to "I just want a live feed" to "I don't care about output at all." Each of stdout and stderr can be configured independently.

4. **PTY Support** — An optional pseudo-terminal mode (`xCommandInput_Pty`) allocates a PTY for the child, merging stdout and stderr into a single stream. This is essential for programs that behave differently when connected to a terminal (e.g., colored output, interactive prompts).

5. **Graceful Cancellation** — `xCommandExecutorCancel()` sends `SIGTERM` first, then escalates to `SIGKILL` after a grace period. This gives well-behaved processes a chance to clean up.

## Architecture

```mermaid
graph TD
    APP["Application"] -->|"xCommandExecutorSubmit()"| EXEC["xCommandExecutor<br/>(Executor)"]
    EXEC -->|"fork() + execvp()"| CHILD["Child Process"]

    subgraph "Event Loop"
        EXEC -->|"child PID"| EXIT["Exit Watch"]
        EXEC -->|"stdout/stderr fd"| IOWATCH["I/O Watch"]
        EXEC -->|"timeout_ms"| TIMER["Timer Watch"]
    end

    CHILD -->|"exit"| EXIT
    CHILD -->|"stdout/stderr data"| IOWATCH
    TIMER -->|"timeout fired"| EXEC

    EXIT -->|"exit status"| EXEC
    EXEC -->|"on_done after output EOF"| APP
    IOWATCH -->|"on_stdout / on_stderr"| APP

    style APP fill:#4a90d9,color:#fff
    style EXEC fill:#f5a623,color:#fff
    style CHILD fill:#50b86c,color:#fff
```

## API Reference

### Types

| Type | Description |
| --- | --- |
| `xCommandOutputMode` | Enum: `xCommandOutput_Capture`, `xCommandOutput_Stream`, `xCommandOutput_Discard` |
| `xCommandInputMode` | Enum: `xCommandInput_Pipe` (default), `xCommandInput_Pty` |
| `xCommandConf` | Configuration struct for a command invocation |
| `xCommandResult` | Result struct populated on command completion |
| `xCommandExecutor` | Opaque handle to a command executor |
| `xCommandExecutorOutputFunc` | `void (*)(xCommandExecutor, const char *data, size_t len, void *ud)` — streaming output callback |
| `xCommandExecutorDoneFunc` | `void (*)(xCommandExecutor, const xCommandResult *result, void *ud)` — completion callback |

### xCommandConf Fields

| Field | Type | Description |
| --- | --- | --- |
| `cmd` | `const char *` | Program path (required, searched in `$PATH`) |
| `argv` | `const char **` | Argument vector (NULL-terminated, may be NULL) |
| `envp` | `const char **` | Environment (NULL = inherit parent) |
| `cwd` | `const char *` | Working directory (NULL = inherit) |
| `timeout_ms` | `uint64_t` | Timeout in milliseconds (0 = no timeout) |
| `stdout_cap` | `size_t` | Max stdout bytes to capture (0 = unlimited) |
| `stderr_cap` | `size_t` | Max stderr bytes to capture (0 = unlimited, ignored in PTY mode) |
| `stdout_mode` | `xCommandOutputMode` | How to handle stdout |
| `stderr_mode` | `xCommandOutputMode` | How to handle stderr (ignored in PTY mode) |
| `input_mode` | `xCommandInputMode` | `xCommandInput_Pipe` (default) or `xCommandInput_Pty` |

### xCommandResult Fields

| Field | Type | Description |
| --- | --- | --- |
| `exit_code` | `int` | Exit status (valid if `signaled == 0`) |
| `signaled` | `int` | Non-zero if killed by signal; holds signal number |
| `timed_out` | `int` | Non-zero if killed due to timeout |
| `stdout_buf` | `const char *` | Captured stdout (NULL in Stream/Discard mode) |
| `stdout_len` | `size_t` | Length of captured stdout |
| `stderr_buf` | `const char *` | Captured stderr (NULL in Stream/Discard/PTY mode) |
| `stderr_len` | `size_t` | Length of captured stderr |
| `elapsed_ms` | `uint64_t` | Wall-clock duration from spawn to exit |
| `pty_fd` | `int` | PTY master fd (valid while running, -1 otherwise) |

### Functions

| Function | Signature | Description | Thread Safety |
| --- | --- | --- | --- |
| `xCommandExecutorCreate` | `xCommandExecutor xCommandExecutorCreate(xEventLoop loop)` | Create a command executor bound to the given event loop. | Not thread-safe |
| `xCommandExecutorDestroy` | `void xCommandExecutorDestroy(xCommandExecutor exec)` | Destroy an executor. If running, kills the child process group (SIGKILL) and waits. NULL-safe. | Not thread-safe |
| `xCommandExecutorSubmit` | `xErrno xCommandExecutorSubmit(xCommandExecutor exec, const xCommandConf *conf, xCommandExecutorOutputFunc on_stdout, xCommandExecutorOutputFunc on_stderr, xCommandExecutorDoneFunc on_done, void *ud)` | Submit a command for asynchronous execution. Returns `xErrno_Busy` if already running. | Not thread-safe (call from event loop thread) |
| `xCommandExecutorCancel` | `xErrno xCommandExecutorCancel(xCommandExecutor exec)` | Cancel a running command (SIGTERM → SIGKILL after 5s). Returns `xErrno_InvalidState` if not running. | Not thread-safe |
| `xCommandExecutorPid` | `int xCommandExecutorPid(xCommandExecutor exec)` | Return the PID of the running child, or -1 if idle. NULL-safe. | Bound loop thread |
| `xCommandExecutorIsRunning` | `int xCommandExecutorIsRunning(xCommandExecutor exec)` | Return non-zero if a command is currently running. NULL-safe. | Bound loop thread |
| `xCommandExecutorPtyFd` | `int xCommandExecutorPtyFd(xCommandExecutor exec)` | Return the PTY master fd while a PTY command is running, otherwise -1. NULL-safe. | Bound loop thread |
| `xCommandExecutorStdinFd` | `int xCommandExecutorStdinFd(xCommandExecutor exec)` | Borrow the pipe's write end or the PTY master, or receive -1 when unavailable. The executor closes the fd. | Bound loop thread |

## Usage Examples

### Capture stdout

```c
#include <stdio.h>
#include <x/base/command.h>
#include <x/base/event.h>

static void on_done(xCommandExecutor exec, const xCommandResult *result, void *ud) {
    xEventLoop loop = (xEventLoop)ud;
    if (result->exit_code == 0) {
        printf("Output: %.*s\n", (int)result->stdout_len, result->stdout_buf);
    }
    xEventLoopStop(loop);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);
    xCommandExecutor exec = xCommandExecutorCreate(loop);

    const char *argv[] = {"hello", "world", NULL};
    xCommandConf conf = {0};
    conf.cmd          = "/bin/echo";
    conf.argv         = argv;
    conf.stdout_mode  = xCommandOutput_Capture;
    conf.stderr_mode  = xCommandOutput_Discard;

    xErrno status = xCommandExecutorSubmit(exec, &conf, NULL, NULL, on_done, loop);
    if (status == xErrno_Ok) xEventLoopRun(loop, X_RUN_DEFAULT);

    xCommandExecutorDestroy(exec);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return status == xErrno_Ok ? 0 : 1;
}
```

### Stream stdout in real time

```c
#include <stdio.h>
#include <x/base/command.h>
#include <x/base/event.h>

static void on_stdout(xCommandExecutor exec, const char *data, size_t len, void *ud) {
    fwrite(data, 1, len, stdout);
}

static void on_done(xCommandExecutor exec, const xCommandResult *result, void *ud) {
    xEventLoop loop = (xEventLoop)ud;
    xEventLoopStop(loop);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);
    xCommandExecutor exec = xCommandExecutorCreate(loop);

    const char *argv[] = {"-c", "for i in 1 2 3; do echo line $i; done", NULL};
    xCommandConf conf = {0};
    conf.cmd          = "/bin/sh";
    conf.argv         = argv;
    conf.stdout_mode  = xCommandOutput_Stream;
    conf.stderr_mode  = xCommandOutput_Discard;

    xErrno status = xCommandExecutorSubmit(exec, &conf, on_stdout, NULL, on_done, loop);
    if (status == xErrno_Ok) xEventLoopRun(loop, X_RUN_DEFAULT);

    xCommandExecutorDestroy(exec);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return status == xErrno_Ok ? 0 : 1;
}
```

### Timeout and cancellation

```c
#include <stdio.h>
#include <x/base/command.h>
#include <x/base/event.h>

static void on_done(xCommandExecutor exec, const xCommandResult *result, void *ud) {
    xEventLoop loop = (xEventLoop)ud;
    if (result->timed_out) {
        printf("Command timed out after %llu ms\n",
               (unsigned long long)result->elapsed_ms);
    }
    xEventLoopStop(loop);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);
    xCommandExecutor exec = xCommandExecutorCreate(loop);

    const char *argv[] = {"60", NULL};
    xCommandConf conf = {0};
    conf.cmd          = "/bin/sleep";
    conf.argv         = argv;
    conf.timeout_ms   = 3000;  /* 3-second timeout */
    conf.stdout_mode  = xCommandOutput_Discard;
    conf.stderr_mode  = xCommandOutput_Discard;

    xErrno status = xCommandExecutorSubmit(exec, &conf, NULL, NULL, on_done, loop);
    if (status == xErrno_Ok) xEventLoopRun(loop, X_RUN_DEFAULT);

    xCommandExecutorDestroy(exec);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return status == xErrno_Ok ? 0 : 1;
}
```

### PTY mode with stdin

```c
#include <stdio.h>
#include <unistd.h>
#include <x/base/command.h>
#include <x/base/event.h>

static void on_done(xCommandExecutor exec, const xCommandResult *result, void *ud) {
    xEventLoop loop = (xEventLoop)ud;
    if (result->stdout_buf) {
        printf("Output: %.*s\n", (int)result->stdout_len, result->stdout_buf);
    }
    xEventLoopStop(loop);
}

static void on_stdout(xCommandExecutor exec, const char *data, size_t len, void *ud) {
    fwrite(data, 1, len, stdout);
    fflush(stdout);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);
    xCommandExecutor exec = xCommandExecutorCreate(loop);

    const char *argv[] = {"-n", "1", NULL};
    xCommandConf conf = {0};
    conf.cmd          = "/usr/bin/head";  /* exit after one line */
    conf.argv         = argv;
    conf.stdout_mode  = xCommandOutput_Stream;
    conf.stderr_mode  = xCommandOutput_Discard;
    conf.input_mode   = xCommandInput_Pty;
    conf.timeout_ms   = 3000;

    xErrno status = xCommandExecutorSubmit(exec, &conf, on_stdout, NULL, on_done, loop);

    /* Write to the child's stdin via the PTY master fd */
    int pty_fd = xCommandExecutorPtyFd(exec);
    if (pty_fd < 0 || write(pty_fd, "hello\n", 6) != 6) status = xErrno_SysError;

    if (status == xErrno_Ok) xEventLoopRun(loop, X_RUN_DEFAULT);

    xCommandExecutorDestroy(exec);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return status == xErrno_Ok ? 0 : 1;
}
```

### Custom working directory and environment

```c
#include <stdio.h>
#include <x/base/command.h>
#include <x/base/event.h>

static void on_done(xCommandExecutor exec, const xCommandResult *result, void *ud) {
    xEventLoop loop = (xEventLoop)ud;
    printf("Exit code: %d\n", result->exit_code);
    if (result->stdout_buf) {
        printf("pwd: %.*s\n", (int)result->stdout_len, result->stdout_buf);
    }
    xEventLoopStop(loop);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);
    xCommandExecutor exec = xCommandExecutorCreate(loop);

    const char *envp[] = {"MY_VAR=42", NULL};
    xCommandConf conf = {0};
    conf.cmd          = "/bin/pwd";
    conf.cwd          = "/tmp";
    conf.envp         = envp;
    conf.stdout_mode  = xCommandOutput_Capture;
    conf.stderr_mode  = xCommandOutput_Discard;

    xErrno status = xCommandExecutorSubmit(exec, &conf, NULL, NULL, on_done, loop);
    if (status == xErrno_Ok) xEventLoopRun(loop, X_RUN_DEFAULT);

    xCommandExecutorDestroy(exec);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return status == xErrno_Ok ? 0 : 1;
}
```

## Use Cases

1. **Shell Command Execution** — Run system commands (e.g., `git`, `docker`, build tools) asynchronously and capture their output without blocking the event loop.

2. **Process Pipeline Integration** — Use streaming mode to feed a child process's output into another system in real time (e.g., log aggregation, progress monitoring).

3. **Interactive Programs** — PTY mode enables interaction with programs that require a terminal (e.g., SSH sessions, REPLs, text editors with colored output).

4. **Build/Deploy Automation** — Run build scripts with timeout enforcement. If a build hangs, it is automatically killed after the configured timeout.

5. **Health Checks** — Periodically execute diagnostic commands and parse their output to determine system health.

## Best Practices

- **Always set `on_done`.** The completion callback is the only way to know when a command finishes. It fires even on timeout or cancellation, so you can always clean up in one place.

- **Keep each executor on its loop.** To query or cancel a command from another worker, post the request to the owning loop with `xEventLoopPost()`. Keep the executor alive through the posted callback.

- **Use `stdout_cap` / `stderr_cap` to limit memory.** Unbounded capture can exhaust memory if a command produces large output. Set a cap to prevent this.

- **Use Discard mode when output is not needed.** This avoids the overhead of reading and buffering output entirely.

- **Be aware of PTY line editing.** In PTY mode, the child's terminal driver may echo input and insert `\r` before `\n`. Strip `\r` if you need clean output.

## Comparison with Other Libraries

| Feature | xbase command.h | `popen()` / `pclose()` | `posix_spawn()` | libuv `uv_spawn` |
| --- | --- | --- | --- | --- |
| **Async / Event-Loop** | Yes (xEventLoop) | No (blocking) | No (blocking wait) | Yes (uv_loop) |
| **stdout + stderr** | Separate capture/stream | stdout only | Manual pipe setup | Separate pipes |
| **Streaming** | Yes (callbacks) | Line-by-line only | Manual | Yes (callbacks) |
| **PTY Support** | Yes (`xCommandInput_Pty`) | No | No | No (external) |
| **Timeout** | Built-in (`timeout_ms`) | Manual | Manual | Manual (`uv_timer`) |
| **Cancellation** | `xCommandExecutorCancel()` (SIGTERM→SIGKILL) | `kill()` + `pclose()` | `kill()` + `waitpid()` | `uv_process_kill()` |
| **Process Groups** | Yes (independent via `setpgid`) | No | No | No (manual) |
| **Platform** | macOS + Linux | POSIX | POSIX | Cross-platform |

**Key Differentiator:** xbase's command executor is deeply integrated with the event loop, providing built-in timeout, cancellation with graceful escalation, independent process groups, and PTY support — features that require significant boilerplate with lower-level APIs.

## Implementation Details

### Output Modes

| Mode | stdout/stderr behavior | `xCommandResult` fields |
| --- | --- | --- |
| `xCommandOutput_Capture` | Accumulate into internal buffers | `stdout_buf` / `stderr_buf` + `stdout_len` / `stderr_len` populated |
| `xCommandOutput_Stream` | Deliver chunks via callbacks | `stdout_buf` / `stderr_buf` are NULL; use `on_stdout` / `on_stderr` callbacks |
| `xCommandOutput_Discard` | Redirect to `/dev/null` | `stdout_buf` / `stderr_buf` are NULL |

### Input Modes

| Mode | Description |
| --- | --- |
| `xCommandInput_Pipe` | The default mode connects the child's stdin to a pipe. Use `xCommandExecutorStdinFd()` to write input. stdout and stderr have independent output modes. |
| `xCommandInput_Pty` | Allocate a pseudo-terminal for the child. The child's stdin, stdout, and stderr are all connected to the PTY slave side. The parent reads from the PTY master fd. |

**PTY mode implications:**

- stdout and stderr are merged into a single stream (the PTY master).
- `stderr_mode` is effectively ignored — there is no separate stderr stream.
- In Capture mode, all output goes to `result.stdout_buf` only; `result.stderr_buf` is always NULL.
- The `on_stderr` callback is never invoked.
- `result.pty_fd` is set to the master fd while the command is running, allowing the caller to write to the child's stdin. It is set to `-1` after the command completes.

### Process Lifecycle

On POSIX, enter the executor's event loop before submitting a command. Submitting
from outside the bound loop returns `xErrno_InvalidState`. Independent loops can
run commands concurrently. Each loop stays active until it has collected the exit
status and drained the output, even when both streams are discarded. The completion
callback runs after submission returns, including for a child that exits during startup.

The kqueue backend watches `EVFILT_PROC` with `NOTE_EXIT`. Linux uses a pidfd
when available. If a watch cannot be installed, the loop checks the child's status
on its next turn and every 10 ms thereafter. Applications retain control of
`SIGCHLD` and should leave the executor's children for it to reap.

```mermaid
flowchart TD
    SUBMIT["xCommandExecutorSubmit()"]
    FORK["fork() + execvp()"]
    SETPGID["setpgid() → own process group"]
    RUNNING["Command running"]
    CHECK_CHILD{"Child exited?"}
    CHECK_EXIT{"Output drained?"}
    DONE["on_done(result)"]
    TIMEOUT{"Timeout expired?"}
    CANCEL{"xCommandExecutorCancel()?"}
    SIGTERM["killpg(SIGTERM)"]
    GRACE{"Grace period (5s)"}
    SIGKILL["killpg(SIGKILL)"]

    SUBMIT --> FORK
    FORK --> SETPGID
    SETPGID --> RUNNING
    RUNNING --> CHECK_CHILD
    CHECK_CHILD -->|Yes| CHECK_EXIT
    CHECK_EXIT -->|Yes| DONE
    CHECK_EXIT -->|No| RUNNING
    CHECK_CHILD -->|No| TIMEOUT
    TIMEOUT -->|No| CANCEL
    CANCEL -->|No| RUNNING
    TIMEOUT -->|Yes| SIGTERM
    CANCEL -->|Yes| SIGTERM
    SIGTERM --> GRACE
    GRACE -->|"exited"| CHECK_EXIT
    GRACE -->|"still alive"| SIGKILL
    SIGKILL --> CHECK_CHILD

    style SUBMIT fill:#4a90d9,color:#fff
    style DONE fill:#50b86c,color:#fff
    style SIGKILL fill:#e74c3c,color:#fff
```

### Sequential Execution

Calling `xCommandExecutorSubmit()` while a command is running returns `xErrno_Busy`.
The executor enters the idle state before invoking `on_done`. The callback may
submit the next command or destroy the executor. Copy any captured output you
need first. Reusing or destroying the executor releases the previous buffers.

## Direct child processes

Use `<x/base/process.h>` to manage a child on the current event loop and choose how to buffer its streams. The POSIX backend shares its per-child exit watcher with the command executor. It leaves unrelated children and the application's `SIGCHLD` handler alone.

Enter the owning loop before calling `xProcessSpawn()` and use the handle on that loop's thread. Supply both callbacks. The function borrows the configuration until it returns, sets the handle to `NULL` on failure and sets `errno` for `xErrno_SysError`. On success, `xProcessPid()` identifies the direct child.

- `program` supplies the executable and `argv[0]`. `args` is a NULL-terminated list of additional arguments. Use native bytes on POSIX and UTF-16 on Windows.
- `cwd` selects the working directory. A NULL `env` inherits the environment. A NULL-terminated array of `NAME=value` entries replaces it, or overrides matching names if `extend_env` is set.
- Each stream defaults to `xProcessStdio_Null`. Use `xProcessStdio_Inherit` for a parent stream or `xProcessStdio_Piped` for explicit I/O. A missing inherited stream uses the null device.

`xProcessWrite()` writes stdin. `xProcessRead()` reads stdout or stderr. Advance by the returned count, which may be short. Buffers are borrowed only during the call. `xErrno_Again` arms one readiness notification for that pipe. Retry at the same offset in `on_ready`. A successful nonempty read request returning zero bytes means EOF. Use `xProcessClosePipe()` to release a pipe or send EOF on stdin.

`on_exit` reports the direct child's exit once, after spawn returns. Check `status->error` for a collection error, then `signal` for a POSIX signal or `code` for the exit code. At exit the backend closes stdin, stops readiness notifications and makes the remaining output available as a finite snapshot. Drain it in `on_exit` even if a descendant still holds a writer.

`xProcessTerminate(process, 0)` sends SIGTERM to the POSIX process group or requests a Windows console break when available. A nonzero force argument sends SIGKILL or terminates the Windows job. Keep driving the loop until exit. Either callback may call `xProcessDestroy()`. Destroying a live process suppresses callbacks and synchronously terminates and reaps it. Release the handle before destroying the loop.

### Read stdout on POSIX

```c
#include <stdio.h>

#include <x/base/event.h>
#include <x/base/process.h>

struct Run {
  xEventLoop loop;
  int failed;
};

static void drain(xProcess child, xProcessPipe pipe, void *arg) {
  struct Run *run = arg;
  char bytes[4096];
  for (;;) {
    size_t n;
    xErrno rc = xProcessRead(child, pipe, bytes, sizeof(bytes), &n);
    if (rc == xErrno_Again) return;
    if (rc != xErrno_Ok || fwrite(bytes, 1, n, stdout) != n) {
      run->failed = 1;
      xProcessClosePipe(child, pipe);
      return;
    }
    if (!n) return;
  }
}

static void exited(xProcess child, const xProcessStatus *status, void *arg) {
  struct Run *run = arg;
  if (!run->failed) drain(child, xProcessPipe_Stdout, run);
  if (status->error || status->signal || status->code) run->failed = 1;
  xProcessDestroy(child);
  xEventLoopStop(run->loop);
}

int main(void) {
  struct Run run = {xEventLoopCreate(), 0};
  if (!run.loop) return 1;
  xEventLoopEnter(run.loop);
  const char *args[] = {"%s\n", "hello", NULL};
  xProcessConf conf = {0};
  conf.program = "printf";
  conf.args = args;
  conf.out = xProcessStdio_Piped;
  xProcess child;
  if (xProcessSpawn(&conf, drain, exited, &run, &child) == xErrno_Ok) {
    drain(child, xProcessPipe_Stdout, &run);
    xEventLoopRun(run.loop, X_RUN_DEFAULT);
  } else {
    run.failed = 1;
  }
  xEventLoopLeave();
  xEventLoopDestroy(run.loop);
  return run.failed;
}
```
