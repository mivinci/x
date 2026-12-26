# own.h — Nullable Owning Smart Pointer

## Introduction

`own.h` provides `Own<T, Allocator>`, a move-only nullable owning smart pointer. It is the libxpp counterpart of `std::unique_ptr<T>`, with a Rust-style API surface and first-class integration with `Box<T>` and `Option<Box<T>>`.

The design bridges two worlds:

- **Rust-like ownership** — `take()` releases ownership (like `Option::take`), `into_nonnull()` converts to `Option<Box<T>>` for combinator usage.
- **C++ RAII** — `reset()`, `release()`, `operator*`, `operator->`, `get()`, `operator bool` all work as expected.

At rest, `Own<T>` is `sizeof(T*)` when using the default `GlobalAllocator` (empty-base optimization eliminates the allocator storage).

## Design Philosophy

1. **Nullable by default.** `Own<T>` can be null — default-constructed, moved-from, or assigned `nullptr`. Use `if (own)` to check. If you need a type-level guarantee of non-null, use `Box<T>` directly.

2. **Box\<T\> as the foundation.** `Own<T>` is implemented as `Option<Box<T, Allocator>>`. The `Box<T>` type is non-null by construction; wrapping it in `Option` adds the null state. This means all `Own<T>` operations ultimately delegate to `Box<T>` for resource management.

3. **Allocator via EBO.** The default `GlobalAllocator` is an empty class. C++ empty-base optimization (EBO) collapses it to zero size, so `sizeof(Own<T>) == sizeof(T*)`. Stateful allocators add their own size.

4. **Covariant construction.** `Own<Derived, Allocator>` implicitly converts to `Own<Base, Allocator>` (if the pointer is convertible). Same `Allocator` required — different `Allocator` types would have different `CompressedPair` layouts.

5. **Void specialization.** `Own<void>` stores a raw pointer without `operator*` or `operator->`. Useful for opaque handles where only `reset()` and `get()` matter. SFINAE removes the dereference operators when `T = void`. The destructor calls `deallocate(ptr, Layout{0,1})` (no `~T()` for void).

## Architecture

```mermaid
classDiagram
    class Own {
        -OptionBox m_inner
        +Own() = default
        +Own(T* p)
        +Own(T* p, Deleter d)
        +Own(Box nn)
        +Own(OptionBox opt)
        +reset(T* p)
        +take() T*
        +release() T*
        +get() T*
        +operator*() T
        +operator->() T*
        +operator bool()
        +into_nonnull() OptionBox
    }
    class Box {
        &lt;&lt;non-null&gt;&gt;
        +from_raw(T*)
        +try_from_raw(T*) Option
        +into_raw() T*
        +operator*() T
    }
    class Option {
        +is_some() bool
        +is_none() bool
        +unwrap() T
        +take() Option
    }
    Own *-- Box : via Option
    OptionBox ..> Box
```

**Own\<T\> is `Option<Box<T>>`. That's the whole implementation.**

## API Reference

### Construction

| Expression | Result |
|---|---|
| `Own<T> o;` | Empty (null) |
| `Own<T> o(nullptr);` | Empty (null) |
| `Own<T> o(p);` | Owns raw pointer `p` (null → empty) |
| `Own<T> o(p, alloc);` | Owns `p` with custom allocator |
| `Own<T> o(std::move(box));` | Adopts from non-null `Box<T>` |
| `Own<T> o(std::move(opt));` | Adopts from `Option<Box<T>>` |
| `Own<Base, A>(std::move(derived_own));` | Covariant: `Derived*` → `Base*` (same `A`) |

### Mutation

| Method | Description |
|---|---|
| `reset(T* p = nullptr)` | Delete old, own new (null → empty) |
| `release()` | Relinquish ownership, return raw pointer |
| `take()` | Same as `release()` — Rust-style name |
| `operator=(nullptr)` | Reset to empty |

### Access

| Method | Returns | On empty |
|---|---|---|
| `get()` | `T*` | `nullptr` |
| `operator*()` | `T&` | Debug assert; UB in release |
| `operator->()` | `T*` | Debug assert; UB in release |
| `operator bool()` | `bool` (explicit) | — |
| `operator==(nullptr)` | `bool` | — |
| `operator!=(nullptr)` | `bool` | — |

### Bridge to Rust-style

| Method | Returns | Description |
|---|---|---|
| `into_nonnull()` | `Option<Box<T, Allocator>>` (called on an rvalue) | Consume Own, get nullable Box |

To access the allocator of a populated `Own`, first retain the box with `auto box = std::move(own).into_nonnull().unwrap();`. A reference returned by `box.allocator()` stays valid for the lifetime of that box.

## Usage Examples

### Basic ownership

```cpp
xpp::Own<Connection> conn(new Connection("localhost:8080"));
if (conn) {
    conn->send("hello");
}
// Automatically deleted when `conn` goes out of scope.
```

### Release and re-wrap

```cpp
xpp::Own<int> value(new int(21));
int* raw = value.release();   // value is empty, the caller now owns raw
*raw *= 2;
value.reset(raw);             // value owns the allocation again
```

### Custom allocator

Include `<xpp/own.h>` for the owner and `<xpp/panic.h>` for the check.

```cpp
struct CountFree {
    int *count;

    void deallocate(void *ptr, xpp::Layout layout) const noexcept {
        ++*count;
        xpp::GlobalAllocator{}.deallocate(ptr, layout);
    }
};

int frees = 0;
xpp::Own<int, CountFree> value(new int(42), CountFree{&frees});
value.reset();
XPP_ASSERT(frees == 1, "reset should release the allocation once");
```

### Covariant adoption

```cpp
struct Stream {
    virtual ~Stream() = default;
    virtual int read() = 0;
};
struct FileStream : Stream {
    int read() override { return 42; }
};

xpp::Own<FileStream> stream(new FileStream);
xpp::Own<Stream> base = std::move(stream);
int value = base->read();
```

### Bridge to Option\<Box\<T\>\> for combinators

```cpp
xpp::Own<int> maybe_own(new int(21));

// Convert to Option<Box<int>> and use Option combinators:
auto result = std::move(maybe_own).into_nonnull()
              .map([](xpp::Box<int> box) { return *box * 2; })
              .unwrap_or(0);
```

### Opaque void handles

```cpp
struct FileClose {
    void deallocate(void* p, xpp::Layout) const noexcept {
        std::fclose(static_cast<std::FILE*>(p));
    }
};
xpp::Own<void, FileClose> handle(std::tmpfile(), FileClose{});
if (handle) std::fputs("hello", static_cast<std::FILE*>(handle.get()));
```

## Comparison

| | `xpp::Own<T>` | `std::unique_ptr<T>` | Rust `Option<Box<T>>` |
|---|---|---|---|
| Nullable | Yes (default) | Yes (default) | Yes (via Option) |
| Move-only | Yes | Yes | Yes |
| Release/take | `take()` / `release()` | `release()` | `Option::take` + `Box::into_raw` |
| Custom allocator | `Allocator` template param | `Deleter` template param | `A: Allocator` |
| Allocator storage | `CompressedPair` (EBO when empty) | EBO (empty-base optimization) | In `Box` (ZST = 0 bytes) |
| Deallocation | `~T()` + `alloc.deallocate()` (separated) | `deleter(ptr)` (single call) | `drop` + `dealloc` |
| Covariant | `Own<Derived, A>` → `Own<Base, A>` (same A) | `unique_ptr<Derived, D>` → `unique_ptr<Base, D>` | Via trait objects only |
| Into Rust path | `into_nonnull() -> Option<Box<T>>` | N/A | Built-in |
| Void support | Yes (SFINAE on `*` / `->`) | Yes (specialization) | `Box<dyn Any>` |
| Size (default) | `sizeof(T*)` | `sizeof(T*)` | `sizeof(T*)` |
| Debug assert on null deref | Yes (`XPP_DEBUG_ASSERT`) | No (UB) | Panic |

## Implementation Notes

### Storage

```cpp
template <class T, class Allocator = GlobalAllocator>
class Own {
  using Inner = Option<Box<T, Allocator>>;
  Inner m_inner;
};
```

`Own<T>` is a thin wrapper around `Option<Box<T, Allocator>>`. Every operation maps to a corresponding `Option` or `Box` operation:

| Own operation | Underlying |
|---|---|
| `Own(T* p)` | `Box<T>::try_from_raw(p)` → `Option<Box<T>>` |
| `reset(p)` | `m_inner = Box<T>::try_from_raw(p)` |
| `take()` | `nullptr` if empty, otherwise `std::move(m_inner).unwrap_unchecked().into_raw()` |
| `operator*()` | `*m_inner.unwrap_unchecked()` |
| `if (own)` | `m_inner.is_some()` |
| `into_nonnull()` | `std::move(m_inner)` |

### Empty-Base Optimization

```cpp
static_assert(sizeof(Own<int>) == sizeof(int*),
              "Own<T, GlobalAllocator> must be sizeof(T*)");
```

`GlobalAllocator` is stateless. `CompressedPair` uses empty base optimization to keep `Box<T, GlobalAllocator>` at one pointer. The `Option<Box<T>>` specialization uses a null pointer for `None`, so `Own<T>` also fits in one pointer.

Stateful allocators (custom allocators with members) add their size on top. If the allocator itself is empty (stateless struct), EBO applies again — `sizeof(Own<T, EmptyAlloc>) == sizeof(T*)`.

### Destruction

The destructor calls `~T()` explicitly, then `alloc.deallocate(ptr, Layout::of<T>())` — separating object destruction from memory deallocation, matching Rust's `Allocator` trait. For `T = void`, `~T()` is skipped (tag dispatch) and `Layout{0, 1}` is used as a sentinel.

### SFINAE on operator* / operator->

```cpp
template <class U = T,
          class = typename std::enable_if<!std::is_void<U>::value>::type>
U& operator*() const noexcept;
```

When `T = void`, the `enable_if` fails and the compiler removes the overload from the candidate set. This avoids hard errors while keeping the API clean — `Own<void>` simply doesn't expose dereference.

### Covariance

The covariant constructor uses a `friend` declaration to access `m_inner` of another instantiation:

```cpp
template <class U,
          class = typename std::enable_if<
              std::is_convertible<U*, T*>::value &&
              !std::is_same<U, T>::value>::type>
Own(Own<U, Allocator> &&other) noexcept : m_inner(std::move(other.m_inner)) {}

template <class, class> friend class Own;
```

Two constraints gate the conversion: pointer convertibility (Derived* → Base*) and non-identity (not Own<T> → Own<T>). Same `Allocator` required — different `Allocator` types would have different `CompressedPair` layouts. The `friend` declaration is necessary because `Own<U, Allocator>::m_inner` is private to that instantiation.

### Default vs debug

`operator*` and `operator->` only check in debug builds (`XPP_DEBUG_ASSERT`). This is intentional: the cost of a null check on every pointer dereference is rarely acceptable in release builds. The contract is that callers must ensure non-null via `if (own)` or structural proof before dereferencing — exactly the same contract as `unique_ptr::operator*`.
