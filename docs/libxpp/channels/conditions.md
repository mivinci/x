# Condvar

Use `xpp::sync::Condvar<T>` to wait for a condition on the value protected by a [mutex](locks.md). Each call to `mutex.condvar(predicate)` creates an independent condition. Copies of a condition share its predicate and queue.

`wait()` returns `xpp::Promise<xpp::sync::Mutex<T>::Guard>`. It acquires the mutex itself, so release any guard on that mutex before waiting. On success the predicate holds and the caller has exclusive access. Writers update the value and release the guard. Unlocking checks the conditions automatically.

## Take an item or observe closure in C++11

Include `<xpp/sync/mutex.h>`, which also includes `<xpp/sync/condvar.h>`. One item lets one consumer proceed. Closing the store lets every consumer check for remaining items. A consumer returns `false` when the store is closed and empty.

```cpp
#include <utility>

#include <xpp/event.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/sync/mutex.h>
#include <xpp/tuple.h>

struct Stock {
  unsigned items;
  bool     closed;
};

int main() {
  xpp::EventLoop          loop;
  xpp::WaitScope          scope(loop);
  xpp::sync::Mutex<Stock> stock(Stock{0, false});

  auto ready = stock.condvar([](const Stock &s) noexcept -> xpp::sync::Wake {
    if (s.closed) return xpp::sync::Wake::All;
    return s.items ? xpp::sync::Wake::One : xpp::sync::Wake::None;
  });
  auto take  = [](xpp::sync::Mutex<Stock>::Guard s) -> bool {
    if (!s->items) return false;
    --s->items;
    return true;
  };

  auto put   = stock.with_lock([](Stock &s) { ++s.items; });
  auto first = xpp::all(ready.wait().then(take), std::move(put)).await();
  XPP_ASSERT(xpp::get<0>(first), "the first consumer should get the item");

  auto close = stock.with_lock([](Stock &s) { s.closed = true; });
  auto rest  = xpp::all(ready.wait().then(take), ready.wait().then(take), std::move(close)).await();
  XPP_ASSERT(!xpp::get<0>(rest) && !xpp::get<1>(rest), "both consumers should see closure");
}
```

Run `take` inside each branch. [`xpp::all`](../promise/combinators.md) keeps each completed result until every branch finishes. Returning the guard from one branch would keep the mutex locked while the other consumer waits for it.

## Choose a predicate

Use a lambda with a `const T&` parameter and a `const noexcept` call operator. Return exactly `bool` or `xpp::sync::Wake`. The predicate runs synchronously under exclusive access, including during guard destruction. Keep it short, read-only and free of calls that can throw, suspend or reacquire the lock.

| Predicate result | While checking `wait()` under the lock | On guard release |
| --- | --- | --- |
| `false` or `Wake::None` | Register, release the lock and sleep | Leave the waiters asleep |
| `true` or `Wake::One` | Return the guard | Select the oldest sleeper unless a previous `One` is still pending |
| `Wake::All` | Return the guard | Select all current sleepers, even with a single wake in progress |

Read only the protected value and immutable settings captured by value, such as a minimum count. Put adjustable settings in `T` so changing them triggers a check on unlock. Reading external state through a reference, `this` or an atomic can leave a waiter asleep when that state changes. The template checks the signature. The optional `xpp-check` tool also checks the lambda's captures and body.

## Wake order and cancellation

The first poll requests the mutex. If the predicate fails, the wait registers before releasing the mutex. Unlocking evaluates the predicate once per condition with sleepers. A selected waiter joins the mutex FIFO and checks again after acquiring the lock. An earlier owner may have taken the item, in which case the waiter goes back to sleep.

Only one `Wake::One` selection per condition can be waiting to recheck. If the store closes in the meantime, `Wake::All` selects the rest immediately. They reacquire the mutex one at a time.

Dropping a pending wait removes it from its queue and returns any reserved lock. If the selected waiter for `Wake::One` is cancelled while the condition still holds, the next sleeper takes its turn. After delivery, the guard owns the lock. A pending wait keeps the condition and mutex alive even after the last external handle is dropped.
