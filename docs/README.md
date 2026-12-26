# The Story of the X Project

[中文版](README_CN.md)

## Why This Project Exists

C++11 introduced rvalue references, and with them came **move semantics** — a mechanism that at first glance seems like a performance optimization (avoid copying large objects) but is actually something far more profound. Before move semantics, C++ had two ways to pass a value: copy it, or pass a pointer. Copying is safe but expensive; pointers are cheap but dangerous — nothing in the type system tells you who owns the pointed-to memory, when it will be freed, or whether it's even still valid. This is why C++ codebases are haunted by "who frees this?" and "is this pointer still alive?" — questions that don't exist in garbage-collected languages, and that C++ developers pay for with valgrind sessions, ASan runs, and late-night debugging.

```cpp
// Three ways to pass a buffer to another function:

// 1. Copy — safe, but deep-copies gigabytes of video frame data.
void process_copy(std::vector<uint8_t> buf);  // caller knows buf is copied

// 2. Raw pointer — cheap, but who owns this? Who frees it?
void process_ptr(uint8_t* data, size_t len);  // caller: "is data still valid?"

// 3. Rvalue reference — cheap AND clear. "I'm done with this, it's yours."
void process_move(std::vector<uint8_t>&& buf); // caller: std::move(buf)
                                               // callee: sole owner, RAII cleanup
```

Traditional C++ leans on copies (too expensive for large objects) or pointers
(too ambiguous for ownership). Neither encodes *who holds the value* into the
function signature.

Move semantics bridges this gap. When you `std::move` a value, you're not copying bits — you're transferring **ownership**. The source object is left in a valid-but-unspecified state, and the destination assumes full responsibility. Combined with RAII destructors, move semantics lets you express in the type system: "I am the only one who holds this resource, and when I go out of scope, it gets cleaned up." No reference counting, no garbage collector, no manual `free`.

Rust took this idea and made it the foundation of the language — every value has exactly one owner, the compiler enforces borrowing rules at compile time, and you get memory safety without a runtime. C++ can't match Rust's compiler-level guarantees, but we can get surprisingly close with a library. That's where **libxpp** comes in: a C++11 wrapper that uses move semantics to implement `Own<T>` (single-owner heap allocation), `Box<T>`, `Rc<T>` / `Arc<T>` (shared ownership), `NonNull<T>` (non-null pointer abstraction), and a family of Rust-inspired types like `Option<T>`, `Result<T, E>`, and `Enum<Ts...>`. The goal is to make value semantics, especially move semantics, the default way you write C++ — so your code reads like "I have a value, I move it to you" rather than "here's a pointer, please don't forget to free it."

## Beyond Smart Pointers

Solid value types are necessary but not sufficient. A modern language also needs a good story for **asynchronous I/O**. The C/C++ ecosystem has no shortage of event libraries — libevent, libev, and my personal favorite, libuv — but these are *event notification* libraries, not *async programming* frameworks. They tell you that a socket became readable, but they don't give you the experience you get in Go or Rust: writing sequential-looking code that suspends and resumes across I/O boundaries.

We want to write a socket read once and let callers choose how to use its result. A C++11 caller can attach the next step with `.then()`. A C++20 coroutine can use `co_await` on the same operation. Both need a way to suspend until the socket is ready, resume on the owning loop and propagate the value or error to the caller. The same operations should also compose with a timer for a timeout or with another read for concurrent progress.

A natural question: why not just use Boost.Asio? Asio is the most mature async library in the C++ ecosystem, but it was designed before C++11 was widespread. It's built on a callback chain and `io_service` scheduling model where the type system plays a minimal role and error handling is almost entirely `error_code`. Coroutine support was retrofitted with macros and templates — it wasn't designed in from the start. We wanted an async stack where type safety, move semantics, and multiple await styles are first-class citizens from day one.

## The Promise\<T\> Abstraction

Rust's `Future` trait is the blueprint: an async operation is a state machine that, when polled, either returns `Poll::Ready(value)` or `Poll::Pending` and registers a waker to be called when progress can be made. The executor drives the state machine by calling `poll()` in a loop until the future completes.

C++ doesn't have this trait as a language feature, but it gives us the tools to build it. Our `Promise<T>` is a concrete template with the polling interface `poll(context) → Option<T>` — the context carries a cloneable `PromiseWaker` and the parking policy. It holds a type-erased node (coroutine frame, adapter, or chain), but from the user's perspective, `Promise<T>` is always fully typed and the compiler checks every call site.

Both a chain and a coroutine poll their current input with the caller's waker. When the input becomes ready, the chain invokes its callback or the coroutine resumes at the `co_await` expression. A default `Runtime` drives one event loop on the calling thread. `Runtime(2)` starts two workers, each with its own loop. An `Executor` submits tasks to a specific loop. See [Executors and tasks](libxpp/promise/executor.md).

## How to Use It

An asynchronous library function returns a single `Promise<T>` type. Both programs below use the same `fetch_value()`, the same `compute()` signature and the same calling code. Only the body of `compute()` changes.

### C++11 with `.then()`

```cpp
#include <cassert>

#include <xpp/promise.h>
#include <xpp/runtime.h>

xpp::Promise<int> fetch_value() {
    return xpp::after(1).then([] { return 21; });
}

xpp::Promise<int> compute(xpp::Promise<int> input) {
    return input.then([](int x) { return x * 2; });
}

int main() {
    xpp::Runtime runtime;
    int result = runtime.block_on([] { return compute(fetch_value()); });
    assert(result == 42);
}
```

`.then()` consumes the input promise. The callback runs when the input is ready. It can return a value of type `U` or the next `Promise<U>`. The caller gets a `Promise<U>` in either case.

### C++20 with `co_await`

```cpp
#include <cassert>
#include <utility>

#include <xpp/promise.h>
#include <xpp/runtime.h>

xpp::Promise<int> fetch_value() {
    return xpp::after(1).then([] { return 21; });
}

xpp::Promise<int> compute(xpp::Promise<int> input) {
    int x = co_await std::move(input);
    co_return x * 2;
}

int main() {
    xpp::Runtime runtime;
    int result = runtime.block_on([] { return compute(fetch_value()); });
    assert(result == 42);
}
```

`std::move(input)` transfers the named promise to the awaiter. A coroutine can await a chain, and a chain can continue from a coroutine's return value. Both use the caller's poll and wake mechanism. Use `spawn` when the operation needs its own task.

### Synchronous entry points and fibers

In both programs, `main()` passes a function to `runtime.block_on`. The runtime calls it on the loop and drives the returned promise to completion. Calling `.await()` in an ordinary task, continuation, event callback, worker function or coroutine throws `xpp::BlockingAwaitError` before the first poll, even for an immediately ready value. A named promise remains available to a valid caller. See [Waiting for a promise](libxpp/promise/await.md).

With `XPP_FIBER` enabled, `xpp::fiber()` starts immediately on a separate stack. A pending `.await()` suspends that fiber and returns control to its resumer. The owner loop resumes the stack when the producer wakes it.

```cpp
#include <cassert>

#include <xpp/fiber.h>
#include <xpp/runtime.h>

int main() {
    xpp::Runtime runtime;
    int result = runtime.block_on([] {
        return xpp::fiber([] {
            int a = xpp::after(1).then([] { return 20; }).await();
            int b = xpp::after(1).then([] { return 22; }).await();
            return a + b;
        });
    });
    assert(result == 42);
}
```

## Building the Async Stack

With `Promise<T>` as our foundation, we can build the same async modules that Rust developers reach for:

- **I/O utilities**: `BufReader`/`BufWriter` for efficient buffered I/O, `io::copy()` and `io::read_all()` for common patterns, `Duplex`/`Simplex` for in-process communication
- **Network**: `TcpStream` for async TCP, `TcpListener` for accepting connections, `UdpSocket`, DNS resolution, TLS with OpenSSL or mbedTLS
- **FileSystem**: async `File` with cursor tracking, `stat`, directory operations
- **Channels**: `oneshot` (single-value), `mpsc` (bounded and unbounded), `broadcast` (multi-consumer with lag detection), `watch` (version-tracked latest value), plus `Notify` for bare signal coordination

We deliberately align our API with both the STL (naming conventions, iterator patterns) and Tokio (channel semantics, async method signatures, error types). A Rust developer should recognize `mpsc::channel::<T>(cap)`; a C++ developer should find `rx.recv()` and `tx.send(v)` familiar. This dual alignment is a design constraint, not an afterthought.

## The Foundation: libx

All of this runs on top of **libx**, a C99 library that provides the event loop, non-blocking I/O, timers, lock-free queue primitives and cross-platform stackful fibers. The C API reports completion through callbacks. **libxpp** wraps those operations in typed, move-only promises that callers can compose with `.then()` and `co_await`.

## Into the Design

If you want to dive into the details behind each piece:

- **[Type System](libxpp/smart-pointers/)** — how `Own<T>`, `Box<T>`, `Rc<T>`, `Arc<T>`, and `NonNull<T>` implement Rust-style ownership in a library, and where the limits are compared to a compiler-enforced borrow checker.
- **[Promise Model](libxpp/promise/)** — how `.then()` and `co_await` share a poll-and-waker state machine, how errors and cancellation propagate, and where synchronous `.await()` is allowed.
- **[Async I/O](libxpp/io/)** — the layering from raw `AsyncFd` up through `BufReader`/`BufWriter` to type-safe `TcpStream` and `File`, plus utilities like `io::copy` and in-process `Duplex`/`Simplex` pipes.
- **[Channels](libxpp/channels/)** — the full Tokio-aligned suite: `oneshot`, `mpsc` (bounded via lock-free ring buffer, unbounded via lock-free linked list), `broadcast` with lag recovery, `watch` with version-tracked "seen" semantics, and `Notify` as a reusable wake primitive.
- **[Threading Model](libxpp/promise/executor.md)** — `spawn` distributes work across a runtime's pool and `spawn_local` pins a task to the current loop. Use [`Arc<T>` and `sys::Mutex<T>`](libxpp/smart-pointers/shared.md) to share mutable state across threads. Tasks can wait asynchronously on [channels](libxpp/channels/) and [semaphores](libxpp/promise/tasks.md).
- **[Network](libxpp/net/)** — async TCP, UDP, DNS, and TLS, all built on the same `Promise<T>` foundation.
- **[Filesystem](libxpp/fs.md)** — async file I/O with cursor tracking, `stat`, and directory operations.
- **[Tracing and structured logging](libxpp/tracing.md)** — typed events, scoped spans, bounded asynchronous outputs, metrics, sampling and Perfetto traces.
- **[Timers and timeouts](libxpp/promise/timers.md)** — use `after()` for a delay and `race()` to set a deadline.

The design philosophy throughout is the same: leverage what C++ gives us (move semantics, RAII, coroutine code generation) to build an async experience that feels like Rust with Tokio, still runs on a C foundation, and fits into existing C++ codebases without requiring a language fork or a custom compiler.

---

An application can migrate one function at a time from a C++11 chain to a C++20 coroutine. The function still returns `Promise<T>`, so its callers can keep their existing code.
