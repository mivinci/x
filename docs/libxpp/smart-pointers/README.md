# Smart Pointers

[← libxpp](../)

The smart pointers in `libxpp` are header-only and support C++11.

## Overview

| Type | Ownership | Thread-safe | Header |
|------|-----------|-------------|--------|
| [`Own<T, Allocator>`](own.md) | Unique, nullable | No | `own.h` |
| [`Box<T, Allocator>`](box.md) | Unique, non-null | No | `box.h` |
| [`Rc<T, Allocator>`](rc.md) | Shared | No | `rc.h` |
| [`Weak<T, Allocator>`](rc.md) | Weak observer for `Rc` | No | `weak.h` |
| [`Arc<T, Allocator>`](arc.md) | Shared | Yes (atomic) | `arc.h` |
| [`ArcWeak<T, Allocator>`](arc.md) | Weak observer for `Arc` | Yes (atomic) | `arc.h` |
| [`NonNull<T>`](nonnull.md) | Non-owning, non-null | No | `nonnull.h` |

The `XPP_MT` / `shared.h` abstraction was removed: the library's internals
(`Bytes`, channels, promise state) always use `Arc<T>` (atomic refcount).
`Rc<T>` remains for user code that wants explicit zero-atomic-overhead
single-threaded sharing.

All owning types default to [`GlobalAllocator`](../allocator.md) and
accept a custom `Allocator` template parameter. Empty allocators (like
`GlobalAllocator`) incur zero storage overhead via EBO.

## Key Design Choices

- **Single pointer storage** applies with the default allocator. A stateful allocator can enlarge `Own` and `Box`.
- **Niche-optimized `Option`**: `Option<Arc<T>>` and `Option<Rc<T>>` are also `sizeof(T*)` — `nullptr = None`.
- **Non-intrusive**: `RcInner<T, Allocator> = { strong, weak, value, alloc }` in a single heap allocation. T doesn't inherit anything.
- **Rust-style refcount**: weak count includes +1 for "all strongs as one weak". `weak_count()` subtracts this to match Rust semantics.
- **Allocator protocol**: `Allocator` parameter (default `GlobalAllocator`) controls allocation/deallocation. Stored in control block (Arc/Rc) or via `CompressedPair` (Own/Box) with EBO. See [Allocator](../allocator.md).
- **Arc memory orders**: `relaxed` for clone, `release` for drop, `acquire` fence only when count hits 0. Matches Rust libstd / triomphe / boost.

## Covariant Up-cast

`Rc<Derived, Allocator>` → `Rc<Base, Allocator>` and `Arc<Derived, Allocator>` → `Arc<Base, Allocator>` work via covariant constructors (copy and move). Same `Allocator` required.

## Choosing an ownership type

### Optional owners

`Own<T>` represents a nullable owner in one pointer with the default
allocator. `Option<Own<T>>` distinguishes an absent option from a present
but empty owner, so it needs a separate presence flag.

For a single empty state, use `Own<T>` or `Option<Box<T>>`. The latter
uses the null pointer to encode `None`. The same optimization applies to
`Option<Rc<T>>`, `Option<Arc<T>>` and `Option<NonNull<T>>`.

```cpp
static_assert(sizeof(xpp::Own<int>) == sizeof(int *), "nullable owner");
static_assert(sizeof(xpp::Option<xpp::Box<int>>) == sizeof(int *), "optional box");
```

### Requiring an owner

A function that takes `Box<T>` requires ownership of a valid object. Use
`Box<T>::try_from_raw` when the input pointer might be null.

```cpp
void process(xpp::Box<Widget> widget) {
  widget->do_thing();
}
```

### Sharing

Use `Rc<T>` for sharing confined to one thread. `Arc<T>` uses atomic
reference counts for sharing across threads. Synchronize concurrent
access to mutable data inside the object separately.

### Promise Ecosystem Integration

A continuation can transfer unique ownership through a promise. This
example waits at the synchronous entry point.

```cpp
#include <xpp/own.h>
#include <xpp/promise.h>

struct Data { int value; };

xpp::Promise<xpp::Own<Data>> fetch() {
  return xpp::after(1).then([] {
    return xpp::Own<Data>(new Data{42});
  });
}

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto boxed = fetch().await().into_nonnull().unwrap();
  return boxed->value == 42 ? 0 : 1;
}
```

Use `fetch().then(...)` in a C++11 task or `co_await fetch()` in a
C++20 coroutine. See [Promise](../promise/).
