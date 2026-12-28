# Deterministic simulation testing

Use the [paused clock](timers.md#test-with-a-paused-clock) in `xpp::test::Runtime` to
test timers on one loop with real I/O. Use `xpp::test::Simulation` when a failure
depends on which worker runs next, when a packet arrives or when a machine stops.
One thread drives all nodes, their shared virtual clock and their private network.

On POSIX, configure your XPP project with `-DX_SIMULATION=ON`. Link the two
C++11 examples below to `xpp` so they inherit `X_SIMULATION=1` from `xbase`.

```cmake
if(X_SIMULATION)
  foreach(name IN ITEMS restart retry)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE xpp)
  endforeach()
endif()
```

Guard simulation code in shared sources with `#if X_SIMULATION`. The default
OFF build compiles out the simulator and its hooks. Ordinary loops still use
the native backend in an enabled build.

## Drive time and work

Create, drive and destroy the simulation on the same thread. The clock starts at
zero. Inside a virtual worker, timers, scope deadlines and `xMonoNs()` use this
clock. Read `sim.now_ns()` or `sim.now_ms()` from the controller.

| Controller call | Effect |
| --- | --- |
| `sim.step()` | Dispatch one post, task poll, timer, I/O notification, packet or worker exit. If nothing is ready, jump to the earliest timer or delivery first. |
| `sim.run_until_idle()` | Drain ready work and due events at the current instant. Future deadlines stay pending. |
| `sim.advance(ms)` | Run through each intermediate deadline and the target instant, including work those events wake. |
| `sim.elapse(ms)` | Move only the clock. Use inside a callback to model a long poll. |
| `sim.run_until(predicate)` | Check the predicate before stepping and after each action. Stop as soon as it holds. |

`advance_ns` and `elapse_ns` take nanoseconds. Drive from outside callbacks.
Delivery, socket readiness and the reader's next poll can take separate steps
at the same instant. `advance` and `run_until_idle` return `sim.ok()`, even when
tasks are still waiting.

Set a positive action cap before the first step with `sim.configure(policy, max_steps)`
or `explore().max_steps(max_steps)`. A false `step()` or `run_until(predicate)`
with `sim.ok()` means no event can make progress. Supply the missing signal,
repair the link or fail the scenario. If another action would exceed the cap,
`sim.status()` reports `xErrno_Timeout`. Inspect `sim.message()` and `sim.steps()`.
A cap counts actions across the whole run and cannot interrupt a blocking callback.

Read `sim.stats()` between steps to inspect live nodes, workers, timers, posts,
queued pinned entries and outstanding shared tasks. A suspended shared task
counts once, regardless of the worker count. `sim.network().stats()` reports
open sockets, pending packets, buffered bytes and total deliveries and drops.
Both calls leave dispatch order and virtual time intact.

## Restart a node

`sim.node("api", 2)` creates two virtual workers. `node.spawn(fn)` queues a root on
worker zero. `node.executor(i)` pins work to worker `i`. `node.spawn_shared(fn)` and
`xpp::spawn` inside the node allow migration between polls. The simulation owns
the loops. Copies of `Node` share the same machine. A reference from
`node.runtime()` lasts until the node crashes or the simulation ends.
Keep borrowed task data alive through completion or teardown, even after dropping a
[join handle](executor.md#join-detach-and-abort).

Use `node.runtime().request_stop()` to request cancellation and drive each step
yourself. Calling `node.runtime().shutdown(grace_ms)` from the controller drives
the world until that runtime's workers finish. The grace period uses virtual
time. A call inside a worker only requests the stop.

Call `crash()` between steps to cancel outstanding tasks, close sockets and discard
in-flight traffic involving the node. `restart()` creates fresh workers at the same
address. Obtain new executors and start the services again. Old executors reject
submissions with `AsyncError::ExecutorClosed`. In `restart.cpp` the node crashes
one millisecond before its timer would fire.

```cpp
#include <xpp/test/simulation.h>

#include <xpp/promise.h>
#include <xpp/promise/error.h>

#include <x/base/error.h>

int main() {
  xpp::test::Simulation sim(17);
  if (sim.configure(xpp::test::Schedule::RoundRobin, 64) != xErrno_Ok) return 1;
  auto api = sim.node("api", 2);
  auto old = api.executor(1);
  auto pending = old.spawn([] { return xpp::after(5); });
  if (!sim.advance(4) || pending.is_finished()) return 1;

  if (api.crash() != xErrno_Ok || !pending.is_finished()) return 1;
  auto result = pending.join().into_result().await();
  if (result || result.unwrap_err() != xpp::AsyncError::Cancelled) return 1;
  if (api.restart() != xErrno_Ok || !old.is_closed()) return 1;

  auto fresh = api.spawn([] { return xpp::after(1); });
  if (!sim.run_until([&] { return fresh.is_finished(); })) return 1;
  auto done = fresh.join().into_result().await();
  return done && sim.now_ms() == 5 && sim.finish() == xErrno_Ok ? 0 : 1;
}
```

`sim.run_until(job)` drives and consumes a successful task, including any I/O
`Result` it returns. With exceptions disabled, a stall or runtime failure in that
overload is fatal. For expected cancellation or stalls, use the predicate form
and [`join().into_result()`](error.md#handle-a-runtime-failure) as above.

## Reproduce a failed connection

A client sees a temporary DNS error. Its next attempt must reach the original
listener and release every socket. In `retry.cpp` both nodes use the regular
[TCP API](../net/tcp.md). The first lookup takes 3 ms. The retry takes another
3 ms for DNS and 2 ms for the link.

```cpp
#include <xpp/test/simulation.h>

#include <cinttypes>
#include <cstdio>

#include <xpp/net/tcp.h>

#include <x/base/error.h>

bool retry(xpp::test::Simulation &sim) {
  auto client = sim.node("client");
  auto api = sim.node("api");
  auto net = sim.network();
  net.dns_delay(3);
  if (net.latency(client, api, 2) != xErrno_Ok) return false;

  auto bind = api.spawn([] { return xpp::net::TcpListener::bind("0.0.0.0:8080"); });
  if (!sim.run_until_idle() || !bind.is_finished()) return false;
  auto listener = sim.run_until(bind);
  if (!listener) return false;

  auto dial = [] { return xpp::net::TcpStream::connect("api:8080"); };
  if (net.dns_fail("api", xErrno_DnsTempFail) != xErrno_Ok) return false;
  auto incoming = api.spawn([&listener] { return listener->accept(); });
  auto first = client.spawn(dial);
  if (!sim.advance(2) || first.is_finished()) return false;
  if (!sim.advance(1) || !first.is_finished() || incoming.is_finished()) return false;
  auto failed = sim.run_until(first);
  if (failed || failed.unwrap_err().raw_xerrno() != xErrno_DnsTempFail) return false;
  if (net.stats().sockets != 1) return false;

  if (net.dns_fail("api", xErrno_Ok) != xErrno_Ok) return false;
  auto second = client.spawn(dial);
  if (!sim.advance(4) || second.is_finished() || incoming.is_finished()) return false;
  if (!sim.run_until([&] { return second.is_finished() && incoming.is_finished(); }))
    return false;
  auto stream = sim.run_until(second);
  auto peer = sim.run_until(incoming);
  return stream && peer && peer->second.ip().to_string() == client.ip() && sim.now_ms() == 8;
}

int main() {
  auto runner = xpp::test::explore().start_at(40).seeds(32).workers(2).max_steps(256);
#if X_TRACING
  runner.on_failure("retry.xsim", "retry.json");
#else
  runner.on_failure("retry.xsim");
#endif
  auto result = runner.run([](xpp::test::Simulation &sim) {
    if (!retry(sim)) return false;
    return sim.run_until_idle() && sim.network().stats().sockets == 0;
  });
  if (result) return 0;
  const auto &failure = result.unwrap_err();
  std::fprintf(stderr, "seed=%" PRIu64 " steps=%" PRIu64 " %s\n",
               failure.seed, failure.steps, failure.message.c_str());
  return 1;
}
```

## Control the network

Create nodes with unique, case-insensitive names and a positive worker count.
The resolver reserves `localhost` and IP literals.
Addresses start at `10.0.0.1` in creation order (`10.0.0.<index>` for the first
255 nodes). Use `node.ip()` or the node name. [DNS](../net/dns.md) resolves
node names, literals and `localhost` inside the simulation. An unknown host
returns `xErrno_DnsNotFound`. Each lookup captures its answer at submission.
`dns_delay(ms)` delays successes and failures. Clear an injected error with
`dns_fail(name, xErrno_Ok)` before retrying.

`net.link(a, b)` configures both directions between nodes in the same world.
Check the final `.status()` after chaining settings. Probabilities range from
0 to 1. Faults operate on the link. TCP preserves byte order and content,
including when several application streams share a connection.

| Control | Effect |
| --- | --- |
| `latency(ms)`, `bandwidth(bytes_per_second)` | Add one-way delay and limit each direction independently. Zero bandwidth means unlimited. |
| `buffer_size(bytes)` | Bound receive capacity, including bytes in flight. Zero selects the 64 KiB default. TCP may short-write or wait. Empty UDP datagrams occupy one slot. Excess datagrams drop. |
| `loss(p)` | Drop [UDP](../net/udp.md) datagrams even when send succeeds. Model TCP loss as retransmission delay. Total loss stalls TCP until reduced. |
| `duplicate(p)`, `reorder(p)` | Copy or delay whole UDP datagrams. |
| `net.partition(a, b)`, `net.repair(a, b)` | Drop UDP traffic including in-flight datagrams. Stall TCP until repair. |
| `net.hold(a, b)`, `net.release(a, b)` | Suspend delivery of both transports, including packets in flight. Release makes overdue packets eligible. |
| `net.disconnect(a, b)` | Reset existing TCP connections. A pending read reports `ECONNRESET`. Reconnect to resume. |

## Explore and replay

`Explorer` runs the same callback in a fresh world for each seed, here 40 through
71. `workers(2)` sets the default worker count per node. Success returns the
number of runs. Returning `false` reports `xErrno_InvalidState` for a failed
invariant. Driver errors take precedence. A `void` callback leaves only driver
errors and replay divergence for `Explorer` to check.

A seed regenerates choices for the same inputs. The default `Schedule::Random`
chooses among ready actions. `Fifo` selects the earliest observed ready source.
`RoundRobin` gives each runnable worker and packet delivery a turn.
`schedule(Schedule::Bounded, switches)` limits voluntary switches while the
previous worker still has work. Use `sim.random(bound)` with a positive bound
for application choices in `[0, bound)`. These use a separate random stream.

`on_failure` saves a decision journal for the first failing seed. To try this
in a copy of `retry.cpp`, append `&& sim.seed() != 43` to the final socket-count check.
Rebuild once. Both commands below should report a failure at seed 43.

```sh
./retry
XPP_SIM_REPLAY=retry.xsim ./retry
```

`Explorer` reads `XPP_SIM_REPLAY` and runs one recorded schedule. An explicit
`.replay(path)` takes precedence. Keep the same callback, inputs, node creation
order, worker counts, policy, faults and step cap. The journal stores decisions.
Your callback reconstructs the application state.

Strict replay checks each decision's domain, time, tag, candidates and bound.
An extra, changed or unconsumed decision yields `xErrno_InvalidState`.
`message()` identifies the first mismatch. For manual runs, check
`sim.save(path)`, load with `Simulation::replay(path)`, reapply the configuration,
run the same callback and check `sim.finish()` for unused decisions. `Explorer`
calls `finish()` for you.

`SimulationFailure::pending` and `SimulationFailure::network` capture the counts
after the failing callback returns, before the world closes. A test that
stalls with an open socket and a pending packet can check for a held link or
a partition before replaying the same seed.

With `-DX_TRACING=ON`, the second `on_failure` path adds a
[Flight Recorder](../tracing.md#flight-recorder) timeline. In Perfetto,
`sim.step` and `sim.packet` use virtual timestamps. The process ID identifies
the node. Thread zero represents packet delivery and threads 1 through N
represent its workers. The full logical ID is in `args.thread_id`. The
one-based step is in `args.subject` and the zero-based journal decision
index is in `args.value`. Inspect `SimulationFailure::save_error` and
`snapshot_error` for artifact failures. Use the `.xsim` file for replay.

## Simulation boundaries

Run TLS, QUIC, blocking work, native descriptors and real thread races on
native loops. Submitting `xpp::work` on a simulated loop sets the driver status
to `xErrno_NotSupported`. A simulated runtime rejects `spawn_blocking` before
starting a worker. Its `join().into_result()` reports `AsyncError::SubmissionFailed`.
The wall clock (`xWallMs()`), external randomness and
globals live outside the simulation. Inject time and inputs, reset shared state
for each seed and explicitly rebuild service state after a restart.
