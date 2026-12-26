# enum.h — Tagged Union

## Introduction

`enum.h` provides `Enum<Types...>`, a type-safe tagged union for the specified types. It is the C++11 replacement for `std::variant` (C++17), serving as the storage foundation for `Result<T, E>`.

Construction selects one alternative. If a replacement constructor throws after the previous value was destroyed, `index()` returns the number of alternatives and every `is<T>()` returns false. Assign a new value before accessing the contents. Checked access to an inactive alternative triggers a panic.

## API Reference

### Construction

| Expression | Description |
|---|---|
| `Enum<T...>(val)` | Construct from a value of one of the types. |
| `Enum<T...>(InPlaceIndex<N>, args...)` | In-place construct the N-th alternative. |

### Observers

| Method | Description |
|---|---|
| `is<T>()` | True if holding type T. |
| `is<N>()` | True if holding the N-th alternative. |
| `index()` | Zero-based index of the active type, or `sizeof...(Types)` after a failed replacement. |

### Access (checked — panics on mismatch)

| Method | Returns |
|---|---|
| `get<T>()` | `T&` / `const T&` / `T&&` |
| `get<N>()` | Reference to the N-th type |

### Access (unchecked — debug assert only)

| Method | Returns |
|---|---|
| `get_unchecked<T>()` | `T&` |
| `get_unchecked<N>()` | Reference to the N-th type |

## Usage Examples

Include `<xpp/enum.h>`, `<xpp/panic.h>` and `<xpp/string.h>`.

### Basic usage

```cpp
xpp::Enum<int, float, xpp::String> v(42);
XPP_ASSERT(v.is<int>(), "expected an int");
XPP_ASSERT(v.index() == 0, "int should be the first alternative");

int x = v.get<int>();  // 42
// v.get<float>();     // panics: holding int, not float
```

### Disambiguating duplicate types

```cpp
xpp::Enum<int, int> a(xpp::InPlaceIndex<0>{}, 42);  // first int
xpp::Enum<int, int> b(xpp::InPlaceIndex<1>{}, 99);  // second int

XPP_ASSERT(a.get<0>() == 42, "expected 42 at index 0");
XPP_ASSERT(b.get<1>() == 99, "expected 99 at index 1");
```

### In-place construction

```cpp
xpp::Enum<int, xpp::String> v(
    xpp::InPlaceIndex<1>{}, xpp::String::from_utf8("hello world").unwrap());
XPP_ASSERT(v.get<xpp::String>() == "hello world", "unexpected string value");
```

### Matching alternatives

`xpp::match` calls one typed handler for the active alternative. Supply one unary lambda per distinct type, in any order. The compiler checks the declared argument types and requires identical return types across handlers, including references and `void`. An `int` handler covers only `int`, even when another alternative can convert to it.

```cpp
#include <cstddef>

#include <xpp/enum.h>
#include <xpp/panic.h>
#include <xpp/string.h>

int main() {
  const xpp::Enum<size_t, xpp::String> value(xpp::String::from_utf8("hello").unwrap());
  size_t count = xpp::match(value,
    [](const xpp::String &text) { return text.len(); },
    [](size_t n) { return n; });
  XPP_ASSERT(count == 5, "expected a five-byte string");
}
```

Matching an lvalue forwards a reference to the stored value. Use `std::move(value)` to let a handler take ownership of a move-only alternative. Both forms preserve constness. Repeated types share one handler, which receives the value at the active index. Matching a valueless `Enum` triggers a panic.

For a complete dispatch example, see [CLI subcommands](cli.md#subcommands).

### Unchecked access on hot paths

```cpp
if (v.is<int>()) {
    // Caller has verified — skip the redundant check
    process(v.template get_unchecked<int>());
}
```

## Comparison

| | `xpp::Enum<T...>` | `std::variant<T...>` (C++17) | Rust `enum` |
|---|---|---|---|
| Standard | C++11 | C++17 | — |
| Empty state | Possible after a failed replacement | `valueless_by_exception` possible | None |
| Access | `get<T>()` / `get<N>()` | `std::get<T>()` / `std::get<N>()` | Pattern matching |
| Error on wrong type | Panic | `std::bad_variant_access` | Compile-time |
| Visit | `xpp::match` | `std::visit` | `match` |
| Duplicate types | `InPlaceIndex<N>` disambiguation | `std::in_place_index<N>` | Named variants |

## Implementation Notes

### Storage

```cpp
template <class... Types>
class Enum {
    using Storage = typename std::aligned_union<0, Types...>::type;
    Storage m_storage;
    size_t  m_index;
};
```

`std::aligned_union` provides a byte buffer sized and aligned for the largest type in `Types...`. The `m_index` field tracks which alternative is alive.

### Type-to-index mapping

```cpp
template <size_t I, class T, class First, class... Rest>
struct TypeIndex<I, T, First, Rest...> {
    static constexpr size_t k_value =
        std::is_same<T, First>::value ? I : TypeIndex<I + 1, T, Rest...>::k_value;
};
```

Compile-time recursive template: finds the position of `T` in `Types...`. When `T` appears multiple times, `get<T>()` returns the first match.

### Visit by index (internal)

Copy, move, and destroy use a compile-time visitor dispatch (`VisitByIndex`) that maps the runtime `m_index` to a typed operation:

```cpp
template <class Tuple, size_t N>
struct VisitByIndex {
    template <class Fn, class Storage>
    static void run(size_t i, Storage &storage, Fn &&fn) {
        if (i == N - 1) {
            using T = typename std::tuple_element<N - 1, Tuple>::type;
            fn(reinterpret_cast<T*>(&storage));
            return;
        }
        VisitByIndex<Tuple, N - 1>::run(i, storage, fn);
    }
};
```

This is a linear scan (O(N)) that beats `std::visit` for small N (2–4 types, which covers all current use cases: `Result<T, E>` and `Result<void, E>`). For larger variants, a jump table would be faster, but libxpp doesn't need one.

### Exception safety

With [xpp exceptions enabled](promise/error.md#choose-an-exception-mode), copy assignment constructs the replacement before releasing the current value.

```cpp
Enum& operator=(const Enum &o) {
    if (this != &o) {
        Enum tmp(o);
        *this = std::move(tmp);
    }
    return *this;
}
```

If copying fails, the original alternative survives. If moving from the temporary throws, the destination becomes valueless. Move construction and assignment are `noexcept` when every alternative is nothrow move-constructible.
