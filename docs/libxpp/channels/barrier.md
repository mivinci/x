# Barrier

Use `xpp::sync::Barrier` when each task must finish a round of work before any of them starts the next one. Include `<xpp/sync/barrier.h>`. `Barrier::participants(n)` returns an `xpp::Vec` of `n` move-only `xpp::sync::Barrier::Participant` handles. Each handle counts once per round. Moving a handle transfers its identity. A count of zero gives an empty vector.

`Participant::wait() &` returns `Promise<Result<Barrier::WaitResult, BarrierError>>`. Call it on a named participant and keep the handle alive through the wait. The first poll registers the arrival. Later polls of a pending wait update its waker. Release any locks the other participants need to reach the barrier.

## Retry a wait and retire a participant in C++11

The [zero-duration timeout](../promise/timers.md#apply-a-timeout) polls once and withdraws the first arrival. The same participant can retry. Here one task owns both handles, so it drives both waits together with `xpp::all`. Waiting for them one at a time would stall at the first arrival.

```cpp
#include <utility>

#include <xpp/event.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/sync/barrier.h>
#include <xpp/tuple.h>

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto members = xpp::sync::Barrier::participants(2);
  auto attempt = xpp::timeout(0, members[0].wait()).await();
  XPP_ASSERT(!attempt, "one arrival should time out");

  auto        round = xpp::all(members[0].wait(), members[1].wait()).await();
  const auto &a     = xpp::get<0>(round);
  const auto &b     = xpp::get<1>(round);
  XPP_ASSERT(a.is_ok() && b.is_ok(), "both participants should pass");
  XPP_ASSERT(a.unwrap().is_leader() != b.unwrap().is_leader(), "expected one leader");

  auto retired = std::move(members[1]).arrive_and_drop();
  XPP_ASSERT(retired.is_ok(), "second participant could not retire");
  auto next = members[0].wait().await();
  XPP_ASSERT(next.is_ok() && next.unwrap().is_leader(), "the remaining participant should lead");
  auto last = std::move(members[0]).arrive_and_drop();
  XPP_ASSERT(last.is_ok(), "last participant could not retire");
}
```

## Finish a round or leave early

The final arrival releases the round. Writes made before each arrival are visible to peers after a successful wait in that round. Among the waiters still registered, only the last to register gets `is_leader() == true`. This also applies when a retiring participant supplies the final arrival.

When a participant has finished contributing, use `std::move(participant).arrive_and_drop()` in place of its final `wait()`. The rvalue-qualified `Participant::arrive_and_drop() &&` returns `xpp::Result<void, xpp::sync::BarrierError>` synchronously. Success counts as an arrival in the current round and consumes the handle. The caller can leave immediately. Reading peers' work on the way out requires separate synchronization.

In the example both participants pass the first round. The second participant retires in round two. The first retires alone in round three. When everyone retires in the same round, the barrier ends without a leader.

## Cancellation and errors

Keep the handle to retry a cancelled wait. The point at which `wait()` delivers its result matters even when the enclosing operation is still pending.

| When the wait is dropped | What the next `wait()` does |
| --- | --- |
| Before the first poll | Proceeds normally because the dropped wait never registered |
| After registration, before release | Retries the same round because cancellation withdrew the arrival |
| After release, before delivery | Collects the saved result, including the leader flag. The following wait enters the next round |
| After delivery, during a later operation | Enters the next round |

Destroying a live handle or overwriting it by move assignment breaks the barrier and wakes its waiters. Peers can still collect results from completed rounds. Destroying a moved-from or successfully retired handle is harmless.

| `xpp::sync::BarrierError` | When it occurs |
| --- | --- |
| `AlreadyWaiting` | A second wait is polled or retirement is attempted while this identity has an active wait. The original wait keeps its place |
| `PendingResult` | Retirement was attempted with a saved result. Collect it with `wait()` first |
| `Broken` | A participant was lost and this handle has collected any completed result |
| `Inactive` | The handle was moved from or retired. A wait created before retirement and first polled afterwards also returns this error |

An unsuccessful `arrive_and_drop()` preserves the handle and any outstanding wait.
