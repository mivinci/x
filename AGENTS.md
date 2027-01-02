# AGENTS.md

X provides C99 libraries in `libx/` and header-only C++ bindings in `libxpp/`.
Run commands from the repository root. Start with the public header, its callers and
the nearest test. Use the CMake targets to identify which backends the build selects.

## Shared work and review

- Give each contributor a file scope, the shared API contract and one observable
  acceptance case. Pass review findings and their reproductions to anyone working
  on the same boundary. Use separate build directories for concurrent builds.
- Derive assertions from the public contract. For example, take two snapshots
  with a write between them to check both the capture boundary and retention.
  Use explicit signals to force concurrency cases and unblock peers on failure.
  Check totals against the actual loop counts and the configured capacity.
- Verify changes through real callers and dependencies, including both settings
  of feature switches. Report the exact commands and outcomes, distinguishing
  syntax checks, linked tests and measurements. Flag anything still unverified.
- Review the integrated diff for duplicate logic, work added to hot paths and
  accesses after ownership transfer. A submission may finish on another thread
  before the submitting function returns. Recheck the final code after fixes.

## Module boundaries

- `libx/x/<module>/` owns the C API, data structures, backends and C++ tests.
  `xbase` provides the event loop, timers, scheduler, task groups, allocation and OS
  primitives. Networking and HTTP build on that foundation. Link individual targets
  such as `xhttp` or the aggregate `x` target.
- `libxpp/xpp/` provides the `xpp` interface target. Reuse the C implementation for
  scheduling, timers, I/O and platform differences. Give each native resource a
  single C++ owner and document who releases it on success, failure and cancellation.
- When `xpp/foo.h` and `xpp/foo/` coexist, keep the header export-only. Put declarations,
  definitions and implementation macros in the member headers. Members include their
  direct dependencies and avoid including their own umbrella. Verify public headers
  in a translation unit where the header under test is the first include.
- Add an umbrella when callers need a common entry point. A focused feature can
  live under an existing module, as in `<xpp/task/work_pool.h>`. Use direct includes
  such as `<xpp/test/runtime.h>` for specialized facilities. Run
  `cmake -P libxpp/check-module-headers.cmake` to check the structure.
- Keep common code usable in C++11. Guard coroutines with `XPP_HAS_COROUTINES`,
  stackful fibers with `XPP_FIBER` and native trace hooks with `X_TRACING`.
  Check both configurations when editing an optional feature.

## Code style

- Follow the local copyright header and use path-derived include guards such as
  `XPP_TASK_WORK_POOL_H`. Use snake_case filenames, `*_test.cpp` for tests,
  `*_bench.cpp` for benchmarks and `*_private.h` for shared C internals.
- Follow `.clang-format` for new code. Use two spaces, a 100-column limit, attached
  braces and right-aligned pointers and references (`T *value`, `const T &value`).
  Group includes by corresponding header, C headers, C++ headers, then external and
  project dependencies. Sort within groups. Include the header defining each symbol.
- In C use the existing prefixes and casing, for example `xEventLoop`,
  `xEventLoopPost`, `xErrno_Ok` and `X_RUN_NOWAIT`. Keep file-local helpers
  `static`. Use `XDEF_HANDLE` or `XDEF_HANDLE_EXPLICIT` for opaque handles. Return
  `xErrno` where the surrounding API does and check the exact error.
- In C++ use PascalCase types, snake_case functions and variables, `m_` for private
  data members, and `kName` for named constants where that convention is used.
  Keep implementation details in the module's `_` namespace. Prefix public macros
  with `XPP_`. The test entry point `<xpp/test.h>` also provides short names.
  Prefer named casts, `nullptr`, RAII and explicit move-only ownership.
- Write comments in English. Explain invariants, ownership transfers, callback
  reentrancy, locking order and non-obvious memory ordering. Public API comments
  should tell callers when work starts, which thread owns it and what dropping it does.
- Format the lines you edit and inspect the diff for unrelated changes. The optional
  `.githooks/pre-commit` hook formats and re-stages files under `libx/` only.
  The CI format job is disabled. `scripts/run-clang-tidy.sh` defaults to C-layer
  test sources and accepts individual paths. It uses `build/compile_commands.json`.

## Choosing C++ types

Use the project's types in public APIs, examples and manual snippets when they
express the required semantics. Keep standard facilities such as `std::move`,
algorithms, type traits and types required by an external signature.

| Use | Owned | Borrowed |
| --- | --- | --- |
| Valid UTF-8 text | `String` | `Str` |
| Native OS strings | `OsString` | `OsStr` |
| Filesystem paths | `PathBuf` | `Path` |
| NUL-terminated C strings | `CString` | `CStr` |
| Contiguous elements | `Vec<T>` | `Span<T>` |

- Preserve native path and argument data until the OS boundary. Use `Bytes` for
  shared immutable bytes. Keep the backing storage alive and stable for each view,
  especially across a suspension, a callback or transfer to a worker.
- Use `Box<T>` for non-null unique ownership, `Own<T>` for nullable ownership,
  `Rc<T>` for local sharing and `Arc<T>` across threads. Reference counting keeps
  data alive. Protect concurrent mutation separately.
- Use `Pair<A, B>` for two values accessed through `.first` and `.second`.
  Use `Tuple<T...>` and `xpp::get<I>` for indexed results such as those from
  `all()`. Prefer a named struct when the fields have domain-specific meanings.
- Use `Option<T>` for absence and `Result<T, E>` for recoverable errors. Prefer
  `XPP_IF_SOME(name, option)` and `XPP_IF_OK(name, result)` when a branch uses
  the contained value. Apply this across C++ versions, including examples and
  manual snippets. Access the value through `*name` or `name->member`.
- Keep a named `Result` when the failure path needs `unwrap_err()`. The macros
  borrow from lvalues and keep temporary values alive through the branch.
  Use a direct status check when there is no value to bind, as with `Result<void, E>`.
- Inspect errors before unwrapping. Reserve `XPP_ASSERT` for invariants that must
  hold in release builds and `XPP_DEBUG_ASSERT` for debug diagnostics.
- Keep xpp usable with `-fno-exceptions`. Return domain errors in `Result` and
  propagate runtime failures through the poll context. Call `.into_result()`
  at the boundary that can handle cancellation or submission failure. Reserve
  the fatal handler for violated contracts and unchecked failures. Guard code
  that needs C++ exception handling with `XPP_HAS_EXCEPTIONS`.

## Async work and teardown

- Use synchronous `.await()` at a blocking entry point or inside an xpp fiber.
  Inside tasks return a promise or a `.then()` chain, or use C++20 `co_await`.
  Use `xpp::work(fn)` for shared blocking work and `WorkPool` when a workload
  needs its own worker and queue limits.
- Allow for migration between polls on a multithreaded runtime. Pin thread-bound
  work with `spawn_local` or an `Executor`. Use the group's spawn methods inside
  `task::scope` for children that must finish cleanup before the scope returns.
  Dropping a join handle releases the consumer's interest. Explicitly request
  cancellation or abort when the task itself should stop.
- Keep `sys::Mutex` critical sections short. Release blocking guards before
  suspension, invoking user code, waking another task or destroying a value that
  can reenter the same code. Use `sync::Mutex` for asynchronous locking.
- Treat a C callback as potentially synchronous. Establish ownership before
  registration, account for immediate rejection and settle each operation once.
  Keep C++ exceptions inside C++ boundaries. Verify late callbacks, dropped
  consumers and loop shutdown. A pending poll needs a wakeup or reschedule.

## Build and test

Install dependencies for your platform from `README.md` and the matching job in
`.github/workflows/ci.yml`. Use separate build directories for compiler standards,
TLS backends and sanitizers.

```sh
cmake -S . -B build -G Ninja -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DCMAKE_CXX_STANDARD=20 -DX_TLS_BACKEND=openssl
cmake --build build -j 4
ctest --test-dir build --output-on-failure --no-tests=error
```

For C++ changes build the bindings' tests and the libraries they depend on.

```sh
cmake --build build --target xpp_tests -j 4
ctest --test-dir build -L '^xpp$' --output-on-failure --no-tests=error
```

- Each xpp test source becomes an executable. The target for
  `libxpp/xpp/task/work_pool_test.cpp` is `task_work_pool_test`. Register higher
  standard requirements by relative source path in `libxpp/xpp/CMakeLists.txt`.
  C modules group suites into executables such as `xbase_test`. Use CTest `-R`
  for target names and `--filter` for cases within an executable.
- Examples are explicit targets. Build the example that uses the changed API.

```sh
cmake --build build --target task_work_pool_test xbase_test xpp_runtime -j 4
ctest --test-dir build -R '^(task_work_pool_test|xpp_module_headers)$' --no-tests=error --output-on-failure
./build/libx/x/base/xbase_test --filter='EventLifecycle.*'
```

- Use `test::Runtime` for deterministic timers. Call `run_until_idle()` to reach
  a suspension, `advance(ms)` to dispatch through a deadline, and `elapse(ms)`
  to advance without dispatch. A single `RunMode::NoWait` can leave runnable
  tasks queued. External I/O and threads still use real time. Coordinate them
  with explicit readiness signals. See `issues/task-deadline-test-timing.md`.
- Use `TEST(Suite, Name)` for synchronous tests, `TEST(Suite, Name, async)` for
  Promise chains and coroutines, `workers(n)` for a pool and `paused` for virtual
  deadlines. Use `xpp::test::tasks()` for scoped children. See
  `docs/libxpp/testing.md` for assertion control flow and custom runners.
- Verify compiler flags in the compilation database for C++11 coverage.
- Run ASan for lifetime changes and TSan separately for concurrency changes.
  Both test scripts accept `-B`, `-t`, `-j` and either `--asan` or `--tsan`.
- `XPP_ENABLE_EXCEPTIONS` defaults off. Set it consistently across translation
  units. The `xpp_no_exceptions_test` target exercises the default policy even
  in an exception-enabled build. Run its two CTest cases with
  `ctest --test-dir build -R '^xpp_no_exceptions_' --output-on-failure`.

```sh
zsh scripts/test-mac.sh -B build-asan -t openssl -j 4 --asan
bash scripts/test-linux.sh -B build-tsan -t mbedtls -j 4 --tsan
```

## Build options and CI

- `X_BUILD_TESTS` defaults on. Module switches and `XPP_BUILD_TESTS` inherit its
  value at configuration. `X_TLS_BACKEND` selects `auto`, `openssl`, `mbedtls`
  or `none`. Plaintext builds include native ICE. WebRTC requires DTLS.
  `X_HTTP3` requires `X_QUIC` and TCP TLS.
  `X_TRACING` adds `xtrace`. See the root CMake file for feature dependencies.
- `X_BUILD_STATIC` selects static libraries. `X_BUILD_SHARED` enables explicit
  symbol visibility. Declare public C functions and variables with `XCAPI(T)`,
  cross-file helpers internal to one library with `XCAPI_LOCAL(T)` and header
  inline functions with `XCAPI_INLINE(T)`. Tests and other modules need exported
  symbols. Check shared builds with `scripts/check-exports.sh` and the allowlist
  in `scripts/export-allowlist.txt`. CMake supplies `X_BUILDING_LIB`.
- For migration rules, captures or changes to task entry points, use
  `-DXPP_BUILD_CHECK=ON -DXPP_CHECK_BUILD_TESTS=ON` with Clang development
  libraries. Build the checker and its runtime test, then run
  `ctest --test-dir build -L xpp-check --no-tests=error --output-on-failure`.
  See `tools/xpp-check/README.md` for toolchain setup.
- The code workflow skips documentation-only changes. Changes confined to xpp
  and its checker select the xpp test target and label. C changes, build scripts
  and mixed changes get full coverage. The checker has a separate job.

## Benchmarks and reporting

- For benchmarks use a Release build with Google Benchmark and
  `XPP_BUILD_BENCHMARKS=ON` or `X_BUILD_BENCHMARKS=ON`. Record hardware, compiler
  flags, worker counts, workload, units and repeated measurements. Compare the
  same amount of work. See `docs/libxpp/promise/benchmarks.md`.
- Show benchmark comparisons inline as an interactive chart with selectors for
  scenario, worker count and metric. Include every measured scenario and metric.
  For scheduler comparisons, default to 64 rounds, four workers and throughput
  when available. Omit win counts.
- Give each runtime a column (XPP, Go, Tokio) and each workload variant a row
  (e.g. JoinSet or FIFO with one or four producers). Show measured values and
  horizontal bars on a common scale across the view. Label the unit. For metrics
  with a preferred direction, indicate whether higher or lower is better and
  highlight the best value in each row.
- Below the Go and Tokio values, show XPP's signed percentage difference as
  `100 × (XPP / reference − 1)`. Use the metric's direction to color gains and
  regressions. Skip deltas for context-only metrics and zero or missing references.
- Show the window, batch size and repetitions alongside the results. Label any
  measurements carried over from an earlier revision in the affected view.

## Documentation and investigations

- Keep examples buildable from public includes. Update `docs/SUMMARY.md` when
  adding or moving pages and check links and anchors. Run `mdbook build docs`
  with mdbook-mermaid installed. The Pages workflow also generates both API
  references from `docs/Doxyfile.libx` and `docs/Doxyfile.libxpp`.
- Keep one kebab-case Markdown file per topic directly in `issues/` for
  investigations and `todos/` for deferred work. Record symptoms, cause,
  reproduction and verification for a fix. Update its status when resolved.
  Describe scope and a concrete trigger for deferred work and cross-link
  related records.
