# panic.h — Fatal Error Reporting

## Introduction

Use `<xpp/panic.h>` to report contract violations. For recoverable errors, check the API's [`Result`](result.md) or [`Option`](option.md). For asynchronous failures, see [Error handling](promise/error.md).

| Macro | When checked | Use case |
|---|---|---|
| `XPP_PANIC(fmt, ...)` | Always | Unconditional termination |
| `XPP_ASSERT(cond, fmt, ...)` | Always (release too) | Public API contract checks |
| `XPP_DEBUG_ASSERT(cond, fmt, ...)` | Debug only (`XPP_DEBUG=1`) | Internal invariants on hot paths |

## Fatal error handler

With the default handler, `XPP_THROW(error, message)` reports the message and terminates without constructing the exception. With [exception propagation enabled](promise/error.md#choose-an-exception-mode), it throws `error` with its original type. `XPP_PANIC` and a failed `XPP_ASSERT` are fatal in both modes.

`xpp::set_throw_handler(handler)` installs a process-wide handler for all three paths. The function is `noexcept` and returns the previous handler pointer. Pass `nullptr` to restore the default behavior.

The handler has type `void (*)(const char *message, const char *file, int line)`. It can run on any thread and must terminate the process. If it returns, xpp calls `std::abort()`.

## API Reference

### XPP_PANIC

```cpp
XPP_PANIC("invariant X violated");
XPP_PANIC("idx %zu out of range (size=%zu)", idx, size);
```

The default handler prints `panic at <file>:<line>: <message>` and terminates the process.
Standalone Core writes to standard error. The `xpp::runtime` target enables the native
`xLog` callback and backtrace through `XPP_USE_XLOG=1`. Keep this setting consistent across
translation units that share xpp definitions.

### XPP_ASSERT

```cpp
XPP_ASSERT(ptr != nullptr, "null pointer passed to %s", func_name);
XPP_ASSERT(idx < size, "idx=%zu size=%zu", idx, size);
```

Output: `panic at foo.cpp:42: assertion failed: idx < size — idx=7 size=4`

The condition is always evaluated, even in release builds. The stringified condition is automatically included in the panic message.

### XPP_DEBUG_ASSERT

```cpp
XPP_DEBUG_ASSERT(m_has_value, "internal: Option storage uninitialized");
XPP_DEBUG_ASSERT(idx < size, "idx=%zu size=%zu", idx, size);
```

Compiled to `((void)0)` when `XPP_DEBUG=0`. Used for `*Unchecked()` APIs (e.g. `unwrap_unchecked`) and internal invariants.

### XPP_DEBUG

Controlled by `NDEBUG`:

- `NDEBUG` not defined → `XPP_DEBUG = 1` (Debug build)
- `NDEBUG` defined → `XPP_DEBUG = 0` (Release build)

Override with `-DXPP_DEBUG=1` or `-DXPP_DEBUG=0` to decouple from build type.

## Usage Pattern

```cpp
// Public API: always check — caller might misuse
template <class T>
T& Option<T>::unwrap() & {
    XPP_ASSERT(m_has_value, "unwrap() on None Option");
    return *reinterpret_cast<T*>(&m_storage);
}

// Internal hot path: debug check only — caller has verified
template <class T>
T& Option<T>::unwrap_unchecked() & noexcept {
    XPP_DEBUG_ASSERT(m_has_value, "internal: Option must be Some");
    return *reinterpret_cast<T*>(&m_storage);
}
```

## Implementation Notes

`panic.h` defines `do_panic` inline. It formats the user message and, by default, sends it to the libx fatal logger with the source location and optional condition. GCC and Clang check the format string and arguments using `__attribute__((format(printf, 4, 5)))`.

`XPP_ASSERT` uses `XPP_UNLIKELY` to hint the branch predictor that the assertion rarely fires, keeping the hot path in the instruction cache.
