# vec.h — Contiguous Growable Array

## Introduction

`vec.h` provides `Vec<T, Alloc>`, a heap-allocated contiguous growable array. It replaces `std::vector<T>` in all xpp-owned code paths and closely mirrors **Rust's `std::vec::Vec`** in both API design and ownership semantics.

Key differences from `std::vector`:

- **Dual API for every growth path.** `push()` / `reserve()` / `resize()` assert on OOM; `try_push()` / `try_reserve()` / `try_resize()` return `Result<void, AllocError>` for explicit error handling.
- **`first()` / `last()` return `Option<T&>`.** No undefined behavior on empty containers — `None` is a first-class answer.
- **`pop()` returns `Option<T>`.** Moving the last element out, not just destroying it. The value is consumed, not lost.
- **Allocator-aware.** Accepts an optional `Alloc` template parameter using xpp's allocator protocol (`allocate` / `deallocate`). `Alloc` must be nothrow move-constructible and nothrow move-assignable, which `Vec` enforces with `static_assert`. EBO via `CompressedPair` means `sizeof(Vec<T, GlobalAllocator>)` = 24 bytes (3 words).

## Design Philosophy

1. **Explicit allocator failure paths.** `push`, `reserve`, `resize`, `shrink_to_fit` and `append` assert on allocation failure in every build. Their `try_*` forms return `Result<void, AllocError>`. Element constructors can still throw. See [Growth and relocation](#growth-and-relocation).

2. **Option for nullable access.** `get(i)`, `first()`, `last()`, and `pop()` all return `Option`. The type system encodes the possibility of "nothing there" without runtime assertions or undefined behavior. `operator[]` remains unchecked (debug-assert only) for hot-loop performance, use `get()` when index validity is uncertain.

3. **Growth on push.** A push into a zero-capacity vector allocates four slots. Subsequent pushes into a full buffer double its capacity up to the element limit. `reserve(n)` requests space for `len() + n` elements. `reallocate()` constructs the live elements in the new block before releasing the original buffer.

4. **Move semantics with cleanup.** Move constructor and move assignment steal the buffer and leave the source in a valid empty state (`ptr = nullptr, len = 0, cap = 0`). The moved-from Vec is safely destructible and reusable.

5. **C++11 compatible, header-only.** No `requires`, `consteval`, or `if constexpr`. Template parameter defaults and `CompressedPair` enable zero-overhead allocator storage without C++17 features.

## Architecture

```mermaid
classDiagram
    class Vec {
        -CompressedPair~RawStorage, Alloc~ m_data
        +Vec()
        +Vec(size_t capacity, Alloc alloc)
        +Vec(const Vec&)
        +Vec(Vec&&)
        +~Vec()
        +push(T) void
        +try_push(T) Result
        +push_unchecked(T) void
        +pop() Option~T~
        +clear() void
        +truncate(size_t) void
        +get(size_t) Option~T&~
        +first() Option~T&~
        +last() Option~T&~
        +operator[]() T&
        +reserve(size_t) void
        +try_reserve(size_t) Result
        +shrink_to_fit() void
        +try_shrink_to_fit() Result
        +resize(size_t, T) void
        +try_resize(size_t, T) Result
        +append(Vec&) void
        +try_append(Vec&) Result
        +split_off(size_t) Vec
        +swap_remove(size_t) T
        +retain(Pred) void
        +begin() T*
        +end() T*
        +as_span() Span~T~
        +data() T*
        +len() size_t
        +capacity() size_t
        +empty() bool
    }
    class RawStorage {
        +T* ptr
        +size_t len
        +size_t cap
    }
    class CompressedPair {
        +first() RawStorage&
        +second() Alloc&
    }
    class Alloc {
        &lt;&lt;template param&gt;&gt;
        +allocate(Layout) Result~Span, AllocError~
        +deallocate(void*, Layout) void
    }
    Vec *-- CompressedPair
    CompressedPair *-- RawStorage
    CompressedPair *-- Alloc
```

**The buffer at a glance:**

```
┌──────────────────────┬──────────────────────────────┐
│     initialized      │       uninitialized          │
│     [0 .. len)       │     [len .. capacity)        │
├──────────────────────┼──────────────────────────────┤
│ T, T, T, T, T        │ ????????????????????????????  │
└──────────────────────┴──────────────────────────────┘
        ptr                                              ptr + capacity
```

Elements in `[0, len)` are live objects with properly constructed `T` values. Elements in `[len, capacity)` are raw uninitialized memory — no constructors have run, no destructors will run. `push()` placement-news into the gap; `pop()` destructs the last element and decrements `len`.

## API Reference

### Construction

| Expression | Result |
|---|---|
| `Vec<T> v;` | Empty, capacity 0, GlobalAllocator |
| `Vec<T> v(alloc);` | Empty, custom allocator |
| `Vec<T> v(capacity);` | Pre-allocated with GlobalAllocator |
| `Vec<T> v(capacity, alloc);` | Pre-allocated with custom allocator |
| `Vec<T> v(other);` | Copy — deep clones all elements |
| `Vec<T> v(std::move(other));` | Move — steals buffer, source becomes empty |

### Capacity

| Method | Returns | Notes |
|---|---|---|
| `len()` | `size_t` | Number of live elements |
| `capacity()` | `size_t` | Allocated slots (>= len) |
| `empty()` | `bool` | `len() == 0` |
| `reserve(n)` | `void` | Asserts on OOM |
| `try_reserve(n)` | `Result<void, AllocError>` | Allocates space for `len() + n` elements |
| `shrink_to_fit()` | `void` | Asserts on OOM |
| `try_shrink_to_fit()` | `Result<void, AllocError>` | Releases excess capacity |

### Element Access

| Method | Returns | On Out-of-Bounds / Empty |
|---|---|---|
| `operator[](i)` | `T&` | Debug assert; UB in release |
| `get(i)` | `Option<T&>` | Returns `None` |
| `first()` | `Option<T&>` | Returns `None` if empty |
| `last()` | `Option<T&>` | Returns `None` if empty |
| `data()` | `T*` | `nullptr` if empty |
| `as_span()` | `Span<T>` | Zero-length span if empty |

### Mutation

| Method | Returns | Notes |
|---|---|---|
| `push(v)` | `void` | Copy, asserts on OOM |
| `push(T&& v)` | `void` | Move, asserts on OOM |
| `try_push(v)` | `Result<void, AllocError>` | Copy, explicit error |
| `try_push(T&& v)` | `Result<void, AllocError>` | Move, explicit error |
| `push_unchecked(T&& v)` | `void` | Debug-asserts `len < cap`; no grow |
| `pop()` | `Option<T>` | Returns `None` if empty; destructs element |
| `clear()` | `void` | Destructs all elements, `len = 0`, preserves capacity |
| `truncate(n)` | `void` | Destructs elements `[n, len)`, `len = n` |

### Bulk Operations

| Method | Returns | Notes |
|---|---|---|
| `resize(n, fill)` | `void` | Asserts on OOM |
| `try_resize(n, fill)` | `Result<void, AllocError>` | Grow: construct fill; shrink: truncate |
| `extend_from_slice(slice)` | `void` | Copy all elements from a borrowed `Span<const T>` and assert on OOM |
| `try_extend_from_slice(slice)` | `Result<void, AllocError>` | Copy from a borrowed `Span<const T>` and return `Err(AllocError{})` on OOM |
| `append(other)` | `void` | Moves all elements from `other`, leaves it empty |
| `try_append(other)` | `Result<void, AllocError>` | Explicit error variant |
| `split_off(at)` | `Vec` | Moves `[at, len)` into a new Vec, truncates `this` |
| `swap_remove(i)` | `T` | Replaces `[i]` with last element, returns old `[i]`; O(1) |
| `retain(pred)` | `void` | Keeps elements where `pred(x)` is true; preserves order |

Both slice extensions copy elements from a `Span<const T>`. They accept a full span or a subspan of live elements from the destination vector itself, even when the call must grow the vector. If the call grows the vector, the old span becomes invalid afterward. Other source spans must stay valid and unchanged during the call. `try_extend_from_slice()` returns `Err(AllocError{})` without changing the vector when the requested length would overflow or allocation fails. `extend_from_slice()` asserts on the same failure.

### Iteration

| Method | Returns |
|---|---|
| `begin()` | `T*` |
| `end()` | `T*` (one past last element) |
| `begin() const` | `const T*` |
| `end() const` | `const T*` |

Iterators are raw pointers — compatible with C++11 range-for and STL algorithms.

### Allocator Access

| Method | Returns |
|---|---|
| `allocator()` | `Alloc&` |
| `allocator() const` | `const Alloc&` |

## Usage Examples

Include `<xpp/vec.h>` for `Vec` and `<xpp/panic.h>` for `XPP_ASSERT`.

### Basic push / pop

```cpp
xpp::Vec<int> v;
v.push(42);
v.push(7);
v.push(99);

// Access
int a = v[0];                    // 42
auto first = v.first();          // Option<int&>: Some(42)
auto last  = v.last();           // Option<int&>: Some(99)
auto oob   = v.get(100);         // Option<int&>: None

// Pop
auto x = v.pop();                // Option<int>: Some(99)
// v is now {42, 7}
```

### Empty container safety

```cpp
xpp::Vec<int> empty;
XPP_ASSERT(empty.pop().is_none(), "an empty vector has nothing to pop");
XPP_ASSERT(empty.first().is_none(), "an empty vector has no first element");
XPP_ASSERT(empty.last().is_none(), "an empty vector has no last element");
XPP_ASSERT(empty.get(0).is_none(), "index 0 should be out of bounds");
```

### Explicit error handling

```cpp
xpp::Result<void, xpp::AllocError> append_pair(xpp::Vec<int> &v) {
    auto space = v.try_reserve(2);
    if (space.is_err()) return space;
    v.push_unchecked(10);
    v.push_unchecked(20);
    return xpp::ok;
}
```

`Vec` owns its objects through placement-new. Types used with `Vec` therefore need
to be move-constructible for growth, `split_off`, and `append`; relocating a
copyable type can use its copy constructor when that is safer than its move
constructor. `Alloc` must be nothrow move-constructible and nothrow
move-assignable. When `allocate()` fails, `try_push` / `try_reserve` /
`try_resize` return `Err(AllocError{})` without moving, destroying, or
deallocating any existing element.

### Reserve + unchecked push (hot path)

```cpp
xpp::Vec<int> v;
v.reserve(1000);  // one allocation
for (int i = 0; i < 1000; i++) {
    v.push_unchecked(std::move(i));  // no capacity check, no grow
}
```

`push_unchecked` takes `T&&`; pass a temporary or `std::move` a local value.

### split_off

```cpp
xpp::Vec<int> v;
v.push(1); v.push(2); v.push(3); v.push(4);

auto tail = v.split_off(2);
// v    == {1, 2}
// tail == {3, 4}
```

### swap_remove (fast unordered removal)

```cpp
xpp::Vec<char> v;
v.push('a'); v.push('b'); v.push('c');

auto removed = v.swap_remove(0);  // removes 'a', swaps 'c' to position 0
// v == {'c', 'b'}
```

### retain (in-place filter)

```cpp
xpp::Vec<int> v;
v.push(1); v.push(2); v.push(3); v.push(4);

v.retain([](int x) { return x % 2 == 0; });
// v == {2, 4}
```

### Range-for iteration

```cpp
xpp::Vec<int> v;
v.push(1); v.push(2); v.push(3);

for (auto& x : v) {
    x *= 2;
}
// v == {2, 4, 6}

// Const iteration:
const auto& cv = v;
for (const auto& x : cv) {
    printf("%d\n", x);
}
```

### Copy and move

```cpp
xpp::Vec<int> a;
a.push(1); a.push(2);

xpp::Vec<int> b(a);              // deep copy
xpp::Vec<int> c(std::move(a));   // move: a is now empty, c owns the buffer

a = b;                            // copy assignment
a = std::move(b);                 // move assignment
```

### Custom allocator

```cpp
struct Counts {
    size_t allocs = 0;
    size_t frees  = 0;
};

struct CountingAlloc {
    Counts *counts;

    xpp::Result<xpp::Span<uint8_t>, xpp::AllocError>
    allocate(xpp::Layout layout) const {
        auto block = xpp::GlobalAllocator{}.allocate(layout);
        if (block.is_ok()) ++counts->allocs;
        return block;
    }

    void deallocate(void* ptr, xpp::Layout layout) const noexcept {
        ++counts->frees;
        xpp::GlobalAllocator{}.deallocate(ptr, layout);
    }
};

Counts counts;
CountingAlloc ca{&counts};
{
    xpp::Vec<int, CountingAlloc> v(ca);
    v.push(1);
    v.push(2);
    XPP_ASSERT(counts.allocs == 1, "both pushes should share one allocation");
}
XPP_ASSERT(counts.frees == counts.allocs, "allocation and free counts should match");
```

## Comparison

| | `xpp::Vec<T, Alloc>` | `std::vector<T, Alloc>` | Rust `Vec<T>` |
|---|---|---|---|
| `push()` on OOM | `XPP_ASSERT` | Throws `std::bad_alloc` | Aborts |
| Explicit OOM | `try_push()` → `Result` | Catch `std::bad_alloc` | `try_reserve()` + `push` |
| `pop()` | `Option<T>` (move out) | `void` (destructs, value lost) | `Option<T>` (move out) |
| `get(i)` | `Option<T&>` | — | `get(i)` → `Option<&T>` |
| `first()` / `last()` | `Option<T&>` | `front()` / `back()` → `T&` (UB if empty) | `first()` / `last()` → `Option<&T>` |
| Allocator storage | EBO (`CompressedPair`) | EBO (implementation-defined) | Global only |
| Growth on push | Start with 4, then double | Implementation-dependent | Implementation-dependent |
| `swap_remove` | Yes (O(1) unordered) | No | Yes |
| `split_off` | Yes | No | Yes |
| `retain` | Yes | `erase(remove_if(...), ...)` | Yes |
| Iterator type | Raw `T*` | Wrapper class | Raw pointer or slice iter |
| C++ standard | C++11 | C++98 | — |

## Implementation Notes

### Storage: CompressedPair

```cpp
template <class T, class Alloc>
class Vec {
    struct RawStorage {
        T*     ptr;   // heap buffer
        size_t len;   // initialized elements
        size_t cap;   // allocated slots
    };
    xpp::_::CompressedPair<RawStorage, Alloc> m_data;
};
```

`CompressedPair` uses empty base optimization. With `GlobalAllocator`, `m_data` occupies three words (24 bytes on typical 64-bit platforms). Stateful allocators can add storage and alignment padding.

### Accessor methods for CompressedPair fields

Rather than storing `m_len` and `m_cap` as reference members (which would bloat `sizeof(Vec)`), the implementation uses private accessor methods that return references into `m_data.first()`:

```cpp
size_t& len_() { return m_data.first().len; }
size_t& cap_() { return m_data.first().cap; }
```

These are inlined by the compiler — zero runtime cost, clean `sizeof`.

### Growth and relocation

Growth and nonempty `try_shrink_to_fit()` share `reallocate()`. Shrinking an empty vector releases its buffer directly.

1. Check the element count and byte size for overflow, then allocate the new buffer.
2. Copy trivial elements with `memcpy`. For other types, construct each destination element with `std::move_if_noexcept`. This selects a copy when moving could throw and copying is available.
3. Once all elements are constructed, destroy the old elements and release the old buffer.

Use nonthrowing element operations with `-fno-exceptions`. When the compiler supports exceptions and relocation throws, `Vec` destroys the constructed destination elements and releases the new buffer. The original buffer, length and capacity survive. Copying preserves the original values. If a move-only element throws during a move, some original values may be moved from. If construction of a new element throws after relocation, the new capacity and any elements already appended by `resize` can remain.

`v.push(v[0])` and `v.resize(n, v[0])` remember the source index across growth. `v.push(std::move(v[0]))` moves from the relocated element. Reallocation invalidates previously borrowed references and iterators.

The free helpers `default_grow()` and `default_shrink()` remain available for
raw byte buffers, but `Vec` does not call them because they use `memcpy` and
cannot preserve non-trivial element lifetimes. `Vec` uses the allocator's
`allocate()` and `deallocate()` methods directly.

### Placement-new construction and explicit destruction

`push_value` uses placement-new and increments the length after successful construction.

```cpp
::new (ptr() + len()) T(std::forward<U>(*source));
++len_();
```

`destroy_range` calls the destructor once for each live element in the range.

```cpp
for (size_t i = begin; i < end; ++i) {
    ptr()[i].~T();
}
```

`dealloc_buffer()` calls `allocator.deallocate()` on the raw memory — it does NOT call destructors. The caller must have already destroyed all live elements.

### No const T

A `static_assert(!std::is_const<T>::value, ...)` prevents `Vec<const int>` — a vector of immutable elements is semantically nonsensical (you can't move out of const, can't grow by copying const, etc.).

### Omitted methods

- **`into_raw_parts()` / `from_raw_parts()`** — `data()` + `len()` + `capacity()` already expose the same information. The consuming/reconstruction semantics add no capability in C++ (no FFI boundary to cross).
- **`first_mut()` / `last_mut()`** — C++ distinguishes mutable vs const access via `const`-qualification on the member function, not via separate method names.
- **`get_many_mut([i, j])`** — Requires compile-time proof that the two indices are distinct. C++ cannot express this safely without runtime checks.
