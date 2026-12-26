# Once

Include `<xpp/sync/once.h>`. Use `xpp::sync::Once<>` (also spelled `Once<void>`) to record successful setup. Use `xpp::sync::Once<T>` to share the initialized value. Copies and pending calls share one initialization state. Each default construction starts an independent one.

| Operation | What `fn()` returns | What the caller gets |
| --- | --- | --- |
| `Once<>::call_once(fn)` | `Promise<void>` | `Promise<void>` |
| `Once<T>::get()` | — | `Option<Arc<const T>>` |
| `Once<T>::get_or_init(fn)` | `Promise<T>` | `Promise<Arc<const T>>` |
| `Once<T>::get_or_try_init(fn)` | `Promise<Result<T, E>>` | `Promise<Result<Arc<const T>, E>>` |

## Share setup in C++11

The first call polled starts its initializer and drives the returned promise. Other calls wait in registration order, each with its own initializer. Create the operation inside `fn` so it starts only when that caller gets a turn. Here two calls share one timer.

```cpp
#include <xpp/event.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/sync/once.h>

int main() {
  xpp::EventLoop    loop;
  xpp::WaitScope    scope(loop);
  xpp::sync::Once<> setup;

  int  starts = 0;
  auto start  = [&starts]() -> xpp::Promise<void> {
    ++starts;
    return xpp::after(1);
  };
  xpp::all(setup.call_once(start), setup.call_once(start)).await();
  XPP_ASSERT(starts == 1, "expected one shared initialization");
}
```

Release any lock the initializer may need before waiting. An initializer that waits for its own `Once` to complete will deadlock.

## Retry a failed load in C++11

`get()` reads synchronously. It returns `None` before publication, including while an attempt is running. If `get_or_try_init` returns an error, another caller can try again. Here a missing configuration file leads to a default configuration.

```cpp
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/sync/once.h>

struct Config {
  int port;
};

enum class LoadError {
  Missing,
};

xpp::Promise<xpp::Result<Config, LoadError>> load_config() {
  return xpp::resolve(xpp::Result<Config, LoadError>(xpp::err, LoadError::Missing));
}

int main() {
  xpp::sync::Once<Config> config;
  auto                    result = config.get_or_try_init(load_config).await();
  XPP_ASSERT(result.is_err() && result.unwrap_err() == LoadError::Missing, "expected missing file");
  XPP_ASSERT(!config.get(), "failed initialization should leave the cache empty");

  auto fallback = config.get_or_init([] { return xpp::resolve(Config{8080}); }).await();
  auto cached   = config.get();
  XPP_ASSERT(cached.as_deref() == fallback.get(), "expected the same cached configuration");
  XPP_ASSERT(fallback->port == 8080, "unexpected fallback port");
}
```

Every successful read owns an `xpp::Arc<const T>` pointing to the same value. Keep the handle across suspension and take references from it when needed. If a `.then()` callback returns a child promise, give the child a copy of the handle or an owned field such as `port`. The value lives as long as any owner keeps it.

## Failure and cancellation

- A successful attempt publishes once and wakes all waiters. Waiting and future callers use that result and skip their own initializers. Cancellation after publication preserves the result.
- An error or exception reaches only the caller that ran the initializer. On failure or cancellation before publication, `Once` destroys the child promise, then reserves the next attempt for the oldest waiter. That caller runs its own `fn`. With an empty queue, the next call polled can try.
- Dropping a queued call removes it. Cancelling the selected successor before it resumes passes the turn to the next waiter.

Make side effects safe to repeat. For example, a [timeout](../promise/timers.md#apply-a-timeout) can drop the initialization promise while work already running on another thread still finishes. The next attempt can start while that work is in progress.
