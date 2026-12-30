# xpp-check

This experimental Clang LibTooling tool checks task submissions that may move
between worker threads, and the predicates of `xpp::sync::Mutex<T>::condvar`.
It runs before the checked target compiles and rejects what it cannot verify.
`Runtime` tasks can move between workers. Targets opt in to the check.

## Use

The checker finds these calls by name:

| Call | Checked |
| --- | --- |
| `xpp::Runtime::spawn`, `xpp::Runtime::spawn_blocking`, `xpp::Runtime::block_on`, `xpp::Executor::spawn` | factory and every submitted argument |
| `xpp::test::Node::spawn`, `xpp::test::Node::spawn_shared` | same rules as the underlying executor and runtime |
| `xpp::spawn`, `xpp::task::spawn`, `xpp::task::spawn_blocking`, `xpp::spawn_blocking`, `xpp::task::Scope::spawn`, `xpp::task::Scope::spawn_blocking`, `xpp::task::Scope::spawn_service` | same, including calls outside a checked task |
| `xpp::task::JoinSet::spawn`, `xpp::task::JoinSet::spawn_on(executor or runtime, fn, ...)` | factory and every submitted argument |
| `spawn_local` on the current loop, a scope or a join set, and `Scope::spawn_local_service`, inside a checked task | child factory, arguments and result |
| `xpp::http::dispatch(handler, Dispatch mode = Dispatch::Adaptive)` | handler factory, captures, body and its single owned `xpp::http::Request` parameter |
| `xpp::sync::Mutex<T>::condvar(predicate)` | predicate captures and body |

`spawn` and `Scope::spawn_service` may run on any event-loop worker.
`spawn_blocking` moves its synchronous call to a dedicated blocking thread.
All three follow the same rules for function addresses and nested submissions.
The checker applies the same entry rules to both runtime modes
because the worker count is a runtime choice. Standalone `spawn_local` and
`Scope::spawn_local_service` calls stay outside the migration check. Within a
checked factory the parent may move or exit while a local child runs, so the
checker follows that child recursively.

An HTTP dispatch takes a handler written at the call (or a named non-member
function) and an optional `xpp::http::Dispatch` mode, and returns a
`Router::HandlerFn`. The handler must accept one owned `xpp::http::Request` by
value. Its captures, return value and body follow the task rules. `Request`,
`Response`, `xpp::http::Result<Response>` and `Response::ok` with an empty,
`const char *` or `xpp::String` body are trusted only inside this entry.
General task submissions still reject those HTTP types and their internals.

Use `join()`, `detach()`, `is_finished()`, `cancel()` or `abort()` on a handle produced by a checked child submission or on a local initialized directly from it. C++20 also accepts `co_await handle`. A thread-bound payload such as `Option<Rc<int>>` prevents transferring its handle or set into a checked task.

Other entries can be marked with
`XPP_CHECK_MIGRATABLE_ENTRY` from
[annotations.h](include/xpp_check/annotations.h) or named with `ENTRIES`
(`--entry`). An annotation adds checks and never grants trust.

```cmake
set(XPP_BUILD_CHECK ON)
add_subdirectory(xpp)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE xpp)
target_include_directories(app PRIVATE xpp/libx xpp/tools/xpp-check/include)
xpp_check_target(app)
```

The check runs on every build, before `app` compiles, with `app`'s own entries
in `compile_commands.json`. It also checks sources that reach `app` through
`INTERFACE_SOURCES`. It fails the build on a violation, on a source without a
compile command, and when neither a submission nor a predicate is found. Use
`ALLOW_NO_ENTRIES` for a target that may have none.

Use Ninja or Unix Makefiles with CMake 3.20 or newer. Building the tool
requires C++17, the Clang development libraries and the header-only XPP Core.
Standalone builds use the adjacent `libxpp/` headers. The checked program can
use C++11. Set `CMAKE_PREFIX_PATH` to the LLVM installation. To use a
prebuilt checker, set `XPP_CHECK_EXECUTABLE` and include
[XppCheck.cmake](cmake/XppCheck.cmake).

For the [XPP SDK](../../docs/packages.md#development-tools), call
`find_package(x CONFIG REQUIRED COMPONENTS runtime)` first. The installed CMake helper
selects the trusted header directory from `xpp::core`. When invoking the packaged
executable directly, pass `--xpp-include=/path/to/sdk/include`.

## Test

```bash
cmake -S tools/xpp-check -B build-check -G Ninja -DCMAKE_PREFIX_PATH="$LLVM_PREFIX"
cmake --build build-check
ctest --test-dir build-check --output-on-failure
```

Each file in `tests/cases` is one checked target. `_11` and `_20` select the
standard. Use `// expect: pass` for a positive case and `// expect-error: text`
or `// expect-note: text` immediately before the line that should receive the
diagnostic. `// expect: text` matches output anywhere, including another file.
Negative targets must fail before producing an object.

The project build also checks [runtime_test.cpp](tests/runtime_test.cpp) before
compiling it. These C++20 tests run the same [tasks](tests/owned_tasks.h) as
the compile cases, including TCP handoff and a UDP receive that suspends
before the owner processes the registration update.

```bash
cmake -S . -B build -G Ninja -DCMAKE_CXX_STANDARD=20 -DCMAKE_PREFIX_PATH="$LLVM_PREFIX" \
  -DXPP_BUILD_CHECK=ON -DXPP_CHECK_BUILD_TESTS=ON
cmake --build build --target xpp_check_runtime_test
ctest --test-dir build -L xpp-check --output-on-failure
```

## What is checked

### Tasks

- **Entry arguments.** The task is a lambda or a named non-member function
  written at the call. Each submitted argument must match a by-value parameter,
  apart from built-in arithmetic conversions.
  The runtime stores the decayed arguments and moves them into the call on the
  worker. The checker also verifies that the callable keeps its type through
  submission. An implicit wrapper could substitute a different call operator.
  The same rules apply to `then` callbacks. Default arguments and converting
  constructors that would run on the worker are rejected.
- **Values.** Captures, arguments, results, coroutine parameters and locals in
  scope at `co_await` may be arithmetic or enum types, and user classes made of
  accepted types. The accepted library types are:

  | Type | Condition |
  | --- | --- |
  | `xpp::String`, `xpp::Vec<T>` | owned values; existing member rule applies and `Vec` checks `GlobalAllocator` and elements |
  | `xpp::CString`, `xpp::OsString`, `xpp::PathBuf` | owned values; default/copy/move construction and `len`/`empty` only |
  | `std::basic_string`, `std::vector` | standard traits and allocator |
  | `std::atomic<T>` | arithmetic `T` |
  | `xpp::Arc<std::atomic<T>>` | arithmetic `T`, `GlobalAllocator` |
  | `xpp::net::TcpStream`, `UdpSocket` | one `net::_::OwnedSocket` member, transferred by value |
  | `xpp::io::Result<void>`, `xpp::io::Result<size_t>` | result of readiness or byte transfer |
  | `xpp::Option<T>`, `xpp::task::Local<T>`, `xpp::task::JoinSet<T>` | checked contents |
  | `xpp::task::Scope` | group membership checked on each operation |
  | `xpp::Void` | empty result |

  The existing allowlist for genuine `xpp::String` and `xpp::Vec<T>` methods is
  unchanged: by name it accepts `len`, `size`, `empty`, `capacity`, `char_len`
  and `operator[]`. The added `xpp::CString`, `xpp::OsString` and
  `xpp::PathBuf` accept only `len` and `empty`, plus default/copy/move
  construction. References, pointers, borrowed `Str`, `CStr`, `OsStr`, `Path`,
  `Rc`, `Weak`, other `Arc`, lock guards, erased promises, custom allocators and
  deleters are rejected. Other constructors and all borrowed-view or converting
  members (`as_str`, `as_c_str`, `as_os_str`, `as_path`, `as_bytes`, `as_native`,
  `c_str`, `to_*`) are rejected. Exception objects
  can reach the consumer of `join()`, so their fields and special members
  must pass the same checks. A bare rethrow has no verifiable object type.
- **Calls** to user functions need a definition visible in the same translation
  unit. The checker follows direct calls, constructors, special members and
  `then` callbacks. It rejects indirect and virtual calls, `new`, `delete`,
  inline assembly, `cleanup` attributes, inherited constructors, variable
  length arrays, raw pointer dereferences, casts that hide addresses and
  unchecked local aliases.
- **Library calls** are limited to `std::move`, `std::forward`, `xpp::after`,
  `xpp::resolve`, `Promise::then`, `sys::Mutex::lock`/`try_lock`, guard access,
  `*` and `->` on an accepted `Arc`, arithmetic atomics, selected string and
  vector operations, the child operations above and the socket operations
  below. The task checkpoints `yield_now`, `consume_budget`, `cancelled` and
  `is_cancelled` are recognized.
- **Scopes and task-local values.** The checker follows the factory passed
  to `task::scope`, `task::scope_for` or `Local::with`. A scope factory takes a single `xpp::task::Scope` by value. A checked key can
  be captured by value or declared as a global constant. `Local::get()`
  returns a snapshot. The allowed `Option` operations are `is_some`,
  `is_none`, boolean conversion and `unwrap_or`.
- **Selection.** Use `XPP_SELECT` or write the `xpp::make_pair(input, handler)`
  calls directly in `xpp::select`. The checker follows every input, including
  `xpp::priority` inputs, and checks each handler against the value it will
  receive. A stored pair or an indirect handler fails the check.
- **Coroutines** must return `xpp::Promise<T>`, await a `Promise<T>` or checked child handle with
  the library's `operator co_await` and `PromiseAwaiter<T>`, and take no
  references. Capturing coroutine
  lambdas are accepted at the real runtime, executor, join set and checked
  child entries, in scopes, in HTTP dispatch, in `Local::with` and in `then` and `select` handlers.
  Their chain node keeps the checked closure alive until the child frame
  is destroyed. A custom entry annotation alone
  gives no such lifetime guarantee. A local promise initialized by a checked
  call returning by value can be consumed by `co_await std::move(p)`. It still
  counts as live at other suspension points in its scope.
- **Globals and static locals** are limited to `const` arithmetic or enum
  values, library constants, constant task-local keys, `xpp::sys::Mutex<T>` with checked contents,
  `std::mutex` and arithmetic `std::atomic`. `thread_local` access is rejected.

### Socket operations

The registration's owner loop processes final close and deregistration.
An owned TCP or UDP handle can move to the worker and back through a result.
The checker accepts `is_open()`, `close()`, `readable()` and `writable()` on
the owned value. For TCP `read`/`write` and UDP `recv`/`send`, the call must be
the immediate operand of `co_await`. The buffer must be a byte or a fixed-size
character array in that coroutine frame and the length must be a constant
within its capacity. Output to the socket requires initialized storage.
The awaiter then releases the request before the frame drops the buffer,
including on cancellation. The supported result observers are `is_ok`,
`is_err`, boolean conversion and `unwrap`.

Raw `fd()`, borrowed buffers passed through helpers or saved requests, other
socket methods and the loop-bound `io::AsyncFd` are rejected. The runtime
`own` flag on `AsyncFd` leaves the registration tied to its creating loop.

### Condvar predicates

The library checks the signature: `bool` or `Wake`, `const T &`, `const` and
`noexcept`. The checker requires a lambda written at the call and checks:

- Captures are copies of numbers, enums and trivially copyable structs made of
  them, without `mutable` fields.
- The body writes only its own locals. It does not dereference a pointer, read
  a reference or `mutable` member, or read a global other than a constant.
- Every user function it calls is visible, `noexcept` and checked the same way.
- The only library calls are `len`, `size`, `empty` and `capacity` on
  `xpp::Vec`, `size` and `empty` on `std::vector`, `size`, `length` and `empty`
  on `std::string`, and `is_some` and `is_none` on `xpp::Option`, where the
  member is `const` and `noexcept`.

## Trust

Names select what gets checked. A library type or function is trusted only if
it is declared under the repository's `libxpp/` (`--xpp-include`) or in a
toolchain header. A look-alike or a user specialization is rejected. A project
that compiles against another copy of the xpp headers fails the check. The
checker assumes that macros and compiler flags do not rewrite those headers.

## Limits

- A successful check covers the rules above. It is not a borrow or alias
  analysis, and it does not prove the program free of data races.
- Only the calls in the table above are submissions. `std::thread`,
  `xpp::work`, `xEventLoopPost` and `xRunnable` are not checked.
- There is no cross-file analysis. A helper defined in another translation unit
  is rejected.
- Lifetimes follow lexical scope. A moved-from local, or a trivially
  destructible one that is no longer used, still counts until its scope ends.
  Iterators, range-`for` over containers and many standard library calls are
  therefore rejected.
- Only the target's sources are parsed. Submissions in a header are seen through
  the sources that include it. An uninstantiated template is not checked. Linked
  libraries and object libraries need their own `xpp_check_target`.
- Parsing uses the checker's LLVM and, on macOS, its libc++ instead of the
  SDK's. It can differ from the real compiler. Flags or precompiled headers
  that this LLVM cannot read fail the check.
- Generated headers must exist before the check runs.
- A project that consumes this repository with `add_subdirectory` must also add
  its `libx/` directory to the target's include path. The `xpp` target does not
  export it, with or without the check.
- Verified with LLVM 18 on macOS (Apple Clang, Ninja and Unix Makefiles)
  and Linux arm64 (GCC 14, Ninja). Use a single-configuration generator.
