# box.h — Non-Null Owning Smart Pointer

## Introduction

`box.h` provides `Box<T, Allocator>`, a non-null owning smart pointer with a Rust-style API. Unlike `Own<T>` which is nullable, `Box<T>` is **guaranteed non-null by construction** — no default constructor, no `reset()`, no null state.

A partial specialization `Option<Box<T, Allocator>>` enables niche optimization: `nullptr` encodes `None`, so `sizeof(Option<Box<T>>) == sizeof(T*)` — matching Rust's `Option<Box<T>>`.

## Design Philosophy

1. **Non-null at the type level.** `Box<T>` deletes the default constructor. Construction from a null raw pointer panics in debug. This eliminates an entire class of null-dereference bugs.

2. **EBO via CompressedPair.** `CompressedPair<T, Allocator>` uses private inheritance for empty allocators to achieve zero storage overhead — `sizeof(Box<T, GlobalAllocator>) == sizeof(T*)`.

3. **Niche optimization for `Option<Box<T>>`** uses the private empty state of a single `Box<T>` to represent `None`.

4. **Covariant construction.** `Box<Derived, A>` implicitly moves into `Box<Base, A>` (and `Option<Box<Base, A>>`) when the pointer and allocator are convertible — matching `std::unique_ptr`'s behavior.

5. **Move-only with a "husk" state.** Post-move, the source holds `nullptr` internally. This violates the public invariant but is hidden — the only valid operation on a moved-from `Box` is destruction (which guards on null). This matches `std::unique_ptr`'s post-move contract.

## Architecture

```mermaid
graph TD
    subgraph "User API"
        BOX["Box&lt;T, D&gt;"]
        FROM_RAW["from_raw(p, d)"]
        TRY_FROM_RAW["try_from_raw(p, d) → Option"]
        INTO_RAW["into_raw()"]
        OPT_BOX["Option&lt;Box&lt;T, D&gt;&gt;"]
    end

    subgraph "Storage"
        CP["CompressedPair&lt;T*, D&gt;"]
        EBO["Empty allocator → inherit<br/>Stateful → member"]
    end

    subgraph "Related Types"
        NN["NonNull&lt;T&gt;"]
        OWN["Own&lt;T, D&gt;"]
        OPT["Option&lt;T&gt;"]
    end

    BOX --> CP
    CP --> EBO
    OPT_BOX --> BOX
    BOX --> FROM_RAW
    BOX --> TRY_FROM_RAW
    BOX --> INTO_RAW
    BOX --> NN
    OPT_BOX --> OWN
    OPT_BOX --> OPT
```

## API Reference

### Box\<T, Allocator\>

| Member | Description |
| --- | --- |
| `static from_raw(T*, Allocator)` | Wrap raw pointer. Debug-asserts non-null. |
| `static try_from_raw(T*, Allocator)` | Checked: returns `Option<Box>` (`None` if null). |
| `T* get()` | Raw pointer access. |
| `T& operator*()` | Dereference (SFINAE-removed for `T = void`). |
| `T* operator->()` | Member access (SFINAE-removed for `T = void`). |
| `Allocator& allocator()` | Access the allocator. |
| `NonNull<T> as_nonnull()` | Non-owning non-null view. |
| `T* into_raw() &&` | Relinquish ownership (consuming, rvalue only). |

Deleted: default ctor, copy ctor, copy assignment.

### Option\<Box\<T, Allocator\>\>

Asymmetric `unwrap()`: `const&` returns `T*` (borrow), `&&` returns `Box<T>` (consume). Combinators pass `NonNull<T>` to callbacks on `const&` and `Box<T>&&` on `&&`.

| Member | Returns `const&` | Returns `&&` |
| --- | --- | --- |
| `unwrap()` | `T*` | `Box<T>` |
| `unwrap_unchecked()` | `T*` | `Box<T>` |
| `map(fn)` | `Option<U>` | `Option<U>` |
| `and_then(fn)` | `Option<R>` | `Option<R>` |
| `filter(pred)` | — | `Option<Box<T>>` |

## Usage Examples

### Basic ownership

```cpp
auto raw = new Connection("localhost:8080");
auto box = xpp::Box<Connection>::from_raw(raw);
box->send("hello");
// To transfer ownership, call std::move(box).into_raw().
```

### Checked construction (nullable source)

```cpp
Connection* maybe = pool.acquire();
auto opt = xpp::Box<Connection>::try_from_raw(maybe);
opt.inspect([](xpp::NonNull<Connection> conn) { conn->send("acquired"); });
// If maybe was null, opt is None — no panic, no UB.
```

### Covariant move

```cpp
xpp::Box<FileStream> derived = xpp::Box<FileStream>::from_raw(new FileStream);
xpp::Box<Stream>     base    = std::move(derived);  // implicit upcast
```

### Option\<Box\> combinators

```cpp
auto maybe_box = xpp::Box<int>::try_from_raw(new int(21));
auto doubled = std::move(maybe_box)
    .map([](xpp::Box<int> value) { return *value * 2; })
    .unwrap_or(0);
```

### Custom allocator

`Box<void>` passes a sentinel layout to its allocator. A fixed-size buffer can supply the original layout when it releases the storage.

```cpp
#include <xpp/allocator.h>
#include <xpp/box.h>

struct PageAlloc {
    static xpp::Layout layout() { return xpp::Layout::array(4096, 1); }

    void deallocate(void *ptr, xpp::Layout) const noexcept {
        xpp::GlobalAllocator{}.deallocate(ptr, layout());
    }
};

int main() {
    auto page = xpp::GlobalAllocator{}.allocate(PageAlloc::layout());
    if (!page) return 1;
    auto box = xpp::Box<void, PageAlloc>::from_raw(page->data(), PageAlloc{});
    static_assert(sizeof(box) == sizeof(void *), "empty allocator");
}
```

## Compile-Time Size Guarantees

```cpp
static_assert(sizeof(Box<int>) == sizeof(int*), "one pointer");
static_assert(sizeof(Option<Box<int>>) == sizeof(int*), "one pointer");
```

## Comparison

| Feature | xpp::Box\<T\> | std::unique_ptr\<T\> | Rust Box\<T\> |
| --- | --- | --- | --- |
| sizeof | `sizeof(T*)` | `sizeof(T*)` (default deleter) | `sizeof(T*)` |
| Non-null | Guaranteed (no default ctor) | Nullable (default ctor) | Guaranteed |
| Move-only | Yes | Yes | Yes |
| Custom allocator | `Allocator` template param | `Deleter` template param | `A: Allocator` |
| Allocator storage | `CompressedPair` (EBO when empty) | EBO (empty-base optimization) | In `Box` (ZST = 0 bytes) |
| Deallocation | `~T()` + `alloc.deallocate()` (separated) | `deleter(ptr)` (single call) | `drop` + `dealloc` |
| Covariant | `Box<Derived, A>` → `Box<Base, A>` (same A) | `unique_ptr<Derived, D>` → `unique_ptr<Base, D>` | Via `DerefMut` trait |
| Niche Option | Yes (`Option<Box<T>> = ptr`) | No | `Option<Box<T>> = ptr` |
| EBO | Yes (`CompressedPair`) | Via empty-base optimization | N/A (ZST, no EBO needed) |
| Post-move | `nullptr` husk (dtor guards) | `nullptr` (dtor guards) | Consumed (no husk) |

## Implementation Notes

### CompressedPair

`_::CompressedPair<T*, Allocator>` stores the pointer and its allocator.
An empty, non-final allocator can occupy the base subobject. Other
allocators use a separate member.

### Borrowing and consuming an optional box

`Option<Box<T>>` uses the same storage as `Box<T>`. A null pointer
encodes `None`. With the default allocator this takes one pointer.

`XPP_IF_SOME(box, opt)` borrows the original box as `*box` and preserves
its constness. Use `box->get()` for the pointer or `**box` for the pointee.
A temporary such as `map.remove(key)` transfers its box and allocator to
the binding until the branch ends. Pass a named option for a const borrow.

```cpp
auto opt = xpp::Box<int>::try_from_raw(new int(21));
auto doubled = opt.map([](xpp::NonNull<int> n) { return 2 * *n; });
int* borrowed = opt.unwrap();
auto owned = std::move(opt).unwrap();
```

Calling `map` on the lvalue borrows a `NonNull<int>`. The rvalue
overload passes the owning `Box<int>` to the callback. The final
`unwrap()` moves the owner out of `opt`. The pointer `borrowed` remains
valid while `owned` holds that same allocation.

When the owner is destroyed, it calls the value's destructor for
non-void types and then calls `allocator.deallocate(ptr, layout)`.
Moving the owner clears the source pointer, so the source destructor
can skip both steps.
