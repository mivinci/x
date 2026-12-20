# arc.h — Atomic Reference Counting (Thread-Safe)

## Introduction

`arc.h` provides `Arc<T, Allocator>`, the thread-safe atomic counterpart of `Rc<T, Allocator>`. It also provides `ArcWeak<T, Allocator>`, a cross-thread-safe non-owning observer. Together they form the same ownership model as `Rc`/`Weak` but with `std::atomic<size_t>` counts and carefully chosen memory ordering — matching Rust's `std::sync::Arc<T, Allocator>` + `std::sync::Weak<T, Allocator>`.

Key properties:

| Property | Value |
| --- | --- |
| `sizeof(Arc<T, Allocator>)` | `sizeof(T*)` (any `A` — Allocator lives in ArcInner, not Arc) |
| `sizeof(Option<Arc<T, Allocator>>)` | `sizeof(T*)` (niche: nullptr = None) |
| `sizeof(ArcWeak<T, Allocator>)` | `sizeof(T*)` |
| Allocation | 1× per `make()` |
| Thread safety | Yes — clone/drop/upgrade safe across threads |
| Overhead vs Rc | ~3–5× on contended core; free on uncontended cache |
| Default Allocator | `GlobalAllocator` (empty → EBO → zero overhead) |

## Design Philosophy

1. **Same shape as Rc.** `Arc<T>` mirrors `Rc<T>` in API and layout. The only difference is `std::atomic<size_t>` instead of plain `size_t`, plus the atomic operations with the memory order discipline below.

2. **Reference counts.** Strong owners keep the value alive. Weak owners keep the control block alive after the final strong owner destroys the value.

3. **Ordering on drop.** Clones increment their count with `memory_order_relaxed`. Drops decrement it with `memory_order_acq_rel`, so the final owner observes prior releases before destroying the value or freeing the control block.

4. **CAS upgrade.** `ArcWeak::upgrade()` uses a compare-exchange loop rather than a check-then-increment (which would race with another thread's drop). This is the canonical lock-free pattern for weak-to-strong conversion.

5. **Choose Arc only when needed.** If ownership never crosses threads, use `Rc<T>`. Arc's atomic operations are ~3–5× slower on contended cores. The type system doesn't enforce this choice — it's a documentation and review discipline.

## Architecture

```mermaid
graph TD
    subgraph "Thread A"
        A1["Arc&lt;T&gt;::make()"]
        A2["Arc&lt;T&gt; clone — fetch_add(1, relaxed)"]
        A3["Arc&lt;T&gt; drop — fetch_sub(1, acq_rel)"]
    end

    subgraph "Thread B"
        B1["Arc&lt;T&gt; clone — fetch_add(1, relaxed)"]
        B2["Arc&lt;T&gt; drop — fetch_sub(1, acq_rel)"]
        B3["ArcWeak::upgrade() — CAS loop on strong"]
    end

    subgraph "Inner Block (heap)"
        I["ArcInner&lt;T&gt;"]
        S["strong: atomic&lt;size_t&gt;"]
        W["weak: atomic&lt;size_t&gt;"]
        V["value: T"]
        I --> S
        I --> W
        I --> V
    end

    A1 --> |"new ArcInner"| I
    A2 --> S
    A3 --> S
    B1 --> S
    B2 --> S
    B3 --> S

    subgraph "Final Drop (either thread)"
        D["strong.fetch_sub(1, acq_rel) == 1"]
        DT["~T()"]
        DW["Drop implicit weak reference and free block if last"]
        D --> DT
        DT --> DW
    end

    A3 -.-> |"if last"| D
    B2 -.-> |"if last"| D
```

### Memory Order Discipline

| Operation | Ordering | Rationale |
| --- | --- | --- |
| `strong.fetch_add(1)` (clone) | `relaxed` | No synchronisation; ownership alone carries no happens-before |
| `strong.fetch_sub(1)` (drop) | `acq_rel` | The last owner acquires prior releases before calling `~T()` |
| `weak.fetch_add(1)` (clone) | `relaxed` | Same as strong clone |
| `weak.fetch_sub(1)` (drop) | `acq_rel` | The last weak owner acquires prior releases before deallocation |
| `ArcWeak::upgrade()` CAS | `acquire` on success, `relaxed` on failure | Success must sync with prior strong drops |

## API Reference

### Arc\<T\>

Identical API to `Rc<T>` — all operations are atomic under the hood.

| Category | Signature | Description |
| --- | --- | --- |
| **Construct** | `Arc<T, Allocator>::make(args...)` | Single allocation. strong=1, weak=1. SFINAE: if first arg is convertible to `A`, treats it as the alloc instance. |
| **Construct (explicit)** | `Arc<T, Allocator>::make_in(alloc, args...)` | Explicit allocator — no SFINAE. Use when `make` is ambiguous. |
| **Copy** | `Arc(const Arc&)` | +1 strong (relaxed) |
| **Move** | `Arc(Arc&&)` | Zero count change; source invalidated |
| **Covariant** | `Arc<Base, A>(const Arc<Derived, A>&)` | Same inner, +1 strong. Same `A` required. |
| **Clone** | `a.clone()`, `Arc<T, Allocator>::clone(&a)` | Explicit +1 |
| **Downgrade** | `Arc<T, Allocator>::downgrade(&a)` → `ArcWeak<T, Allocator>` | +1 weak, strong unchanged |
| **Deref** | `*a`, `a->field`, `a.get()` → `T&`, `T*` | Access through inner |
| **Counts** | `a.strong_count()`, `a.weak_count()` | Relaxed loads (do not branch on) |
| **Swap** | `a.swap(other)`, `swap(a1, a2)` | Exchange inners |

### ArcWeak\<T\>

| Category | Signature | Description |
| --- | --- | --- |
| **Default** | `ArcWeak()` | Null observer |
| **From Arc** | `ArcWeak(const Arc<T>&)` | +1 weak (relaxed) |
| **Copy / Move** | standard | Copy bumps weak; move doesn't |
| **Upgrade** | `w.upgrade()` → `Option<Arc<T>>` | CAS loop. Some if strong>0, else None |
| **Counts** | `w.strong_count()`, `w.weak_count()` | Relaxed loads (debug only) |
| **Expired** | `w.is_expired()` | True if strong==0 or null |
| **Swap** | `w.swap(other)`, `swap(w1, w2)` | Exchange inners |

### Option\<Arc\<T\>\> Specialization

Same niche optimization as `Option<Rc<T>>`: `nullptr` = `None`, `sizeof == sizeof(T*)`.

| Category | Signature | Description |
| --- | --- | --- |
| **From Arc** | `Option(const Arc<T>&)`, `Option(Arc<T>&&)` | Some, +1 strong or move |
| **Unwrap** | `std::move(opt).unwrap()` → `Arc<T>` | Takes ownership; panics on None |
| **Take** | `opt.take()` → `Arc<T>` | Moves value out, leaves None |

## Usage Examples

The examples use `<xpp/arc.h>`, `<cassert>`, `<functional>`, `<mutex>`,
`<string>`, `<thread>`, `<vector>` and `using namespace xpp;`.

### Cross-thread ownership

```cpp
auto shared = Arc<std::string>::make("hello");

std::thread t([shared]() {               // copy — strong += 1 (relaxed)
    assert(*shared == "hello");
});

t.join();
assert(shared.strong_count() == 1);
```

### Publisher-subscriber with ArcWeak (the canonical use)

```cpp
struct Subscriber {
    std::function<void(const std::string&)> on_event;
};

class Publisher {
    std::mutex                     m_lock;
    std::vector<ArcWeak<Subscriber>> m_subs;

public:
    void subscribe(const Arc<Subscriber>& s) {
        std::lock_guard<std::mutex> lk(m_lock);
        m_subs.push_back(Arc<Subscriber>::downgrade(s));
    }

    void publish(const std::string& event) {
        std::vector<Arc<Subscriber>> live;
        {
            std::lock_guard<std::mutex> lk(m_lock);
            auto write = m_subs.begin();
            for (auto it = m_subs.begin(); it != m_subs.end(); ++it) {
                if (auto s = it->upgrade()) {
                    live.push_back(std::move(s).unwrap());
                    if (write != it) *write = std::move(*it);
                    ++write;
                }
            }
            m_subs.erase(write, m_subs.end());
        }
        // A callback can subscribe again without holding the mutex.
        for (auto& s : live) s->on_event(event);
    }
};
```

### Upgrading a weak reference

An upgrade that wins the race with the last strong release keeps the
object alive. Once the strong count reaches zero, `upgrade()` returns
`None`. A scope makes that ordering deterministic.

```cpp
ArcWeak<int> weak;
{
    auto owner = Arc<int>::make(42);
    weak = Arc<int>::downgrade(owner);
    assert(weak.upgrade().is_some());
}
assert(weak.upgrade().is_none());
```

### Niche-optimized Option

```cpp
static_assert(sizeof(Option<Arc<int>>) == sizeof(int*), "one pointer");

Option<Arc<int>> opt = Arc<int>::make(42);
Arc<int> taken = std::move(opt).unwrap();          // move out, no double-count
assert(opt.is_none());
```

## Comparison

| Feature | xpp::Arc\<T\> | std::shared_ptr\<T\> | Rust Arc\<T\> |
| --- | --- | --- | --- |
| sizeof | `sizeof(T*)` | 2× ptr | `sizeof(T*)` |
| Allocation | 1× per make() | make_shared: 1×; ptr ctor: 2× | 1× per Arc::new |
| Thread-safe | Yes (atomic) | Yes (atomic) | Yes (atomic) |
| Memory order | acquire/release (explicit) | acquire/release (spec-mandated) | acquire/release |
| Niche Option | Yes | No | Yes |
| Weak observer | ArcWeak\<T\> | weak_ptr\<T\> | Weak\<T\> |
| Weak upgrade | CAS loop | lock() (atomic) | CAS loop |
| Custom allocator | Yes (`Allocator` template param, in ArcInner) | Yes (`std::pmr`, type-erased in ctrl block) | Yes (`A: Allocator`, in ArcInner) |
| Allocator overhead | 0 bytes when empty (EBO) | 1 vtable ptr (always) | 0 bytes when ZST |
| Deallocation | `~T()` + `alloc.deallocate()` (separated) | `deleter(ptr)` (single call) | `drop` + `dealloc` |
| Covariant | `Arc<Derived, A>` → `Arc<Base, A>` (implicit, same A) | converting ctor (implicit) | Via trait objects only |

## Implementation Notes

### ArcInner layout

```cpp
template <class T, class Allocator,
          bool UseEbo = std::is_empty<Allocator>::value && !xpp::_::is_final<Allocator>::value>
struct ArcInner {
    std::atomic<size_t> strong;
    std::atomic<size_t> weak;
    T                   value;
    Allocator           alloc;
};

template <class T, class Allocator>
struct ArcInner<T, Allocator, true> : private Allocator {
    std::atomic<size_t> strong;
    std::atomic<size_t> weak;
    T                   value;     // EBO: Allocator inherited as base, 0 bytes
};
```

Same co-located design as `RcInner<T, Allocator>`, but with `std::atomic<size_t>` for the two counts. The `value` field itself is **not** atomic — it is only accessed while the caller holds an `Arc<T>`, which guarantees `strong >= 1` for the duration of the access.

The `Allocator` is stored in `ArcInner` (not in the `Arc` handle) so `sizeof(Arc<T, Allocator>) == sizeof(T*)` for any `A`. When the last weak drops, the `Allocator` is moved out before `deallocate` frees the memory that contained it — required for stateful allocators that hold resources. See [Allocator](../allocator.md) for details.

### Why relaxed clone is correct

When thread A clones an Arc and sends it to thread B via a channel (or any synchronized handoff), the channel itself provides the happens-before — not the clone's `fetch_add`. The relaxed increment is therefore safe: no thread reads `T` until it has received the Arc through a properly synchronized channel, at which point the channel's release/acquire pair (or mutex unlock/lock) has already established visibility of all prior writes to `T`.

Each decrement uses `fetch_sub(1, std::memory_order_acq_rel)`. This orders the final destruction after earlier owners' accesses and makes the synchronization visible to ThreadSanitizer.

### CAS in upgrade()

```cpp
Option<Arc<T, Allocator>> upgrade() const noexcept {
    if (!m_inner) return none;
    size_t s = m_inner->strong.load(std::memory_order_relaxed);
    for (;;) {
        if (s == 0) return none;
        if (m_inner->strong.compare_exchange_weak(s, s + 1, std::memory_order_acquire,
                                                 std::memory_order_relaxed)) {
            Option<Arc<T, Allocator>> out;
            out.m_inner = m_inner;
            return out;
        }
    }
}
```

The CAS loop is necessary because between the load and the increment, another thread may drop the last Arc. A naive `if (strong > 0) ++strong` would bump 0→1 and resurrect a destroyed `T`. The CAS ensures the increment is *conditional* on `strong` still being the value we read.

### Shared inner, separate Rc/Arc

`Rc<T>` and `Arc<T>` use different inner types (`RcInner<T>` vs `ArcInner<T>`) and different decrement helpers (`rc_dec_strong` vs `arc_dec_strong`). The two systems are completely separate — you cannot construct a `Weak<T>` from an `Arc<T>`, and you cannot upgrade an `ArcWeak<T>` into an `Rc<T>`. This is deliberate: mixing thread-safe and non-thread-safe counts on the same block is unsound.

### Sized asserts

```cpp
static_assert(sizeof(Arc<int>)           == sizeof(int*), "one pointer");
static_assert(sizeof(Option<Arc<int>>)    == sizeof(int*), "one pointer");
static_assert(sizeof(ArcWeak<int>)        == sizeof(int*), "one pointer");
```

Each handle stores a single pointer to the shared allocation.
