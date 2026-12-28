# Internals

[← Promise](./)

## PromiseNode Hierarchy

All async computations implement the internal `xpp::_::PromiseNode<T>` interface. Its poll contract is shown here in simplified form.

```cpp
template <class T> class PromiseNode {
public:
  using ValueType = typename xpp::FixVoid<T>::Type;
  virtual ~PromiseNode() = default;
  virtual xpp::Option<ValueType> poll(const xpp::PromiseContext &cx) = 0;
};
```

- `Some(value)` = ready, value extracted in the same call
- `None` with `cx.failed()` = failed, propagate the failure without waiting for a wake
- `None` otherwise = pending, waker stored for later notification
- A value or failure ends polling. Each node is **one-shot**.

By default, `cx.fail(failure)` records the first failure in `PromiseContext` and returns `None`. A task driver takes the failure and publishes it to the join. An unchecked synchronous `.await()` treats a rejection as fatal. With [xpp exceptions enabled](error.md#choose-an-exception-mode) (`XPP_ENABLE_EXCEPTIONS=1`), `cx.fail(failure)` rethrows the stored exception.

### Node Types

| Node Type | Purpose | poll() Behavior |
| ----------- | --------- | ----------------- |
| `ImmediatePromiseNode<T>` | `resolve(v)`, `resolve()` and `yield()` | Returns the value or `Void{}` immediately |
| `LazyPromiseNode<U, F>` | `lazy(fn)` and callable tasks | Calls `fn` on the first poll |
| `TransformPromiseNode<U, T, F>` | `.then(fn)` | Applies `fn` when the dependency is ready |
| `ChainPromiseNode<T, Outer>` | A callable returns `Promise<T>` | Polls the producer once it can run, then drives the child |
| `CoroutinePromiseNode<T>` | A C++20 coroutine returning `Promise<T>` | Resumes the frame on the first poll, then polls the current child before resuming again |
| `AdapterPromiseNode<T, Adapter>` | Generic adapter pattern | Polls `ResolveState`: check resolved → register waker → double-check |
| `ManualResolveNode<T>` | `async<T>()` factory | Same poll logic, no Adapter |
| `CheckedNode<T>` | [`.into_result()`](error.md#handle-a-runtime-failure) | Wraps a ready value in `Ok`, including a domain `Err`. Releases the failed chain before returning `Err(AsyncError)` for a runtime rejection |
| `LoopBoundNode<Node>` | Task, fiber or loop-dispatched adapter result | Records when a pending poll needs another loop on this thread |
| `AllTuplePromiseNode<Ts...>` | `all()` combinator | Polls all children, collects tuple when all done |
| `AllVoidPromiseNode<N>` | `all()` all-void | Countdown, returns `Some(Void{})` when all done |
| `RacePromiseNode<T, N>` | `race()` combinator | Returns first `Some`, destroys losers |

### TransformPromiseNode

When the input is `void`, the continuation takes no arguments. Otherwise it receives the dependency's value. The node stores a copy or moves in the callable and invokes it as an lvalue. The return type follows that same overload. The `_voidwrap::call` helper represents a `void` return as `Void{}`.

### ChainPromiseNode

The chain stores a lazy or transform node inline. Once that producer returns a promise, subsequent polls go directly to the child. The child is destroyed first, including when a task is cancelled. This lets a suspended coroutine lambda safely borrow its closure and captures.

An ordinary promise owns a node through an allocator-aware pointer. A header before the node identifies the backing allocation. Small `.then()` nodes can share a 256-byte arena. The chain tail owns that arena and destroys its dependencies before releasing storage. Large captures, over-aligned nodes and arena overflow use their own heap allocation.

### CoroutinePromiseNode

The node owns the suspended frame. Each `co_await` moves its input into a `PromiseAwaiter` in that frame. The node polls the awaiter with the same context that a chain would pass to its child. A ready child can resume the coroutine within the same poll. A pending child uses the caller's waker. By default, an unchecked child rejection reaches the poller through `PromiseContext` without resuming the frame. With xpp exceptions enabled, the awaiter stores the exception and rethrows it at `co_await`, where the coroutine can catch it. Destroying the node releases the frame and its current awaiter.

`Promise<void>` can also hold an inline tag for `task::consume_budget()` or `task::yield_now()`. The coroutine borrows the current poll context only during `resume()`. With credit available, a budget check decrements the counter and continues in the same frame. An exhausted checkpoint or an explicit yield lets the scheduler resume the frame later. A consumer that extracts a standalone node, such as `.then()`, materializes the corresponding checkpoint node at that point.

## Publishing a result

`async<T>()` and `adapt<T, Adapter>()` use a shared `ResolveState`. The consumer owns a strong `Arc` and each resolver holds an `ArcWeak`. A callback first upgrades the weak reference. If the consumer has gone away, the callback can release its own resources and return.

| State | Writer | Reader |
| --- | --- | --- |
| `Waiting` | Claim with a compare-and-exchange | Register a waker and check again |
| `Resolving` | Store the value or failure | Treat as pending |
| `Ready` | Publish with a release store, then wake | Acquire the state before reading the payload |

Only one call to `resolve` or `reject` can claim the result. A `void` success stores `Void{}`. The poller checks readiness both before and after registration. If the second check sees `Ready`, it takes out the stale registration and consumes the result. This covers completion between the initial check and registration.

## AtomicPromiseWaker

The single poller installs a copy of `cx.waker()`. A producer takes the registration and reopens the cell before delivering the wake. A subsequent pending poll registers again. Taking the waker releases old references and avoids repeatedly scheduling a busy receiver.

| State | Bits | Behavior |
| --- | --- | --- |
| Waiting | `00` | Either side may claim the slot |
| Registering | `01` | The poller is replacing the stored waker |
| Waking | `10` | A producer is taking the stored waker. A racing poller wakes its own handle |
| Both | `11` | The producer leaves delivery to the poller, which takes the waker before reopening the slot |

## Ready tasks and loop ownership

The first scheduled operation on an entered loop installs the [native pinned queue](../../libx/base/event.md#sharing-tasks-across-event-loops) with `xSchedulerInstallPinned()`. libx dispatches this queue and any attached shared worker under one event-loop budget. Each executor holds a reference to the shared loop state. A cross-thread submission locks the admission gate through `xSchedulerPostPinned()` and its backend wake. The owner can enqueue directly. If a host poller uses `xEventLoopFd()`, local submissions also signal the backend.

A task submitted to an explicit executor stays on that loop. The initial queue entry owns it until the loop starts tracking it. Its waker owns a separate notification state with an embedded queue entry. Multiple wakes coalesce until dequeue. The queue holds a strong reference across that interval. Before dispatch the owner removes the entry and reopens the slot, so a wake during a poll can schedule another turn. If a nested run reaches an already active poll, the driver defers that poll until the outer call returns pending.

A caller-driven [Runtime](executor.md#start-a-runtime) uses just its local loop. Each pool worker attaches to a shared C scheduler and calls `xSchedulerRunPinned()` to drive its loop until shutdown. The worker alternates between fixed entries and shared tasks when both queues have work. External submissions enter a global FIFO.

The scheduler counts active tasks in shards. During normal operation a submission can increment even an empty shard with one compare-and-exchange. A drain takes the shard locks in order and sets a gate bit on each count before checking for outstanding tasks. When the runtime is still accepting work, the drain leaves the first nonempty shard gated so its last completion can wake the drain. A submission to that shard goes through its lock until the gate reopens. Closing the scheduler keeps every gate closed.

A shared producer queues its children locally and notifies an idle peer. The owner can run the first child while the peer wakes. A pinned callback can hand children directly to distinct sleepers. With peers available, successful shared submissions can extend the pinned producer's turn to eight pinned callbacks before the next shared turn. Peers steal from the front while the producer is submitting or the queue is short, and from the tail of longer backlogs.

After a fast steal, a worker can briefly wait for a busy producer to fill a batch. It samples the queue after 2 µs. An unchanged queue ends the wait. If the queue keeps changing, the total wait is bounded at 4 µs, or 8 µs when at most four entries remain and the loop has no I/O or timers. The worker holds no locks or queue slots during this wait.

A shared task's waker points to its runnable. The submitter keeps a reference until the runnable is bound, even if a worker finishes before submission returns. An independent task's join handle takes over that reference. During a poll, the context borrows the driver's wake target. An operation that stores the waker takes its own reference. The runnable records a wake during a poll and publishes the next turn only after that poll returns. One task can therefore change workers while keeping exclusive access to its promise chain.

The waker's allocation reserves one scheduling slot. A pinned task uses it for its initial queue entry and loop cancellation link. A shared task uses it for the `xRunnableStorage` it passes to `xSchedulerSubmitInPlace()`. Both paths can put a small join result in the same block. The driver and lazy node also fit in that block when their combined layout is at most 512 bytes. An over-aligned result or a result control block larger than 192 bytes uses its own allocation.

The driver drops the callable after its final poll and any required fiber unwind. A successful shared root can publish immediately when its inline callable returns a plain value, has a trivial destructor and registered neither a task tree nor cleanup. A callable with a nontrivial destructor runs that destructor in the task context. A stale waker can keep the raw block alive while an abandoned result is destroyed. A pending join can likewise outlive the runtime. The native runnable and an embedded `JoinHandle` result each hold a weak reference to the allocation until their own last release.

Each pool worker caches up to 64 released task blocks. It accepts blocks of at most 1 KiB each and limits their total requested size to 16 KiB. Reuse requires a match on both size and alignment. An outside thread returns a task block to the global allocator.

Each thread can cache up to 8 KiB of storage shared by promise nodes, coroutine frames, void resolver states and timer registrations. It reuses blocks of the exact requested size in pointer-sized increments up to 256 bytes, including any node header. Over-aligned nodes bypass this cache. A frame can outlive its original worker. Thread exit drains the cache, and later thread-local destructors release their blocks directly to the allocator.

The native scheduler counts admitted shared tasks through their final `finish` callbacks. An independent root reads the runtime's shutdown flags directly. It joins the C++ cancellation list only when it needs a task tree or cleanup that can outlive its runnable. On shutdown, `xSchedulerClose()` releases the pool's initial worker use after the native count drains. Pinned bodies, deferred fiber unwinds and process drivers hold separate worker uses. A join can still await cleanup on an outside loop after the workers have stopped.

A join uses one atomic byte to track a pending waiter, publication and consumption. The task driver writes the value or failure once, sets the ready bit and checks the waker only if a waiter has claimed the result. A poller that claims an already published result can read it immediately. Otherwise it registers a waker and checks readiness again. Dropping the pending wait clears its reservation while preserving a concurrent publication.

For thread-bound values only, the loop registers an owning slot. The completion carries a ticket that can request disposal from another thread. Loop teardown invalidates any outstanding tickets.

An independent [JoinSet](tasks.md#collect-tasks-in-completion-order) job uses the same on-demand task tree as `spawn()`. A job attached to a scope joins its parent's tree at submission. Each entry keeps its task's waker alive through result destruction, including when the entry shares the waker's allocation.

The driver owns its entry until publication. It writes the result, appends the entry to a circular FIFO and takes any registered waker under a short lock. The wake runs after unlocking. The consumer takes the entire pending batch in constant time and drains it in publication order before taking another. It checks loop affinity before removing an entry. The same lock protects the empty check and waiter registration. Dropping a pending `join_next()` releases the reservation and leaves the results available.

The set and its outstanding waits own the receiver. Its cancellation lists borrow entries under a separate mutex. When the last receiver goes away, it closes the queue and drops unread entries outside both locks. A job that finishes later keeps the queue storage alive and destroys its own entry. The receiver and queue share one allocation. Both `join()` and `join_next()` reuse an embedded wait slot and allocate separate storage for overlapping waits.

On completion the driver disconnects the target before destroying the promise chain. A stale waker can no longer invoke a freed task. Destruction closes the admission gate, detaches the backend, resumes parked fibers for [cancellation](await.md#suspend-a-fiber), cancels remaining tasks and releases queued references. Wakers and executor handles may survive closure.

## Synchronous wait checks

`AwaitGuard` checks the thread's C dispatch depth, its task pool status and the active wait on the current stack before `.await()` takes the promise. Each fiber records its own depth at resume. This allows a fiber launched inside a task to suspend while rejecting a recursive wait from a callback on that stack. Rebinding `WaitScope` preserves both the dispatch depth and the worker flag. An invalid wait is fatal by default and throws `BlockingAwaitError` with xpp exceptions enabled.

A pending loop-bound node records a dependency on the poll context if its owner is this thread and a different loop is current. The synchronous driver checks this before parking. With xpp exceptions enabled, it restores the pending chain for retry before throwing `BlockingAwaitError`. A winning `race()` removes dependencies of discarded branches. Scheduled tasks return control to their driver on a pending poll, so the same thread can drive two loops in turn.

## Wait steps and fairness

`PromiseContext` constructs a waker on demand. A waiting fiber reuses its own waker and switches to its actual resumer. An ordinary loop waiter rechecks its notification after each `X_RUN_WAIT` step. A waiter with no bound loop sleeps on a condition variable.

The poll context starts with 128 credits. Participating combinators, transfers and synchronization operations share that allowance. A nested operation that already paid for a completion leaves its caller with no second charge. An immediate repeat poll on the shared scheduler keeps the remaining allowance. A new turn starts with a fresh budget.

A Runtime worker starts with a batch of 16 poll steps. It adapts to the time taken per step, targeting 200 µs per batch or 50 µs while watching a file descriptor or signal. Two consecutive samples with spare capacity let the batch grow. Nested runs discard the enclosing sample. A timer that is ready or due within one millisecond caps the batch at four steps, or two when peers can run shared work. In the latter case a batch taking at least 50 µs in the last eight samples lowers the cap to one step. An idle worker uses the single-step wait path below.

Short children can repeatedly queue behind a long computation when a producer refills many slots in one poll. The worker reuses its last eight batch timings to detect a mix of costs. It looks for two batches lasting at least 50 µs each and a batch of at least four steps averaging at most 1.5625 µs per step. Entering the scheduler wait path clears the samples. A paused test clock skips sampling.

With peers available, a producer that submitted children in such a poll can yield before its next ordinary `co_await` after spending two credits. The hint follows the task across workers for up to 16 polls without new evidence. A poll that stops submitting children clears it. The hint applies to the producer coroutine, including one returned by a submitted callable. Its current operation, nested awaits, race branches and explicit checkpoints keep their ordinary budget rules. CPU-bound code still needs its own suspension points.

If a task wakes itself, returns pending and has credit left, the worker can poll it again immediately while the other queues are empty. Up to eight consecutive polls can share one turn, subject to the remaining batch budget. A competing task, an explicit yield or exhausted credit sends a notified task back to the queue. A pending task that spent its last credit still needs a wake before it can run again.

After exhausting a batch of ready work, a node calls `cx.reschedule()` and returns pending. A shared task returns `xPoll_Yield` so the native scheduler queues another poll directly. An untracked task can defer joining the abort list until it might sleep. The next claim checks for shutdown. A nested wait relay still receives a wake to record which branch needs another poll. A pinned task wakes its loop.

If the whole parent poll stays pending, a synchronous loop waiter wakes the backend and performs one `X_RUN_WAIT` step, and a fiber queues itself and switches to its resumer. This lets timers, signals and completed worker callbacks run even during a long sequence of immediate transfers. A loopless waiter can poll again immediately.

[`for_each_concurrent`](combinators.md#bounded-traversal) periodically posts a refill on the loop's completion queue. A worker can publish a result before the loop releases the callable's captures. Placing the refill behind earlier completions gives that cleanup a turn even when several batches share a busy task. Dropping the batch releases its children immediately. The queued post holds only a weak resolver, and loop shutdown reclaims any undelivered post.

When a pending operation needs loop dispatch, the waiter goes directly to the loop. For an independent producer, a standalone idle loop with no timer deadline first checks the notification up to 256 times. This brief check runs once per park and can avoid a kernel wake if the producer is already running.

| Notification | Action |
| --- | --- |
| `Idle` | The producer can publish `Notified` before the waiter arms. The waiter observes that value and skips the blocking step |
| `Armed` | The waiter may sleep. A remote producer exchanges the state for `Notified` and signals the backend when it observes `Armed` |
| `Notified` | The waiter consumes the notification, returns to `Idle` and polls the promise again |

The transition from `Idle` to `Armed` uses compare-and-exchange. An unrelated event can return control while the waiter is still armed. The next step can sleep again without repeating the handoff checks. Spawned tasks and fibers use their own coalesced queue entries.

When an outermost `X_RUN_WAIT` would block indefinitely, a worker that recently ran shared work can briefly look for another burst. Up to three workers can do this at once, for at most 6 µs each. A loop watching I/O limits the wait to 2 µs. They share a notification bit. The first worker to acknowledge it checks for more work and relays the wake before returning to the caller. A worker sleeping in the backend gets an addressed wake.

A dedicated worker can claim a single external task without waking a second worker. It relays the wake before other callbacks and on exit. A standalone or nested wait can pause between steps, so it checks for work to relay before returning. For a burst of external submissions, either kind of worker can move the first item to its empty local queue before waking a peer. The peer can take the next global item immediately or steal the first one while the original worker handles I/O.

Each ready wait step dispatches one task. After 16 consecutive steps or the loop's time target, the returning step also drains posted work, polls for I/O and services timers. The poll uses a zero timeout even if that task emptied the queue. Nested waits share the same counter. The loop publishes complete batches of I/O events and due timers before invoking callbacks so an explicit nested C run can process the next entry. Deleted sources are reclaimed after the outer dispatch finishes.

See the [C event loop](../../libx/base/event.md) and [Executors and tasks](executor.md).
