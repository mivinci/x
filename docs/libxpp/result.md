# result.h — Value or Error

## Introduction

`result.h` provides `Result<T, E>`, a type that holds exactly one of: a success value `T` or an error `E`. It is the libxpp counterpart of Rust's `Result` and C++23's `std::expected`.

No empty state. A `Result` is always either `Ok` or `Err`. Accessing the wrong variant panics. The tag dispatch `ok(value)` / `err(e)` mirrors Rust's `Ok(x)` / `Err(e)` idiom for ergonomic construction.

A partial specialization `Result<void, E>` handles operations that succeed with no value (only an error can be produced).

## Design Philosophy

1. **Always holds something.** No default constructor, no null state. A `Result` must be initialized with `Ok` or `Err`.

2. **Checked access.** `unwrap()` checks in all builds. `unwrap_unchecked()`, `operator*()` and `operator->()` use debug assertions and require a success value.

3. **Combinators mirror Rust.** `map`, `map_err`, `and_then`, `or_else`, `unwrap_or_else`, `inspect`, `inspect_err`, `transpose` — all with the same semantics and rvalue-qualified consuming overloads.

4. **Void success via specialization.** `Result<void, E>` uses an empty tag for success. Its `and_then` callback takes no arguments.

5. **`Option` <-> `Result` bridge.** `Option::ok_or(e)` → `Result<T, E>`, `Result::ok()` → `Option<T>`, `Result::err()` → `Option<E>`, `Result::transpose()` → `Option<Result<U, E>>` when `T = Option<U>`.

## Architecture

```mermaid
graph TD
    subgraph "User API"
        OK["ok(value) → OkResult&lt;T&gt;"]
        ERR["err(e) → ErrResult&lt;E&gt;"]
        RESULT["Result&lt;T, E&gt;"]
        VOID_R["Result&lt;void, E&gt;"]
    end

    subgraph "Type System"
        ENUM["Enum&lt;T, E&gt;"]
        OPTION["Option&lt;T&gt;"]
        IS_OPT["is_option&lt;T&gt; trait"]
    end

    subgraph "Combinators"
        MAP["map(fn) → Result&lt;U, E&gt;"]
        MAP_ERR["map_err(fn) → Result&lt;T, F&gt;"]
        AND_THEN["and_then(fn) → Result&lt;U, E&gt;"]
        OR_ELSE["or_else(fn) → Result&lt;T, F&gt;"]
        TRANSPOSE["transpose() → Option&lt;Result&lt;U, E&gt;&gt;"]
        INSPECT["inspect / inspect_err"]
        OK_OR["ok() / err() → Option"]
    end

    OK --> RESULT
    ERR --> RESULT
    RESULT --> ENUM
    RESULT --> MAP
    RESULT --> MAP_ERR
    RESULT --> AND_THEN
    RESULT --> OR_ELSE
    RESULT --> TRANSPOSE
    TRANSPOSE --> IS_OPT
    OK_OR --> OPTION
    VOID_R -.->|specialization| RESULT
```

## API Reference

### Tags and Factory Functions

| Expression | Result |
|---|---|
| `Result<T, E>(ok, value)` | Ok with `value` |
| `Result<T, E>(err, error)` | Err with `error` |
| `ok(value)` or `err(e)` | Implicit conversion carrier |
| `Result<void, E>(ok)` | Void success |
| `Result<void, E>(err, error)` | Void error |

### Observers

| Method | Returns | Panics if |
|---|---|---|
| `is_ok()` | `bool` | Never |
| `is_err()` | `bool` | Never |
| `operator bool()` | `bool` (explicit) | Never |

### Unwrap (checked)

| Method | Returns | Panics if |
|---|---|---|
| `unwrap()` | `T&` / `const T&` / `T&&` | `is_err()` |
| `unwrap_err()` | `E&` / `const E&` / `E&&` | `is_ok()` |
| `expect(msg)` | `T&` (with custom message) | `is_err()` |
| `expect_err(msg)` | `E&` (with custom message) | `is_ok()` |

### Unwrap (unchecked — debug assert only)

| Method | Returns |
|---|---|
| `unwrap_unchecked()` | `T&` |
| `unwrap_err_unchecked()` | `E&` |

### Convenience

| Method | Returns | Notes |
|---|---|---|
| `unwrap_or(fallback)` | `const T&` / `T` | Fallback if Err |
| `unwrap_or_else(fn)` | `T` (consuming, rvalue only) | Lazy fallback |
| `operator*()` | `T&` | UB if `is_err()` |
| `operator->()` | `T*` | UB if `is_err()` |

### Combinators

| Method | Signature | Description |
|---|---|---|
| `map(fn)` | `Result<T, E> → Result<U, E>` | Transform Ok value |
| `map_err(fn)` | `Result<T, E> → Result<T, F>` | Transform Err value |
| `and_then(fn)` | `Result<T, E> → Result<U, E>` | Monadic bind: fn(value) → Result |
| `or_else(fn)` | `Result<T, E> → Result<T, F>` | Recover: fn(err) → Result |
| `inspect(fn)` | Chainable side-effect on Ok |
| `inspect_err(fn)` | Chainable side-effect on Err |
| `transpose()` | `Result<Option<U>, E> → Option<Result<U, E>>` | Swap layers |

### Conversion to Option

| Method | Returns | Notes |
|---|---|---|
| `ok()` | `Option<T>` (consuming) | Some(value) if Ok, None if Err |
| `err()` | `Option<E>` (consuming) | Some(error) if Err, None if Ok |

### Result\<void, E\> Members

| Member | Notes |
|---|---|
| `Result<void, E>(ok)` | Success, no value |
| `Result<void, E>(err, e)` | Error |
| `is_ok()` / `is_err()` | Same as `Result<T, E>` |
| `unwrap_err()` | Returns `E&` |
| `map_err(fn)` | Transform error type |
| `and_then(fn)` | fn() → `Result<U, E>` |
| `or_else(fn)` | fn(err) → `Result<void, F>` |
| `inspect_err(fn)` | Chainable Err inspection |

## Usage Examples

The examples use `<cassert>`, `<xpp/result.h>` and `<xpp/string.h>` for assertions and UTF-8 messages.

### Basic Ok / Err

```cpp
xpp::Result<int, xpp::String> r(xpp::ok, 42);
if (r.is_ok()) {
    assert(r.unwrap() == 42);
}

xpp::Result<int, xpp::String> fail(xpp::err, xpp::String::from_utf8("not found").unwrap());
// fail.unwrap();  // panics: "unwrap() on Err Result"
```

### ok() / err() factory functions

```cpp
auto r = xpp::ok(42);   // carrier, converts to Result<T, E>
auto e = xpp::err("nope");

xpp::Result<int, const char*> success = xpp::ok(42);
xpp::Result<int, const char*> failure = xpp::err("nope");
```

### Binding an Ok value

`XPP_IF_OK(name, expr)` evaluates `expr` once and acts like an `if`. Use `*name` or `name->member`
in the `Ok` branch. `Err` takes the optional `else` branch.

```cpp
void append_line(xpp::String &out, const char *input) {
    XPP_IF_OK(line, xpp::String::from_utf8(input)) {
        if (!line->ends_with("\n")) line->push(U'\n');
        out.push_str(*line);
    } else {
        out.push_str("[invalid UTF-8]\n");
    }
}
```

For an rvalue `Result`, the binding takes ownership of the `Ok` value by moving it (copying it
for a const rvalue). Here, pointers and references to `*line` expire at the end of the `if`
statement. For an lvalue, the binding borrows the value and preserves `const`. Save the result
in a local variable if you need `unwrap_err()` in `else`.

Use `XPP_IF_OK` for local control flow. Use `map` to transform a success or `and_then` to chain
another `Result` while propagating errors. Use `unwrap_or` when a fallback suffices.
For `Result<void, E>`, use `is_ok()` directly because success carries no value to bind.

### map + and_then chains

Here `parse_number` returns `xpp::Result<int, xpp::String>`. Giving the callback the same return type converts the `ok` and `err` carriers to a single result type.

```cpp
auto result = parse_number("42")
    .map([](int x) { return x * 2; })          // 42 → 84
    .and_then([](int x) -> xpp::Result<int, xpp::String> {
        if (x >= 84) return xpp::ok(x / 2);   // 84 → 42
        return xpp::err(xpp::String::from_utf8("too small").unwrap());
    });
```

### map_err and or_else

Both configuration loaders return `xpp::Result<Config, xpp::String>`.

```cpp
auto result = load_config()
    .map_err([](const xpp::String &e) {
        auto message = xpp::String::from_utf8("config error: ").unwrap();
        message.push_str(e);
        return message;
    })
    .or_else([](const xpp::String &e) {
        log_error(e);
        return load_default_config();  // fallback
    });
```

### Void result (operation with no value)

```cpp
xpp::Result<void, xErrno> write_result = write_to_file(path, data);
if (write_result.is_ok()) {
    // success — no unwrap() needed
} else {
    xErrno e = write_result.unwrap_err();
}

// Chain: only proceed if write succeeded
write_result
    .and_then([] { return flush_file(); })
    .inspect_err([](xErrno e) { log("write failed: %d", e); });
```

### Transpose: swap Result<Option<T>, E>

```cpp
using Lookup = xpp::Result<xpp::Option<int>, xpp::String>;
Lookup found = xpp::ok(xpp::some(42));
auto transposed = std::move(found).transpose();  // Option<Result<int, xpp::String>>
// transposed == some(Ok(42))

Lookup not_found = xpp::ok(xpp::Option<int>(xpp::none));
auto transposed2 = std::move(not_found).transpose();
// transposed2 == None (no error, just no value)
```

## Comparison

| | `xpp::Result<T, E>` | Rust `Result<T, E>` | C++23 `std::expected<T, E>` |
|---|---|---|---|
| Empty state | None | None | None |
| `unwrap()` panics | Always (release too) | Always | Throws `bad_expected_access` |
| `ok()` / `err()` factory | `ok(v)` / `err(e)` | `Ok(v)` / `Err(e)` | `std::unexpected(e)` |
| `map_err` | Yes | `Result::map_err` | `expected::transform_error` |
| Combinator set | Full (and_then, or_else, etc.) | Full | Partial (and_then, or_else, transform) |
| `transpose()` | Yes | Yes | No |
| Void specialization | Yes (`Result<void, E>`) | Yes (`Result<(), E>`) | Yes (`expected<void, E>`) |
| C++ standard | C++11 | — | C++23 |

## Implementation Notes

### Storage: Enum\<T, E\>

```cpp
template <class T, typename E>
class Result {
    Enum<T, E> m_data;
};
```

`Result` delegates all storage and destruction to `Enum<T, E>`. The Ok variant is index 0, Err is index 1. `is_ok()` is `m_data.index() == 0`.

### Void Specialization

```cpp
template <class E>
class Result<void, E> {
    Enum<OkSentinel, E> m_data;
};
```

`OkSentinel` is an empty tag struct. The `Enum<OkSentinel, E>` stores `OkSentinel` at index 0 and `E` at index 1. `is_ok()` checks `m_data.is<OkSentinel>()` and `is_err()` checks `m_data.is<E>()`.

### Option Bridge: ok_or / ok_or_else

The definitions live in `result.h` (not `option.h`) because they depend on `Result<T, E>` being complete:

```cpp
template <class T> template <class E>
Result<T, E> Option<T>::ok_or(E e) && {
    return m_has_value ? Result<T, E>(ok, std::move(unwrap_unchecked()))
                      : Result<T, E>(err, std::move(e));
}
```

`Option` forward-declares `Result`, and the out-of-line definitions after `Result`'s class body link the two. This avoids a circular header dependency.
