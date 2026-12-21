# Allocator

## Introduction

libx++ smart pointers (`Arc`, `Rc`, `Own`, `Box`) accept an optional `Allocator` template parameter that controls how the control block (or the pointed-to object) is allocated and deallocated. The default `GlobalAllocator` uses `::operator new` / `::operator delete` and is empty (zero overhead via EBO).

The protocol is modeled after Rust's `std::alloc::Allocator` trait: `allocate` returns a fat-pointer `Span<uint8_t>` (pointer + actual size), and `deallocate` releases a block using the same `Layout`.

## Design Philosophy

1. **Rust-style `&self`.** `allocate` and `deallocate` are `const`-qualified. Stateful allocators track state via `mutable` members or atomic pointers — `std::atomic<T>::fetch_add` is itself `const`, so counters held by pointer work without any `mutable` dance. This lets callers pass `const Allocator&` if they only have a const reference.

2. **Layout bundles size + align.** Passing them as a pair avoids bugs from mismatched `deallocate(ptr, size)` calls where the size doesn't match the original allocation's alignment. `Layout::of<T>()` derives both from the type, so callers rarely construct one by hand.

3. **Fat-pointer return.** `allocate` returns `Result<Span<uint8_t>, AllocError>` rather than `Result<void*, AllocError>`. The `Span` carries the **actual** allocated size (which may be larger than requested — allocate-at-least semantics). Smart pointers ignore the slack; callers that want it (e.g. for a growable buffer) can use it.

4. **Empty allocator → zero overhead.** `GlobalAllocator` is an empty class. EBO (via inheritance for `ArcInner`/`RcInner`, via `CompressedPair` for `Own`/`Box`) collapses it to zero bytes, so `sizeof(Arc<T>) == sizeof(T*)` with the default allocator.

5. **Allocator lives in the control block, not the handle.** For `Arc`/`Rc`, the `Allocator` instance is stored inside `ArcInner`/`RcInner` — not inside the `Arc`/`Rc` handle. This keeps `sizeof(Arc<T, Allocator>) == sizeof(T*)` for **any** `A`, stateful or not. For `Own`/`Box`, the `Allocator` is stored via `CompressedPair<T*, Allocator>` and grows the handle when stateful (no separate control block to hide it in).

## Architecture

```mermaid
graph TD
    subgraph "Allocator protocol"
        L["Layout { size, align }"]
        S["Span&lt;uint8_t&gt; { data, size }"]
        E["AllocError (empty)"]
        A["Allocator::allocate(Layout) const → Result&lt;Span, AllocError&gt;"]
        D["Allocator::deallocate(void*, Layout) const noexcept"]
        A --> L
        A --> S
        A --> E
        D --> L
    end

    subgraph "GlobalAllocator (default)"
        GA["allocate: ::operator new(size, align)"]
        GD["deallocate: ::operator delete(ptr, size, align)"]
    end

    subgraph "Smart pointer storage"
        ARC["ArcInner&lt;T, A&gt; { strong, weak, value, alloc }"]
        OWN["CompressedPair&lt;T*, A&gt; { ptr, alloc }"]
    end

    A --> GA
    D --> GD
    A --> ARC
    A --> OWN
```

### Layout

```cpp
struct Layout {
  size_t size;
  size_t align;

  template <class T> static Layout of();        // sizeof(T), alignof(T)
  static Layout array(size_t n, size_t a);      // n bytes, a alignment
};
```

### AllocError

`AllocError` is an empty struct. `allocate` returns `Result<Span<uint8_t>, AllocError>` — callers must handle the error path. (Smart pointers panic on allocation failure, matching the existing `::operator new` behavior that throws `std::bad_alloc`.)

### Span<uint8_t>

`Span<uint8_t>` is a non-owning fat pointer (pointer + length). The length is the **actual** allocated size, which may be larger than the requested `layout.size`. Smart pointers ignore the length; it's there for callers that want to use the slack.

### GlobalAllocator

The default. Empty class → EBO-eligible → zero storage overhead in `ArcInner` / `CompressedPair`.

```cpp
struct GlobalAllocator {
  Result<Span<uint8_t>, AllocError> allocate(Layout layout) const;
  void deallocate(void *ptr, Layout layout) const;
};
```

For ordinary alignment, `GlobalAllocator` uses `::operator new` and `::operator delete`. With C++17 aligned allocation support, requests above `__STDCPP_DEFAULT_NEW_ALIGNMENT__` use the matching aligned overloads. This follows the allocation rules of `new T` for pointers adopted by `Own<T>` or `Box<T>`. In C++11 the global allocator supports fundamental alignment.

With the default allocator, `Arc` and `Rc` also support over-aligned values in C++11. When aligned allocation is unavailable, they reserve extra space in the same allocation, align the control block and save the original pointer just before it. The last weak reference releases that original block. A custom allocator must honor the requested alignment.

## API Reference

### Required methods

| Signature | Description |
| --- | --- |
| `Result<Span<uint8_t>, AllocError> allocate(Layout layout) const` | Allocate at least `layout.size` bytes with `layout.align` alignment. Returns the allocated span (pointer + actual size, >= layout.size) or an `AllocError`. |
| `void deallocate(void *ptr, Layout layout) const noexcept` | Free memory previously returned by `allocate`. `layout` must match the `Layout` passed to `allocate`. |

### Optional methods

The allocator protocol currently requires only `allocate()` and `deallocate()`.
An allocator may provide a `grow()` or `shrink()` method for its own raw-buffer
use, but `Vec`, `Arc`, `Rc`, `Box`, and `Own` do not dispatch to those optional
methods.

### Default grow / shrink

The free functions allocate a new block, copy the retained bytes, and release
the original allocation. They operate on raw byte storage; callers using typed
objects must manage element lifetime separately. `Vec` does not call these
helpers because non-trivial objects require move construction rather than
bytewise copying. `default_grow` and `default_shrink` remain available for
plain byte buffers and allocator tests.

```cpp
template <class A>
Result<Span<uint8_t>, AllocError> default_grow(const A &alloc, void *ptr,
                                                Layout old_l, Layout new_l);
template <class A>
Result<Span<uint8_t>, AllocError> default_shrink(const A &alloc, void *ptr,
                                                  Layout old_l, Layout new_l);
```

### Smart pointer factory methods

| Type | Default Allocator | Stateless custom | Stateful custom |
| --- | --- | --- | --- |
| `Arc<T, Allocator>::make(args...)` | `GlobalAllocator{}` | `Arc<T, MyAlloc>::make(args...)` | — |
| `Arc<T, Allocator>::make(alloc, args...)` | — | — | SFINAE: first arg convertible to `A` |
| `Arc<T, Allocator>::make_in(alloc, args...)` | Explicit, no SFINAE | Explicit | Explicit |
| `Own<T>(p)`, `Own<T>(p, alloc)` | `GlobalAllocator{}` | — | Pass alloc instance |
| `Box<T, Allocator>::from_raw(p, alloc)` | `GlobalAllocator{}` | — | Pass alloc instance |

`make()` uses SFINAE to detect whether the first argument is an `Allocator` instance (for stateful allocators) or a constructor argument for `T`. `make_in()` is the explicit form that always treats the first argument as the allocator — use it when SFINAE detection is ambiguous (T's first ctor arg is convertible to `Allocator`).

## Usage Examples

These snippets use `<xpp/arc.h>`, `<xpp/own.h>`, `<atomic>`, `<cassert>`,
`<cstdio>`, `<new>` and `<xpp/string.h>`. Run the statements inside a function.

### Arc with default allocator

```cpp
auto a = xpp::Arc<xpp::String>::make(xpp::String::from_utf8("hello").unwrap());
// sizeof(a) == sizeof(xpp::String*)
```

### Arc with stateful allocator

```cpp
struct CountingAllocator {
  std::atomic<int> *allocs;
  std::atomic<int> *deallocs;

  CountingAllocator(std::atomic<int> *a, std::atomic<int> *d) : allocs(a), deallocs(d) {}

  xpp::Result<xpp::Span<uint8_t>, xpp::AllocError> allocate(xpp::Layout layout) const {
    auto block = xpp::GlobalAllocator{}.allocate(layout);
    if (block.is_ok()) allocs->fetch_add(1, std::memory_order_relaxed);
    return block;
  }

  void deallocate(void *ptr, xpp::Layout layout) const noexcept {
    deallocs->fetch_add(1, std::memory_order_relaxed);
    xpp::GlobalAllocator{}.deallocate(ptr, layout);
  }
};

std::atomic<int> allocs{0}, deallocs{0};
CountingAllocator alloc(&allocs, &deallocs);

{
  auto a = xpp::Arc<int, CountingAllocator>::make(alloc, 42);  // SFINAE: alloc detected
  assert(allocs.load() == 1);
  auto b = a.clone();                                       // no new alloc — shares inner
  assert(allocs.load() == 1);
}
assert(deallocs.load() == 1);
```

### Own / Box with custom allocator

```cpp
struct FileAlloc {
  void deallocate(void *p, xpp::Layout) const noexcept {
    if (p) fclose(static_cast<FILE *>(p));
  }
};

xpp::Own<FILE, FileAlloc> file(fopen("data.txt", "r"), FileAlloc{});
// sizeof(file) == sizeof(FILE*)  (FileAlloc is empty → EBO)
```

### make_in for the ambiguous case

```cpp
struct Logger {
  explicit Logger(xpp::GlobalAllocator) {}  // first ctor arg convertible to Allocator
};

// The first argument selects the allocator, the second constructs Logger.
auto a = xpp::Arc<Logger>::make_in(xpp::GlobalAllocator{}, xpp::GlobalAllocator{});
```

### grow / shrink

```cpp
xpp::GlobalAllocator alloc;
xpp::Layout small{16, alignof(int)};
xpp::Layout large{64, alignof(int)};
auto block = alloc.allocate(small);
if (block.is_ok()) {
    auto* ptr = block.unwrap().data();
    ptr[0] = 42;
    auto grown = xpp::default_grow(alloc, ptr, small, large);
    if (grown.is_ok()) {
        assert(grown.unwrap().data()[0] == 42);
        alloc.deallocate(grown.unwrap().data(), large);
    } else {
        alloc.deallocate(ptr, small);
    }
}
```

## Comparison

| Feature | xpp `Allocator` | `std::pmr::memory_resource` | Rust `Allocator` trait |
| --- | --- | --- | --- |
| Protocol | `allocate`/`deallocate` methods | `do_allocate`/`do_deallocate` virtuals | `allocate`/`deallocate` methods |
| Return type | `Result<Span<uint8_t>, AllocError>` | `void*` (throws on failure) | `Result<NonNull<[u8]>, AllocError>` |
| Layout | `Layout { size, align }` | `size_t` + `size_t` args | `Layout` struct |
| grow / shrink | Not used by containers; raw-buffer helpers exist | Not in API | Optional, default impl provided |
| Empty alloc EBO | Yes (inheritance / CompressedPair) | N/A (type-erased) | Yes (zero-sized type) |
| Storage in smart pointer | Control block (Arc/Rc) or CompressedPair (Own/Box) | N/A | Control block (Arc/Rc) |
| Const-qualified | Yes (`allocate`/`deallocate` are `const`) | No (virtual, mutates vtable state) | Yes (`&self`) |
| Type-erased | No (template param) | Yes (dyn dispatch) | No (generic) |

## Implementation Notes

### EBO (Empty Base Optimization)

When `Allocator` is an empty class (like `GlobalAllocator`), it is stored as a **base class** of the control block (`ArcInner` / `RcInner`) or via `CompressedPair` (`Own` / `Box`), not as a member. This gives zero storage overhead:

- `sizeof(Arc<T, GlobalAllocator>) == sizeof(T*)`
- `sizeof(Own<T, GlobalAllocator>) == sizeof(T*)`
- `ArcInner<T, GlobalAllocator>` stores the two counts and the value, with padding as needed for alignment.

When `Allocator` is stateful, it is stored as a member and `sizeof` grows by `sizeof(Allocator)` (rounded for alignment). The `Arc`/`Rc`/`ArcWeak`/`Weak` handles themselves stay at `sizeof(T*)` because the `Allocator` lives in the control block, not in the handle — only `Own`/`Box` grow because they have no separate control block.

EBO is gated on `is_empty<A> && !is_final<A>` — final classes can't be inherited from, so they fall back to member storage even when empty.

### Deallocation lifecycle (Arc/Rc)

The allocator lives inside the control block. When the final weak reference drops, `SharedBlock` moves the allocator out before freeing its storage. The following example shows the ordinary layout.

```cpp
// Ordinary Arc control block, with no extra alignment padding.
if (inner->weak.fetch_sub(1, std::memory_order_acq_rel) == 1) {
  Allocator a = std::move(inner->alloc_ref());   // move out
  Layout layout = Layout::of<ArcInner<T, Allocator>>();
  a.deallocate(inner, layout);                // free the memory that contained `a`
}
```

`Allocator` must be move-constructible (enforced by `static_assert` in `Arc`/`Rc`). For empty allocators the move is trivial; for stateful allocators it should be `noexcept` (move the resource handle, not copy it). The moved-from `Allocator` inside `inner` is never accessed again — its resources are now owned by the local `a`, whose destructor runs after `deallocate` returns.

### Destruction order (Own/Box)

The destructor calls `~T()` explicitly, then `alloc.deallocate(ptr, Layout::of<T>())` — separating object destruction from memory deallocation, matching Rust's `Allocator` trait. This is necessary because `deallocate` only frees memory; it does not call destructors.

For `T = void`, `_::destroy_and_dealloc` skips the destructor and passes `Layout{0, 1}` to the allocator. The global allocator uses ordinary `::operator delete(ptr)` for this sentinel. Keep the concrete type when destruction or extended alignment is required.

### Shared helpers in allocator.h

`allocator.h` defines three helpers in `xpp::_` shared by all smart pointers:

- `IsFinal<D>` — portable `is_final` (C++14 / `__is_final` intrinsic / fallback to `false`)
- `FirstIsAlloc<Allocator, Args...>` — SFINAE: true iff first arg in `Args...` is convertible to `Allocator`
- `destroy_and_dealloc<T, Allocator>(ptr, alloc)` — calls `~T()` (if not void) then `alloc.deallocate(ptr, Layout::of<T>())`

Extracting these to a shared header prevents redefinition when `arc.h` + `rc.h` + `box.h` are included together.
