# string.h — UTF-8 String

## Introduction

`string.h` provides `xpp::String`, a heap-allocated UTF-8 string backed by `Vec<uint8_t>`, and `xpp::Str`, a borrowed validated view. It guarantees valid UTF-8 at the type level — `const String&` means "valid Unicode text", while `Vec<uint8_t>` means "opaque bytes". `String` and `Str` allow interior NUL bytes as text. Use [`CString` and `CStr`](path.md) only when a C API requires a terminating NUL.

Key differences from `std::string`:

- **Validated UTF-8.** Construction validates; mutation preserves the invariant. `from_utf8()` returns `Result` on invalid input.
- **Borrowed views.** `as_str()` returns `Str` without copying. `Str::from_utf8()` validates borrowed input.
- **Code point iteration.** `chars()` yields `char32_t`, decoding multi-byte sequences transparently.
- **Dual OOM API.** `push()` asserts on OOM; `try_push_str()` returns `Result<void, AllocError>`.
- **`Option` returns.** `pop()` returns `Option<char32_t>` — no UB on empty strings.
- **`Vec<uint8_t>` storage.** Shares the same allocator protocol as `Vec<T>`, enabling `split_off()`, `retain()`, `shrink_to_fit()`, and `try_reserve()`.

Use `String` for owned UTF-8 text, `Str` for temporary UTF-8 views, and the [native string/path types](path.md) for C boundaries or operating-system names. `String` deliberately allows interior NULs. Do not treat a `String` as a C string.

## Design Philosophy

1. **Valid UTF-8.** Use `from_utf8()` for unvalidated input. `from_utf8_unchecked()` relies on the caller to supply valid UTF-8. `push_str(const char*)` validates its input and asserts on invalid UTF-8. Use `from_utf8_lossy()` when display text can discard invalid bytes. `push(char32_t)` checks the Unicode scalar value before encoding it.

2. **Byte storage, code point interface.** Internally `Vec<uint8_t>`, externally `char32_t`. The type system enforces the boundary — `as_bytes()` gives raw bytes, `chars()` gives decoded code points.

3. **Substring on code point boundaries.** `substr()`, `truncate()`, `split_off()`, `insert()`, and `remove()` assert that offsets land on code point boundaries — never slicing a multi-byte character in half.

4. **No Unicode tables in L0.** Validation, encoding, and decoding use tiny state machines (~50 lines total). Normalization, case folding, and grapheme clusters belong in a future `libxpp-ext/unicode` extension.

5. **C++11, header-only.** No `<string>` dependency — `Vec<uint8_t>` replaces `std::vector<uint8_t>`. No `requires`, `consteval`, or `if constexpr`.

## Architecture

```mermaid
classDiagram
    class String {
        -Vec~uint8_t~ m_bytes
        +from_utf8(Vec~uint8_t~) Result~String, Utf8Error~
        +from_utf8(const char*) Result~String, Utf8Error~
        +from_utf8_unchecked(Vec~uint8_t~) String
        +from_utf8_lossy(Span~const uint8_t~) String
        +as_str() Str
        +as_bytes() Span~const uint8_t~
        +into_bytes() Vec~uint8_t~
        +len() size_t
        +char_len() size_t
        +empty() bool
        +chars() Chars
        +push(char32_t) void
        +push_str(String) void
        +try_push_str(String) Result
        +pop() Option~char32_t~
        +substr(size_t, size_t) String
        +find(String) Option~size_t~
        +contains(String) bool
        +starts_with(String) bool
        +ends_with(String) bool
        +insert(size_t, char32_t) void
        +insert_str(size_t, String) void
        +remove(size_t) char32_t
        +truncate(size_t) void
        +clear() void
        +split_off(size_t) String
        +replace(String, String) String
        +replacen(String, String, size_t) String
        +repeat(size_t) String
        +trim() String
        +retain(Pred) void
        +operator==(String) bool
        +operator<(String) bool
    }
    class Str {
        -Span~const uint8_t~ m_bytes
        +from_utf8(Span~const uint8_t~) Result~Str, size_t~
        +as_bytes() Span~const uint8_t~
        +len() size_t
        +chars() Chars
        +substr(size_t, size_t) Str
        +to_string() String
    }
    class Chars {
        +operator*() char32_t
        +operator++() Chars&
        +count() size_t
        +begin() Chars
        +end() Chars
    }
    class Utf8Error {
        +error_pos() size_t
        +into_bytes() Vec~uint8_t~
    }
    String --> Chars : "chars() creates"
    String --> Utf8Error : "from_utf8() may return"
    String *-- "1" Vec~uint8_t~ : "m_bytes"
```

## API Reference

### Construction

| Expression | Result |
|---|---|
| `String s;` | Empty, zero allocation |
| `String s(capacity);` | Pre-allocated capacity, empty |
| `String::from_utf8(bytes)` | Validates, takes ownership → `Result<String, Utf8Error>` |
| `String::from_utf8("hello")` | C-string, copies + validates |
| `String::from_utf8(data, len)` | Buffer, copies + validates |
| `String::from_utf8_unchecked(bytes)` | No validation — caller guarantees valid UTF-8 |
| `String::from_utf8_lossy(bytes)` | Replace each invalid byte with U+FFFD |
| Copy / Move | Default — deep copy or ownership transfer |

### Views

| Method | Returns | Notes |
|---|---|---|
| `as_bytes()` | `Span<const uint8_t>` | O(1), no copy |
| `as_str()` | `Str` | Borrowed validated view that is deleted on a temporary |
| `into_bytes()` | `Vec<uint8_t>` | Consuming, O(1) move |

### Length / Capacity

| Method | Returns | Notes |
|---|---|---|
| `len()` | `size_t` | Byte count, O(1) |
| `char_len()` | `size_t` | Code point count, O(n) |
| `empty()` | `bool` | `len() == 0` |
| `capacity()` | `size_t` | Allocated byte capacity, O(1) |
| `reserve(n)` | `void` | Assert on OOM |
| `try_reserve(n)` | `Result<void, AllocError>` | Explicit error |
| `shrink_to_fit()` | `void` | Assert on OOM |
| `try_shrink_to_fit()` | `Result<void, AllocError>` | Explicit error |

### Element Access

| Method | Returns | On Out-of-Bounds / Empty |
|---|---|---|
| `pop()` | `Option<char32_t>` | Returns `None` if empty |
| `substr(offset, count)` | `String` | Asserts on CP boundaries |
| `chars()` | `Chars` | Code point iterator |

A `Str` borrows validated bytes from its source and does not own them. Keep the source alive and unchanged while any `Str` or `Chars` view remains in use. `Str::from_utf8` accepts any borrowed buffer without assuming a terminator. `Str::from_utf8(const char *)` measures a NUL-terminated C string with `strlen`. Moving a `String` transfers its buffer without copying. A view of that buffer still points to the same bytes while the receiving owner stays alive. Destroying or reallocating the buffer invalidates the view. `as_str()` is deleted on rvalue temporaries to catch the most common dangling view.

Strict conversion rejects invalid UTF-8 and reports the first failing byte offset in `Utf8Error::error_pos()` or `Str::from_utf8()`'s error. `from_utf8_lossy()` always produces valid UTF-8 by replacing each invalid byte with one U+FFFD. That output is for display and does not recover the original bytes. Converting text with a NUL byte to `CString` fails at the NUL position and never truncates it. See [C boundary rules](path.md#c-boundary-rules).

### Mutation

| Method | Returns | Notes |
|---|---|---|
| `push(cp)` | `void` | Encodes 1–4 bytes, asserts on OOM + invalid CP |
| `push_str(s)` | `void` | Byte append, asserts on OOM |
| `try_push_str(s)` | `Result<void, AllocError>` | Explicit OOM |
| `push_str("hi")` | `void` | C-string convenience |
| `insert(byte_pos, cp)` | `void` | O(n), CP boundary assert |
| `insert_str(byte_pos, s)` | `void` | O(n) |
| `remove(byte_pos)` | `char32_t` | O(n), CP boundary assert |
| `truncate(new_len)` | `void` | CP boundary assert |
| `clear()` | `void` | Preserves capacity |
| `split_off(byte_pos)` | `String` | O(tail length), CP boundary assert |

### Search

| Method | Returns | Notes |
|---|---|---|
| `find(pattern)` | `Option<size_t>` | Byte-level `memmem`, O(n*m) |
| `rfind(pattern)` | `Option<size_t>` | Reverse scan |
| `contains(pattern)` | `bool` | `find(p).is_some()` |
| `starts_with(prefix)` | `bool` | Prefix match |
| `ends_with(suffix)` | `bool` | Suffix match |

### Utility

| Method | Returns | Notes |
|---|---|---|
| `replace(from, to)` | `String` | All occurrences, returns new String |
| `replacen(from, to, n)` | `String` | Capped count |
| `repeat(n)` | `String` | Concatenate n times |
| `trim()` | `String` | Remove ASCII whitespace (0x09–0x0D, 0x20) |
| `trim_start()` | `String` | Leading whitespace only |
| `trim_end()` | `String` | Trailing whitespace only |
| `retain(pred)` | `void` | Keep CPs where pred(cp) is true |

### Comparison

| Method | Notes |
|---|---|
| `operator==` / `!=` | Byte-wise equality |
| `operator<` | Byte-wise lexicographic |
| `operator==(const char*)` | C-string comparison |

## Usage Examples

These snippets use `xpp::String`, `xpp::Str`, `xpp::Vec` and `xpp::Option` from `<xpp/string.h>`. Include `<xpp/panic.h>` for checks, `<utility>` for moves and `<cstdio>` for output.

### Construction and validation

```cpp
// From a C-string — copies and validates
auto r = xpp::String::from_utf8("hello世界");
if (r.is_ok()) {
    const xpp::String &s = r.unwrap();
    XPP_ASSERT(s.len() == 11 && s.char_len() == 7, "expected 11 bytes and 7 code points");
}

// From raw bytes — validates, returns error on failure
xpp::Vec<uint8_t> bytes;
bytes.push(0xff);
auto r2 = xpp::String::from_utf8(std::move(bytes));
XPP_ASSERT(r2.is_err() && r2.unwrap_err().error_pos() == 0, "0xff is invalid at byte 0");

// Unchecked — caller guarantees validity
xpp::Vec<uint8_t> data;
data.push('x');
xpp::String s = xpp::String::from_utf8_unchecked(std::move(data));

// Borrowed UTF-8 view
auto view = xpp::Str::from_utf8(s.as_bytes());
XPP_ASSERT(view && view->len() == 1, "expected a one-byte view");
```

### Code point iteration

```cpp
xpp::String s = xpp::String::from_utf8("a你🎉").unwrap();

for (char32_t cp : s.chars()) {
    std::printf("U+%04X\n", static_cast<unsigned>(cp));
}
// → U+0061, U+4F60, U+1F389

// Manual loop
auto it = s.chars();
auto end = it.end();
while (it != end) {
    char32_t cp = *it;
    (void)cp;
    ++it;
}
```

### Push and pop

```cpp
xpp::String s;
s.push('a');
s.push(0x4F60);  // 你
s.push(0x1F389); // 🎉

auto last = s.pop();  // Option<char32_t>: Some(🎉)
s.push_str(" world");
```

### Substring and split

```cpp
xpp::String s = xpp::String::from_utf8("你好世界").unwrap();

// "你好" = first 6 bytes (你=3, 好=3)
xpp::String first_two = s.substr(0, 6);  // "你好"

// Split at character boundary
xpp::String tail = s.split_off(6);
// s    == "你好"
// tail == "世界"
```

### Search

```cpp
xpp::String s = xpp::String::from_utf8("hello xpp world").unwrap();

auto pos = s.find(xpp::String::from_utf8("xpp").unwrap());
// pos == Some(6)

XPP_ASSERT(s.contains("xpp"), "missing search term");
XPP_ASSERT(s.starts_with("hello"), "unexpected prefix");
XPP_ASSERT(s.ends_with("world"), "unexpected suffix");
```

### Filter with retain

```cpp
xpp::String s = xpp::String::from_utf8("a1b2c3").unwrap();

// Keep only ASCII letters
s.retain([](char32_t cp) { return cp >= 'a' && cp <= 'z'; });
// s == "abc"
```

## Comparison

| | `xpp::String` | `std::string` | Rust `String` |
|---|---|---|---|
| Encoding | Guaranteed UTF-8 | Byte string (any encoding) | Guaranteed UTF-8 |
| Internal storage | `Vec<uint8_t>` (xpp allocator) | SSO + heap (std allocator) | `Vec<u8>` (global allocator) |
| `pop()` | `Option<char32_t>` (value recovered) | `pop_back()` → void (value lost) | `Option<char>` (value recovered) |
| `chars()` | Code point iterator → `char32_t` | N/A (manual decoding) | `Chars` iterator → `char` |
| Validation | `from_utf8()` → `Result` | Never | Type-level guarantee |
| OOM handling | Dual API: assert / `Result` | Throws `std::bad_alloc` | Aborts |
| `split_off()` | Yes (reuses Vec::split_off) | No | Yes |
| `retain()` | Yes (code-point level) | `erase(remove_if(...))` | Yes |
| `trim()` | ASCII-only (`0x09-0x0D`, `0x20`) | N/A | Unicode whitespace |
| C++ standard | C++11 | C++98 | — |

## Implementation Notes

### Validation

Single-pass scan with a ~50 line state machine. Checks:
- Continuation bytes must be `10xxxxxx`
- Overlong encodings (e.g. U+002F encoded as 2 bytes)
- Surrogate halves (U+D800–U+DFFF)
- Beyond U+10FFFF

No lookup tables. No dependencies beyond `<cstdint>`.

### Delegating to Vec

Since internal storage is `Vec<uint8_t>`, capacity methods are one-liner delegations:

```cpp
size_t String::len()       const noexcept { return m_bytes.len(); }
size_t String::capacity()  const noexcept { return m_bytes.capacity(); }
void   String::clear()                   { m_bytes.clear(); }
void   String::reserve(size_t n)         { m_bytes.reserve(n); }
```

`split_off()` delegates to `Vec::split_off()` with a code point boundary check. `try_reserve()` and `try_shrink_to_fit()` delegate directly.

### Chars iterator

`Chars` is a forward input iterator. `begin()` returns a copy of the current position; `end()` returns a sentinel with `m_pos == m_end`. Range-for support via instance `begin()`/`end()` — no static sentinel needed.

### bytes_eq helper

Comparisons use a private `bytes_eq()` loop instead of `memcmp()` to avoid macOS C++11 C library compatibility issues.

### Borrow or copy UTF-8 text

Use `as_str()` to borrow text while its owner is alive. Call `to_string()` on the view to make an independent copy. Both preserve embedded NUL bytes.

```cpp
#include <xpp/panic.h>
#include <xpp/string.h>

int main() {
    auto text = xpp::String::from_utf8("a\0b", 3).unwrap();
    xpp::Str view = text.as_str();
    xpp::String copy = view.to_string();
    XPP_ASSERT(copy == text && copy.len() == 3, "the copy must retain the embedded NUL");
}
```
