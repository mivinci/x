# fiber.h — Cross-Platform Lightweight Fibers

## Introduction

`fiber.h` provides a minimal C API for user-space cooperative multitasking — stackful coroutines (fibers) with their own call stack. Designed to integrate with `xEventLoop`: a fiber suspends itself, the event loop drives I/O, and the waker switches the fiber back in.

Modeled after the Windows Fiber API (`CreateFiber` / `SwitchToFiber`), but unified across Unix (`mmap` + `swapcontext` + `makecontext`/`setcontext`) and Windows (`CreateFiberEx` / `SwitchToFiber` / `DeleteFiber`).

## Design Philosophy

1. **Cooperative scheduling** — Fibers yield voluntarily via `xFiberSwitch()` or `xFiberYield()`. The caller decides when each fiber runs.

2. **Independent Stacks** — Each fiber gets its own stack with a guard page (`PROT_NONE` on Unix, OS-managed on Windows). Stack overflow triggers `SIGSEGV` / access violation deterministically instead of corrupting adjacent memory.

3. **Thread-Local** — All operations are single-threaded per fiber set. `xFiberSwitch()` must only switch between fibers on the same thread. The TLS slot (`tl_fiber`) isolates independent fiber sets across threads with zero synchronization.

4. **API Parity** — The public API has identical signatures and semantics on Unix and Windows. Platform differences are confined to the implementation files (`fiber.c` / `fiber_win.c`).

5. **Parent and resumer** — A fiber records its creator at construction. `xFiberYield()` switches to that parent, falling back to the main fiber. The parent must be alive. A scheduler that can resume the fiber from a different stack should record the actual resumer at each switch.

## Architecture

```
                    ┌─────────────┐
                    │ xFiberMain  │  ← Convert thread, get main fiber
                    └──────┬──────┘
                           │ (parent = NULL)
         ┌─────────────────┼─────────────────┐
         │                 │                 │
  ┌──────▼───────┐  ┌──────▼───────┐  ┌──────▼───────┐
  │  Fiber A     │  │  Fiber B     │  │  Fiber C     │
  │  (64 KiB)    │  │  (64 KiB)    │  │  (128 KiB)   │
  │  parent=main │  │  parent=main │  │  parent=A    │
  └──────────────┘  └──────────────┘  └──────────────┘

                                     Fiber C's parent = A:
                                     xFiberYield() in C → resumes A

xFiberSwitch(A):  main → A → main
xFiberSwitch(B):  main → B → main
xFiberYield() in C: C → A (skips main)
A spawns C: A → C → A (C's yield goes back to A)

All fibers share one thread. Only one fiber runs at a time.
```

### Stack Layout (Unix)

```
High addr
┌──────────────────────────┐
│  usable stack (RW)       │  ← sp starts here, grows downward
│  default 64 KiB          │
├──────────────────────────┤  ← stack_base
│  guard page (PROT_NONE)  │  ← touch → SIGSEGV
└──────────────────────────┘  ← stack (mmap return)
Low addr
```

## API Reference

### Types

| Type | Description |
| --- | --- |
| `xFiber` | Opaque handle. Represents either a main fiber (thread) or a child fiber. |
| `xFiberProc` | `typedef void (*xFiberProc)(void *arg)`. Fiber entry point. |

### Functions

| Function | Signature | Description |
| --- | --- | --- |
| `xFiberMain` | `xFiber xFiberMain(void)` | Idempotently obtain the thread's main fiber. Its descriptor lives in thread-local storage until thread exit. |
| `xFiberCreate` | `xFiber xFiberCreate(size_t stack_size, xFiberProc proc, void *arg)` | Create a fiber on a new stack. Does NOT start execution. Returns `NULL` on failure. Also records the current fiber as `parent` for `xFiberYield()`. |
| `xFiberDestroy` | `void xFiberDestroy(xFiber fiber)` | Free a finished child and its stack. Ignores `NULL`, the main fiber and the currently executing fiber. |
| `xFiberSwitch` | `void xFiberSwitch(xFiber target)` | Suspend current fiber, resume `target`. Implicitly calls `xFiberMain()` if needed. |
| `xFiberYield` | `void xFiberYield(void)` | Suspend the current child and switch to its parent or main. |
| `xFiberCurrent` | `xFiber xFiberCurrent(void)` | Return the currently executing fiber, or `NULL` if unconverted. |
| `xFiberProcArg` | `void *xFiberProcArg(xFiber fiber)` | Return the argument passed at creation, or `NULL` for main. |

### Lifecycle

```
xFiberMain()    → main fiber handle
xFiberCreate()  → child fiber (stack allocated, not started; parent = current)
xFiberSwitch()  → start / yield / resume (target can be any fiber)
xFiberYield()   → suspend current, resume parent (no target needed)
xFiberDestroy() → free stack, free descriptor

At the last yield, switch back to the parent or another live fiber.
The caller destroys the suspended child. Returning from the C entry
function calls abort() on both Unix and Windows.

Nested fibers:
  main → fiber A → fiber B
  B calls xFiberYield() → resumes A (B's parent)
  A calls xFiberYield() → resumes main (A's parent)
  xFiberSwitch() can still jump to any fiber, bypassing the parent chain.
```

## Usage Examples

### Basic Round Trip

```c
#include <assert.h>
#include <stdbool.h>
#include <x/base/fiber.h>

static bool visited = false;

static void my_proc(void *arg) {
    xFiber *main = (xFiber *)arg;
    visited = true;
    xFiberSwitch(*main);  /* yield back to caller */
}

int main(void) {
    xFiber main = xFiberMain();
    xFiber child = xFiberCreate(0, my_proc, &main);
    assert(child != NULL);

    xFiberSwitch(child);
    assert(visited);

    xFiberDestroy(child);
    return 0;
}
```

### Multiple Yields (Generator Pattern)

The caller owns the counter and resumes the child once per value. After the last value, it destroys the child while the child is suspended in `xFiberSwitch()`.

```c
#include <assert.h>
#include <x/base/fiber.h>

struct Counter {
    xFiber resumer;
    int value;
};

static void counter_proc(void *arg) {
    struct Counter *counter = (struct Counter *)arg;
    for (;;) {
        ++counter->value;
        xFiberSwitch(counter->resumer);
    }
}

int main(void) {
    struct Counter counter = {xFiberMain(), 0};
    if (!counter.resumer) return 1;
    xFiber fiber = xFiberCreate(0, counter_proc, &counter);
    if (!fiber) return 1;
    for (int i = 1; i <= 5; ++i) {
        xFiberSwitch(fiber);
        assert(counter.value == i);
    }
    xFiberDestroy(fiber);
    return 0;
}
```

### Fiber Chaining

```c
#include <assert.h>
#include <x/base/fiber.h>

/* Fiber A spawns Fiber B, B yields back to A via xFiberYield(). */
static void proc_b(void *arg) {
    int *val = (int *)arg;
    *val = 42;
    xFiberYield();  /* resume parent (A) */
}

static void proc_a(void *arg) {
    int *done = (int *)arg;
    int result = 0;
    xFiber b = xFiberCreate(0, proc_b, &result); /* b.parent = A */
    if (b) {
        xFiberSwitch(b);
        assert(result == 42);
        xFiberDestroy(b);
        *done = 1;
    }
    xFiberYield();          /* resume main */
}

int main(void) {
    int done = 0;
    xFiber a = xFiberCreate(0, proc_a, &done);
    if (!a) return 1;
    xFiberSwitch(a);
    xFiberDestroy(a);
    return !done;
}
```

### Yield Without Knowing Parent

`xFiberYield()` switches to the creator when the child has a parent and to the main fiber otherwise. If a different fiber drives the child, use `xFiberSwitch(resumer)` to return directly to that driver.

```c
#include <x/base/fiber.h>

static void worker(void *arg) {
    int *counter = (int *)arg;
    for (int i = 0; i < 10; i++) {
        (*counter)++;
        xFiberYield();
    }
}

int main(void) {
    int counter = 0;
    xFiber child = xFiberCreate(0, worker, &counter);
    if (!child) return 1;
    for (int i = 0; i < 10; ++i) xFiberSwitch(child);
    xFiberDestroy(child);
    return counter != 10;
}
```

## Platform Notes

### Unix (Linux / macOS / BSD)

| Aspect | Detail |
| --- | --- |
| Stack allocation | `mmap(MAP_PRIVATE | MAP_ANONYMOUS)` |
| Guard page | `mprotect(PROT_NONE)` on the bottom page |
| First entry | `makecontext` prepares the trampoline and `swapcontext` enters it |
| Yield / resume | `swapcontext` (atomically saves current ucontext and restores target; POSIX-blessed for cross-stack switching) |
| macOS arm64 note | `makecontext` variadic args cannot pass 64-bit pointers — trampoline reads `proc`/`proc_arg` from the fiber descriptor via TLS |

### Windows

| Aspect | Detail |
| --- | --- |
| Stack allocation | `CreateFiberEx` with `FIBER_FLAG_FLOAT_SWITCH` (preserves FPU/SSE/AVX) |
| Guard page | OS-managed via `VirtualAlloc` |
| First entry | `SwitchToFiber` enters the trampoline automatically |
| Yield / resume | `SwitchToFiber` |

## Architecture Integration

### With xEventLoop

The fiber API is designed to integrate with `xEventLoop` for async I/O:

```
Promise::await() polls a pending operation inside xpp::fiber
  → xFiberSwitch(resumer) returns to the stack that entered this fiber
  → a producer resolves the promise and queues a wake on its owner loop
  → the scheduler records the new resumer and calls xFiberSwitch(fiber)
  → the suspended await polls again
```

The C++ scheduler retains parked fibers and unwinds them on the owner thread during shutdown. See [Waiting for a promise](../../libxpp/promise/await.md).

### Thread Safety

- `xFiberSwitch()`: **Single-thread only** — must switch between fibers on the same thread
- `xFiberCreate()` / `xFiberDestroy()`: **Single-thread** — operates on the calling thread's fiber set
- `xFiberCurrent()`: **Thread-safe** — returns the calling thread's fiber
- `xFiberMain()`: **Thread-safe** — idempotent per thread

## Diagnostics

| Condition | Behavior |
| --- | --- |
| `xFiberSwitch(NULL)` | Silent no-op (returns immediately) |
| `xFiberDestroy(current_fiber)` | Silent no-op (returns immediately) |
| Fiber proc returns without switching | `abort()` — fibers are a deterministic system and undefined transitions must fail hard |
| `xFiberCreate` allocation failure | Returns `NULL` |
| `xFiberYield` from main thread | Silent no-op |
| `xFiberYield` from root fiber (parent = NULL) | Switches to main fiber |

## See Also

- `event.h` — Event loop that drives fibers
- `promise.h` (libxpp) — `await()` integrates with fibers for non-blocking I/O
- `fiber.h` (libxpp) — `xpp::fiber()` high-level API built on top of this module
