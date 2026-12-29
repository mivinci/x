# Child processes

Include `<xpp/process.h>` and link `xpp`. Start a command from a member of a [task scope](promise/structured.md). The scope owns the child's lifetime. It waits for the operating system to report the direct child's exit, even when a task fails, the scope times out or the application drops the child handle.

## Run a command

`Command` owns the program, arguments, working directory and environment overrides. Each `arg` supplies one argument, including an empty string. The executable receives arguments directly. To interpret shell syntax, explicitly run a shell and pass it a script.

This C++11 program uses a [caller-driven runtime](promise/executor.md#start-a-runtime) to run a command with a five-second deadline and a 250 ms shutdown grace period. The examples on this page use POSIX programs.

```cpp
#include <cstdio>

#include <xpp/process.h>
#include <xpp/runtime.h>

int main() {
    auto runtime = xpp::Runtime::builder().build();
    if (!runtime) return 1;
    auto result = runtime->block_on([] {
        return xpp::task::scope_for(5000, [](xpp::task::Scope group) {
            return xpp::process::Command("printf")
                .arg("%s\n")
                .arg("hello from a child")
                .output(group, 4096);
        }, 250);
    });

    if (!result) return 124;
    auto &output = result.unwrap();
    if (!output) {
        std::fprintf(stderr, "%s\n", output.unwrap_err().message());
        return 1;
    }
    std::fwrite(output->out.data(), 1, output->out.size(), stdout);
    return output->status.success() ? 0 : 1;
}
```

All four launch methods submit the child immediately. They copy the native launch data before returning, so the same command can be reused.

| Method | Return type | Use |
| --- | --- | --- |
| `spawn(group)` | `io::Result<Child>` | Control the process and take its pipes |
| `spawn_service(group)` | `io::Result<Child>` | Stop the process when its parent's ordinary work finishes |
| `status(group)` | `Promise<io::Result<ExitStatus>>` | Wait for the exit status |
| `output(group, limit)` | `Promise<io::Result<Output>>` | Collect stdout and stderr concurrently |

A missing executable reports an I/O error. A program that starts and exits with code 127 returns a valid `ExitStatus`. `success()` checks for a normal zero exit. `code()` and `signal()` return `Option<int>`. A terminating POSIX signal sets `signal()` and leaves `code()` empty. Windows reports a process exit code. Nonzero exits are ordinary results. The caller decides whether they should fail a larger operation.

Use `current_dir(path)` to change the child's working directory, `env(name, value)` to override one inherited variable and `env_clear()` to reset the child environment. The last assignment to a name wins. The command accepts `OsStr`, `OsString`, `Path` and `PathBuf` as well as text and C strings. POSIX preserves native bytes. Windows uses UTF-16 and quotes arguments for the Microsoft C runtime. An interior NUL or an empty environment name produces `io::ErrorKind::InvalidInput`.

Launch requires membership in the current innermost scope. Launching from an unrelated task is fatal by default. If the scope has stopped accepting children, launch returns an I/O error with `raw_xerrno() == xErrno_Cancelled` before starting an OS process. With [xpp exceptions enabled](promise/error.md#choose-an-exception-mode), these cases throw `std::logic_error` and `xpp::ExecutorClosed`, respectively.

## Waiting and stopping

`Child` is move-only and can travel between workers. The runtime keeps the native process and its I/O registrations on the loop that launched it.

- `id()` returns the child's process ID. `wait()` can be called concurrently or again after exit. Each wait observes the same cached status.
- `xpp::timeout(ms, child.wait())` limits one wait. Dropping that wait leaves the process running. Use `task::scope_for` to put a deadline on the whole operation.
- `cancel()` requests a cooperative stop. `abort()` requests forced termination. Both return before reaping finishes. Await `wait()` to observe the outcome.
- `detach()` or dropping the handle closes the pipe ends it still holds. The child stays in its original scope. A wait created earlier and any endpoints already taken remain usable.

On POSIX each child starts in its own process group. Cancellation sends `SIGTERM` to the group and forced termination sends `SIGKILL`. Windows creates a Job Object and requests a console break when possible, falling back to terminating the job. A direct cancellation request has no timer of its own. A scope deadline, a fault or automatic service shutdown applies the scope's grace period.

## Pipe I/O

Choose `xpp::process::Stdio::Null`, `Inherit` or `Piped` with `stdin_mode`, `stdout_mode` and `stderr_mode`. Standard input defaults to `Null`. Output streams default to `Inherit` for `spawn`, `spawn_service` and `status`, and `Piped` for `output`. A missing inherited stream uses the null device. With explicit pipes, `status()` closes stdin and drains both outputs without storing their contents.

`take_stdin()` returns `Option<ChildStdin>`. `take_stdout()` and `take_stderr()` each return `Option<ChildReader>`. Each piped end can be taken once. A reader implements `read` and the writer implements `write` and `flush`. These operations compose with [I/O utilities](io/utils.md). Keep the supplied buffer alive until the operation completes or is dropped. An endpoint accepts one pending transfer at a time.

This C++20 example sends a small message and collects the echo. Closing stdin tells `cat` to finish. The write and flush complete before the writer is closed.

```cpp
#include <xpp/bytes.h>
#include <xpp/io/utils.h>
#include <xpp/panic.h>
#include <xpp/process.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>

xpp::Promise<xpp::io::Result<xpp::process::Output>> echo(xpp::task::Scope group) {
    auto child = xpp::process::Command("cat")
        .stdin_mode(xpp::process::Stdio::Piped)
        .stdout_mode(xpp::process::Stdio::Piped)
        .spawn(group);
    if (!child) co_return xpp::err(child.unwrap_err());

    auto input = child->take_stdin().unwrap();
    auto sent = co_await xpp::io::write_all(input, "hello", 5);
    if (!sent) co_return xpp::err(sent.unwrap_err());
    auto flushed = co_await input.flush();
    if (!flushed) co_return xpp::err(flushed.unwrap_err());
    input.close();
    co_return co_await child->wait_with_output(4096);
}

int main() {
    auto runtime = xpp::Runtime::builder().workers(2).build();
    if (!runtime) return 1;
    auto output = runtime->block_on([] { return xpp::task::scope(echo); });
    XPP_ASSERT(output && output->status.success(), "cat should exit successfully");
    XPP_ASSERT(output->out == xpp::Bytes::from("hello"), "unexpected echo from cat");
}
```

Each streaming pipe buffers at most 16 KiB in the driver while the child runs. A successful write accepts a possibly short prefix. `flush()` waits for accepted bytes to reach the OS pipe and reports delayed write errors. Closing stdin lets accepted bytes drain and then delivers EOF. A zero-byte result from a nonempty read marks EOF. Dropping a pending read or write withdraws the wait. Bytes accepted by earlier completed calls stay committed.

For large bidirectional transfers, drive the writer and both readers concurrently, for example with `xpp::all`. A child can block on a full output pipe while its parent is still writing. `wait()` leaves stdin and output handling to the caller. Close stdin if the child needs EOF, and consume piped output while it runs.

### Bounded capture

`wait_with_output(limit)` closes the stdin end still held by `Child` and claims its remaining readers once. It includes buffered data from those readers. A reader already taken belongs to its new owner and contributes an empty `Bytes` to the result. Use [`into_operation()`](promise/combinators.md#resume-an-operation) to retry a timed wait for the same capture.

`Output` holds `status`, `out` and `err`. The two binary `Bytes` values share a limit of 16 MiB by default. Reaching the exact limit succeeds. A further byte terminates the process and produces `io::ErrorKind::LimitExceeded`. At direct child exit the driver drains the finite output already in the OS pipes. Descendants that retain a writer cannot keep a wait open indefinitely.

## Companion processes

Use `spawn_service(group)` for a temporary server or helper. Wait for a readiness signal such as a protocol handshake, then start the work that needs it. The [companion service rules](promise/structured.md#companion-services) also apply to the process. When its submitting task and ordinary child subtrees finish, the runtime stops the service, waits through any grace period and reaps the child before delivering the parent result.

## Run the example

```sh
cmake --build build --target xpp_process
build/libxpp/xpp_process --timeout-ms 1000 --max-bytes 4096 -- printf '%s\n' 'two words'
build/libxpp/xpp_process --timeout-ms 50 -- sleep 10
```

The `--` separator passes subsequent options to the child. After capture the program forwards stdout and stderr separately. It returns the child's exit code, `128 + signal` on POSIX, 124 for a deadline, 127 for a missing program or 125 for other I/O errors.
