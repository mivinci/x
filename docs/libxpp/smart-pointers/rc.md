# rc.h / weak.h — Single-Threaded Reference Counting

## Introduction

`rc.h` provides `Rc<T, Allocator>`, a non-null shared-owning reference-counted handle to a heap-allocated `T`. `weak.h` provides `Weak<T, Allocator>`, a non-owning observer that does not keep `T` alive. Together they form a single-threaded ownership system with explicit cycle-breaking — the same design as Rust's `std::rc::Rc<T, Allocator>` + `std::rc::Weak<T, Allocator>`.

Key properties:

| Property | Value |
|---|---|
| `sizeof(Rc<T, Allocator>)` | `sizeof(T*)` (any `A` — Allocator lives in RcInner, not Rc) |
| `sizeof(Option<Rc<T, Allocator>>)` | `sizeof(T*)` (niche: nullptr = None) |
| `sizeof(Weak<T, Allocator>)` | `sizeof(T*)` |
| Allocation | 1× per `make()` (inner block = counts + T + Allocator) |
| Thread safety | Single-thread only (use `Arc<T, Allocator>` for cross-thread) |
| Default Allocator | `GlobalAllocator` (empty → EBO → zero overhead) |

Rc is **co-located but NOT intrusive**: `T` does not need to inherit from anything. A single `Rc<T, Allocator>::make(args...)` call allocates an `RcInner<T, Allocator>` block that carries the strong count, weak count, the value, and the allocator instance side by side — warm cache lines and one `free` when the last observer leaves. See [Allocator](../allocator.md) for the allocator protocol.

## Architecture

```mermaid
graph TD
    subgraph "Construction"
        MAKE["Rc&lt;T&gt;::make(args)"]
        INNER["RcInner&lt;T&gt; — heap (strong=1, weak=1, value)"]
        MAKE --> |"single ::operator new"| INNER
    end

    subgraph "Ownership"
        RC["Rc&lt;T&gt; — sizeof = T*"]
        RC2["Rc&lt;T&gt; (clone) — strong += 1"]
        W["Weak&lt;T&gt; — weak += 1"]
        INNER --> RC
        RC --> |"copy / Rc::clone"| RC2
        INNER --> W
    end

    subgraph "Drop Path"
        DROP_STRONG["Rc destroyed → strong -= 1"]
        DROP_T["strong == 0 → ~T() → weak -= 1"]
        DROP_WEAK["Weak destroyed → weak -= 1"]
        FREE["weak == 0 → ::operator delete(inner)"]
        DROP_STRONG --> DROP_T
        DROP_T --> |"weak -= 1"| FREE
        DROP_WEAK --> FREE
    end

    subgraph "Upgrade"
        UPGRADE["weak.upgrade()"]
        NONE["None (strong == 0)"]
        SOME["Some(Rc) (strong += 1)"]
        UPGRADE --> |"strong == 0"| NONE
        UPGRADE --> |"strong > 0"| SOME
    end
```

### Reference-Count Layout (matches Rust)

```
strong = number of Rc<T> handles
weak   = number of Weak<T> handles + 1  (the +1 represents "the set of all live Rcs")
```

When the last Rc drops:
1. `strong` hits 0 → destroy `T` in place
2. Decrement `weak` (this is the "+1 for all strongs" unwinding)
3. If `weak` now hits 0 → free the inner block

This two-stage teardown means `Weak::upgrade()` can safely read `strong` even after every visible Rc is gone — the inner memory outlives `T`.

## API Reference

### Rc\<T\>

| Category | Signature | Description |
|---|---|---|
| **Construct** | `Rc<T>::make(args...)` | Single allocation: inner + T. strong=1, weak=1. |
| **Copy** | `Rc(const Rc&)` | +1 strong (implicit on copy) |
| **Move** | `Rc(Rc&&)` | Zero count change; source invalidated |
| **Covariant copy** | `Rc<Base>(const Rc<Derived>&)` | Same inner, +1 strong |
| **Covariant move** | `Rc<Base>(Rc<Derived>&&)` | Same inner, no count change |
| **Clone (member)** | `r.clone()` | Explicit +1, returns new Rc |
| **Clone (static)** | `Rc<T>::clone(r)` | Rust-style explicit +1 |
| **Downgrade** | `Rc<T>::downgrade(r)` → `Weak<T>` | Creates observer; `weak += 1` |
| **Deref** | `*r`, `r->field`, `r.get()` → `T&`, `T*` | Direct access through the inner |
| **Counts** | `r.strong_count()`, `r.weak_count()` | Debug/instrumentation (do not branch on) |
| **Swap** | `r.swap(other)`, `swap(r1, r2)` | Exchange inners |

`Rc<T>` has **no default constructor** — it is always non-null when valid.

### Weak\<T\>

| Category | Signature | Description |
|---|---|---|
| **Default** | `Weak()` | Null weak (no inner observed) |
| **From Rc** | `Weak(const Rc<T>&)` | Observe; `weak += 1` |
| **Copy / Move** | standard | Copy bumps weak; move doesn't |
| **Upgrade** | `w.upgrade()` → `Option<Rc<T>>` | Some if strong>0, else None |
| **Counts** | `w.strong_count()`, `w.weak_count()` | Debug only |
| **Expired** | `w.is_expired()` | True if strong==0 or null |
| **Swap** | `w.swap(other)`, `swap(w1, w2)` | Exchange inners |

### Option\<Rc\<T\>\> Specialization

A full specialization of `Option<Rc<T>>` at `sizeof(T*)` via the niche (nullptr = None):

| Category | Signature | Description |
|---|---|---|
| **From Rc** | `Option(const Rc<T>&)`, `Option(Rc<T>&&)` | Some, +1 strong or move |
| **Unwrap** | `opt.unwrap()` → `Rc<T>` (rvalue) | Takes ownership; panics on None |
| **Take** | `opt.take()` → `Rc<T>` | Moves value out, leaves None |
| **Check** | `is_some()`, `is_none()`, `operator bool` | Standard Option interface |

## Usage Examples

These snippets use `<utility>`, `<xpp/option.h>`, `<xpp/panic.h>`, `<xpp/rc.h>`,
`<xpp/string.h>`, `<xpp/vec.h>` and `<xpp/weak.h>`. Types from `xpp` are qualified explicitly with
`xpp::`.

### Basic lifecycle

```cpp
auto r1 = xpp::Rc<xpp::String>::make(xpp::String::from_utf8("hello").unwrap());
XPP_ASSERT(r1.strong_count() == 1, "a new Rc should have one owner");

{
    auto r2 = r1;                    // copy — strong += 1
    XPP_ASSERT(r1.strong_count() == 2, "copying an Rc should add an owner");
    XPP_ASSERT(*r2 == "hello", "the copy should read the same string");
}                                    // r2 dropped — strong -= 1

XPP_ASSERT(r1.strong_count() == 1, "r1 should be the sole owner again");
```

### Covariant upcast

```cpp
struct Base { virtual ~Base() = default; };
struct Derived : Base {};

xpp::Rc<Derived> derived = xpp::Rc<Derived>::make();
xpp::Rc<Base>    base    = derived;               // implicit covariant copy
// Both point at the same inner, strong == 2.
```

### Option\<Rc\<T\>\> niche

```cpp
xpp::Option<xpp::Rc<int>> opt = xpp::Rc<int>::make(42);  // Some
XPP_ASSERT(opt.is_some(), "expected an Rc in the option");

xpp::Rc<int> taken = std::move(opt).unwrap();            // Move out
XPP_ASSERT(opt.is_none(), "moving out the Rc should leave None");

static_assert(sizeof(xpp::Option<xpp::Rc<int>>) == sizeof(int*), "niche check");
```

### Tree with cycle-free back-edges (Rc + Weak)

```cpp
struct Node {
    xpp::Weak<Node>          parent;               // weak — does NOT keep parent alive
    xpp::Vec<xpp::Rc<Node>>  children;             // strong — owns children
};

xpp::Rc<Node> root  = xpp::Rc<Node>::make();
xpp::Rc<Node> child = xpp::Rc<Node>::make();

root->children.push(child.clone());
child->parent = xpp::Rc<Node>::downgrade(root);   // weak += 1, strong unchanged

// Walk up:
if (auto p = child->parent.upgrade()) {
    XPP_ASSERT(p.as_deref()->children.size() == 1, "the parent should have one child");
}

// When root goes out of scope:
//   root's strong → 0 → T destroyed
//   root's Vec destroyed → child Rc dropped
//   child's strong → 0 → T destroyed → Weak::parent dtor → weak -= 1
//   weak → 0 → inner freed
// No leak. ✓
```

### Observer pattern

```cpp
struct Observer {
    int events = 0;
    void on_event() { ++events; }
};

class Subject {
    xpp::Vec<xpp::Weak<Observer>> m_observers;       // weak — doesn't own

public:
    void attach(const xpp::Rc<Observer>& obs) {
        m_observers.push(xpp::Weak<Observer>(obs));
    }

    void notify() {
        for (auto& w : m_observers) {
            if (auto obs = w.upgrade()) {
                obs.as_deref()->on_event();
            }
            // expired entries naturally skipped; lazy cleanup possible
        }
    }
};
```

## Comparison

| Feature | xpp::Rc\<T\> | std::shared_ptr\<T\> | Rust Rc\<T\> |
|---|---|---|---|
| sizeof | `sizeof(T*)` | 2× ptr (ptr + ctrl) | `sizeof(T*)` |
| Allocation | 1× per make | Constructor from ptr: 2×; make_shared: 1× | 1× per Rc::new |
| Thread-safe | No (plain size_t) | Yes (atomic) | No |
| Non-null by default | Yes (no default ctor) | No (default → null) | Yes (Rc::new → non-null) |
| Niche Option | Yes (Option<Rc<T>> = ptr) | No | Yes (Option<Rc<T>> = ptr) |
| Weak observer | Weak<T> | weak_ptr<T> | Weak<T> |
| Cycle-breaking | Explicit via Weak | Explicit via weak_ptr | Explicit via Weak |
| Custom allocator | Yes (`Allocator` template param, in RcInner) | Yes (`std::pmr`, type-erased in ctrl block) | Yes (`A: Allocator`, in RcBox) |
| Allocator overhead | 0 bytes when empty (EBO) | 1 vtable ptr (always) | 0 bytes when ZST |
| Deallocation | `~T()` + `alloc.deallocate()` | `deleter(ptr)` (single call) | `drop` + `dealloc` |
| Covariant | `Rc<Derived, A>` → `Rc<Base, A>` (same A) | converting ctor (implicit) | Via trait objects only |

## Implementation Notes

### Inner block layout

```cpp
// Layout for a stateful allocator
template <class T, class Allocator> struct RcInner {
    size_t strong;   // number of Rc<T, Allocator> handles
    size_t weak;     // number of Weak<T, Allocator> + 1 (the +1 represents all live Rcs)
    T      value;    // co-located — warm cache
    Allocator alloc;
};
```

`Rc<T, Allocator>` and `Weak<T, Allocator>` point to the same control block. A single allocation holds both counts, the value, the allocator and any [alignment padding](../allocator.md#globalallocator). Each handle occupies one pointer. When the last weak reference drops, the implementation moves the allocator out before freeing the block.

### Two-stage destruction

```
Rc drop path:
  rc_dec_strong(inner):
    if --strong == 0:
      inner->value.~T()                    // ① destroy T
      rc_dec_weak_and_maybe_dealloc(inner) // ② drop the "+1 for all strongs"
      
Weak drop path:
  rc_dec_weak_and_maybe_dealloc(inner):
    if --weak == 0:
      move out the allocator
      alloc.deallocate(inner, layout)      // ③ free inner block
```

Steps ② and ③ are the same function. When no Weak ever existed, `weak` goes from 1→0 in the same call as ②, so the inner is freed immediately — no dangling empty block.

### weak_count convention

`Rc::weak_count()` returns `inner->weak - 1` — excludes the implicit +1. When only Rcs exist (no Weak), this reads 0, matching Rust's `Rc::weak_count()`. `Weak::weak_count()` uses the same formula when `strong > 0`, otherwise returns `inner->weak` (the +1 was already unwound when the last Rc dropped).

### Option\<Rc\<T\>\> niche

The specialization stores a raw `RcInner<T>*` directly, with `nullptr` encoding `None`. Both `Option<Rc<T>>` and `Rc<T>` are `friend class` of each other so the specialization can access the private raw-pointer constructor and the `unwrap()` fast path avoids double-counting.

### Why "Rc" not "Ref"

`Ref` is overloaded across C++ libraries (WebKit's `WTF::Ref` is intrusive; Qt's `QRef` is different again). The `Rc` spelling makes it unambiguous that this follows Rust's non-intrusive, co-located design — recognizable even without reading the header.
