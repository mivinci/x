# timer.h — Callback-Style Timer

## Introduction

`timer.h` provides `xpp::Timer`, a move-only RAII wrapper around
`xTimerStartManaged` / `xTimerStop`. It supports both **one-shot** and
**repeating** timers via a callback API, with `stop()` / `start()` for
pause/resume.

The free function `xpp::after(ms)` returns a `Promise<void>`.

| | `xpp::after(ms)` | `xpp::Timer` |
|---|---|---|
| Style | Promise-based (poll/wait) | Callback-based |
| Modes | One-shot only | One-shot + repeating |
| Composition | `.then()`, `.await()` | None (just fires callback) |
| Use case | Delayed computation in a Promise chain | Periodic tasks, heartbeats, simple delayed callbacks |

## API Reference

### Construction

| Expression | Behavior |
|---|---|
| `Timer(ms, cb)` | Repeating: fires every `ms` (timeout = repeat = ms) |
| `Timer(timeout, repeat, cb)` | Explicit: first fire after `timeout`, then every `repeat`. `repeat == 0` = one-shot |

`cb` is a callable with signature `void()`. It is stored by value
(decay-copy) inside a heap-allocated `State`.

### Methods

| Method | Returns | Description |
|---|---|---|
| `stop()` | `void` | Cancel the timer. Idempotent. |
| `start()` | `bool` | Resume after `stop()`. `false` if already active or no live loop. |
| `is_active()` | `bool` | True if timer is currently scheduled. |
| `operator bool()` | `bool` | Equivalent to `is_active()`. |
| `handle()` | `xTimer` | Underlying handle for C interop, or `nullptr`. |

### Lifetime

- **Move-only**: copy is deleted. Move transfers ownership of the
  internal `State`.
- **RAII**: destructor calls `stop()` if the timer is active.
- Construct or restart the timer inside a `WaitScope`. The callback runs on
  that loop's owner thread. A failed registration leaves the timer inactive.
- On the owner thread, `stop()` removes the current registration immediately.
  A remote stop invalidates its ID in the wrapper and requests removal on
  the owner loop. A callback that already started can finish. Keep borrowed
  captures alive through that callback and serialize start, move and destruction.

## Usage Examples

### Repeating timer

```cpp
#include <xpp/panic.h>
#include <xpp/timer.h>

int main() {
    xpp::EventLoop loop;
    if (!loop) return 1;
    xpp::WaitScope scope(loop);
    int ticks = 0;
    xpp::Timer timer(10, [&] {
        if (++ticks == 5) timer.stop();
    });
    if (!timer) return 2;
    loop.run();
    XPP_ASSERT(ticks == 5 && !timer.is_active(), "timer should stop after five ticks");
}
```

### One-shot delayed callback

```cpp
xpp::Timer t(1000, 0, [&]() {
  printf("1 second elapsed\n");
});
```

### Asymmetric repeating (fast first fire, slow subsequent)

```cpp
// First fire at 10ms, then every 5s
xpp::Timer t(10, 5000, [&]() { poll_device(); });
```

### Pause and resume

```cpp
xpp::Timer t(100, [&]() { heartbeat(); });

// ... later, pause ...
t.stop();

// ... even later, resume ...
t.start();  // next fire is 100ms from now (not from when we paused)
```

### Self-stop from callback

```cpp
int n = 0;
xpp::Timer *t_ptr = nullptr;
xpp::Timer t(100, [&]() {
  if (++n >= 3) t_ptr->stop();
});
t_ptr = &t;
```

Calling `stop()` from inside the callback is safe — libx re-arms
repeating timers before invoking the callback, so `xTimerStop` finds
a valid timer in the heap and removes it.

## Notes

### Callback errors

Handle errors in the callback. A timer callback runs on the dispatch stack.
Calling `.await()` there is fatal by default, even for a ready value. Schedule
a task or resolve a waiting promise from the callback.

With [xpp exceptions enabled](promise/error.md#choose-an-exception-mode),
an invalid wait throws `BlockingAwaitError`. A throwing callback stops its current repeating registration. A new
registration started inside the callback keeps its own lifetime. The C++
wrapper saves the first exception for `EventLoop::run()` or the synchronous
`.await()` driving the loop to rethrow after batch cleanup. A runtime
worker or a top-level raw C run logs the exception and can continue.

### No deadline preservation on resume

`stop()` discards the original deadline. `start()` schedules a fresh
timer with the original `timeout_ms` / `repeat_ms`. The next fire is
`timeout_ms` away, regardless of when `stop()` was called.

### Loop-destroy cleanup

Each registration retains the callable through expiry or cancellation.
The managed cancellation hook releases the registration on an explicit
stop or during loop destruction. It clears the stored handle only when the
ID still matches, so a deferred stop can safely arrive after a restart.
A one-shot clears its ID before calling user code. You can restart or
destroy the timer inside that callback.

## Compose a delay with a promise

```cpp
// Promise-based (use for Promise composition):
xpp::after(100).then([]() {
  return compute_result();
}).await();

// Callback-based (use for periodic tasks or simple callbacks):
xpp::Timer t(100, []() {
  heartbeat();
});
```

Use `after(ms)` when you need `.then()` / `.await()` composition. Use
`Timer` when you need a periodic callback or a simple one-shot callback
without Promise overhead.
