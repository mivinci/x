# Tracing and structured logging

[← libxpp](./)

`xpp::tracing` dispatches typed events and span lifecycles to synchronous
Layers. The built-in output Layers format and write records on a separate
asynchronous writer; they never perform file I/O on an emitting thread.

Include `<xpp/tracing.h>` and link `xpp`. The API is C++11-compatible in both
build modes. `-DX_TRACING=ON` adds spans, task propagation, and native runtime
records. With `X_TRACING=OFF`, structured logs and outputs still work, but spans
are empty no-ops and the native scheduler hooks are absent. In particular,
`XPP_SPAN(...)` does not evaluate its arguments in an off build.

## Build a subscriber

`registry()` returns a move-only fluent builder. Layers have independent level
filters. Include `<xpp/runtime.h>`, `<cstdio>` and `<utility>` to build the
subscriber and [start two workers](promise/executor.md#start-a-runtime) in `main()`.
On a registry error, `unwrap_err().message()` gives the `io::Error` message.

```cpp
auto built = xpp::tracing::registry()
    .with(xpp::tracing::console().level(xpp::tracing::Level::Warn))
    .with(xpp::tracing::file("service.jsonl").json()
          .level(xpp::tracing::Level::Trace))
    .with(xpp::tracing::metrics())
    .build();
if (!built) {
  std::fprintf(stderr, "cannot build subscriber: %s\n",
               built.unwrap_err().message());
  return 1;
}
auto subscriber = std::move(built).unwrap();
auto runtime = xpp::Runtime::builder().workers(2).subscriber(subscriber).build();
if (!runtime) return 1;
```

`Registry::with()` copies an lvalue or moves an rvalue Layer. `Output` is
move-only, so register a temporary as above, or an existing value with
`std::move(output)`. `Registry::emplace<T>(args...)` constructs noncopyable
custom Layers in place. `.level(level)`, `.sample(rate)`, and
`.runtime_buffer(shards, per_shard)` on the registry apply global settings.
The global threshold defaults to `Trace`; the tracing runtime buffer defaults to
eight shards of 2048 native records.

Configuration is validated before Layers open; `build()` returns
`io::Result<Subscriber>` and releases already-opened Layers on failure. A
Subscriber is a reference-counted handle with a shared configuration.

The default console threshold is `Info`; ordinary file and Perfetto thresholds
are `Trace`. With console configured at `Warn`, both the example's warning and
error appear on the console because filtering accepts `level >= threshold`.
Its DEBUG, INFO, and TRACE messages are still visible in the file. Filtering is
independent for each Layer: a console threshold does not restrict more detailed
file records.

`console()` writes to stderr. `file(path)` owns a copy of its path and appends
ordinary text or JSON-lines records. `.json()` changes formatting, not the
append policy. An empty path or failed open returns an error; it does not fall
back to stderr. `.capacity(records, bytes)` bounds queue storage (4096 records
and 4 MiB by default). `.reserve(records, bytes)` reserves part of that capacity
for WARN and ERROR; by default one eighth is reserved. `.rotate(bytes, files)`
enables rotation for ordinary files, not Perfetto.

## Events and structured fields

The convenience functions use their namesake severities:

```cpp
namespace tr = xpp::tracing;
tr::trace("reading order request", {{"order_id", 17}, {"items", 3}});
tr::info("starting order fulfillment", {{"warehouse", "shanghai"}});
tr::debug("checking reserved inventory", {{"available", 64}, {"needed", 3}});
tr::warn("queue backpressure at WARN console threshold",
         {{"pending", 3200}, {"capacity", 4096}});
tr::error("example failure", {{"order_id", 17}, {"code", 7}});
```

`Field` values have an explicit `Kind`: `Null`, `Bool`, `I64`, `U64`, `F64`,
`String`, or `Bytes`. Message, target, key, and string arguments are borrowed
`Text` views with explicit lengths, so embedded NUL is supported. An
asynchronous sink receives an `Arc<OwnedEvent>` whose deep snapshot copies the
message, metadata, file name, keys, and string or byte values. A consumer must
retain that `Arc`, not a borrowed `Event` or `Text`.

`event(metadata, message, fields)` also accepts source location and target.
`Metadata(Level, target, file, line)` is followed by a length-aware message and
an optional initializer list of `Field`s. `Event::timestamp_ns()` is wall-clock
nanoseconds; `SpanData::started_ns` is monotonic time.

The `XPP_LOG_TRACE`, `XPP_LOG_DEBUG`, `XPP_LOG_INFO`, `XPP_LOG_WARN`, and
`XPP_LOG_ERROR` macros add source location and skip argument evaluation when
their per-thread `Callsite` cache rejects the event. Explicit helper calls obey
ordinary C++ argument evaluation. A reusable `Callsite` provides `enabled()` and
`emit()` for guarding an expensive field computation; `tracing::enabled(metadata)`
checks the effective subscriber without emitting.

## Spans, Runtime, and promises

Span creation is `span(name, fields)`. A Span owns shared state with immutable
IDs, parent, name, and Subscriber. Its `record(...)` methods update fields,
`in_scope(fn)` establishes synchronous scope, and `current()`, `current_span()`,
and `current_context()` inspect the effective binding.

In `main()`, call `int value = runtime->block_on(run);` with the
[runtime above](#build-a-subscriber). The worker calls `run` under the runtime's
default Subscriber, so the Span exists before `run` returns the lazy Promise.

```cpp
xpp::Promise<int> run() {
  auto span = xpp::tracing::span("fulfill order", {{"order_id", 17}, {"items", 3}});
  return xpp::lazy([] {
           xpp::tracing::info("starting order fulfillment",
                              {{"warehouse", "shanghai"}});
           return xpp::work([] { return 42; });
         })
    .then([](int value) {
      XPP_LOG_INFO("fulfilled order", {{"value", value}});
      return value;
    })
    .instrument(span);
}
```

`Promise<T>::instrument(span)` enters the Span around each poll and promise
destruction, restoring the previous binding afterward. Applying it to the
completed lazy/then chain covers both stages without leaking the Span into a
sibling branch. With `X_TRACING=ON`, an `xpp::work` callable carries the
Subscriber and Span that were active when the work was created, including when
it runs later on a work-pool thread and during its cleanup. With
`X_TRACING=OFF`, no Span is installed around the work callable.

Use `.subscriber(subscriber)` on the runtime builder to install a default for
either execution mode. An omitted or empty Subscriber selects the process
default from `set_global_default(subscriber)`. `block_on`
takes the callable plus optional arguments and returns the Promise's result.
Structured child tasks capture active bindings at submission; independent root
tasks use their target Runtime default. A synchronous `in_scope(subscriber, fn)`
override and `with_default(subscriber, fn)` are also available. Resolution order
is explicit task/synchronous override, active Span owner, Runtime default,
process default, then empty.

Synchronous scopes remain visible across a fiber suspend and resume. Inside a
nested event-loop run, ordinary callbacks start from the Runtime default (then
the process default), with zero outer Span and zero task ID; the enclosing
override and IDs return when that run exits.
`set_global_default(subscriber)` installs the process default only once.

## Distributed tracing

Build with `-DX_TRACING=ON` and opt in per subscriber with
`registry().distributed(service)`. Use a nonempty UTF-8 service name without
embedded NULs. Set `.subscriber(subscriber)` on the runtime builder for the
[HTTP server](http/server.md#tracing), [HTTP client](http/client.md#tracing),
[gRPC calls](grpc.md#tracing) or [SQL queries](sql.md#trace-queries).
The [three-process example](#follow-a-request-across-processes)
uses propagation and Flight Recorder without an exporter.

Use the default `RemoteParent::Continue` only for trusted callers. The server
starts a child of the span in a valid W3C `traceparent` and inherits its
sampling decision, even at `.sample(0)`. At public ingress use
`.distributed("gateway", xpp::tracing::RemoteParent::Restart)` to ignore
incoming IDs, flags and `tracestate`. The registry's `.sample(rate)` selects
new roots.

Unsampled traces still propagate the trace ID, a fresh span ID, flags `00`
and valid `tracestate`. They skip span callbacks, native records for that
context and OTLP export. Ordinary logs keep their filters.
Use `current_context().trace_context()` for the full 128-bit trace ID and
64-bit span ID. `Context::trace_id` is a process-local key. Text and JSON
logs inside a distributed span use 32 lowercase hexadecimal digits for
`trace_id` and 16 for `span_id` and `parent_id`. For a custom transport,
use `parse_traceparent(value)`, `valid_tracestate(value)` and
`format_traceparent(context, buffer)` with a 56-byte character array.
The parser borrows its input only for the duration of the call.

Without opt-in, spans stay local and HTTP treats trace headers as ordinary
fields. With `X_TRACING=OFF`, `build()` fails for distributed tracing or OTLP.
The error's `raw_xerrno()` is `xErrno_NotSupported`.

### Export spans with OTLP

This C++11 client reads the [health response](http/server.md#starting-a-service)
through EOF and waits for the collector on port 4318 before exiting.

```cpp
#include <xpp/http/client.h>
#include <xpp/http/response.h>
#include <xpp/runtime.h>
#include <xpp/tracing.h>

namespace tr = xpp::tracing;

int main() {
  auto client = xpp::http::Client::builder().proxy("").timeout(5000).build();
  if (!client) return 1;
  auto built = tr::registry()
      .distributed("probe")
      .with(tr::otlp("http://127.0.0.1:4318"))
      .build();
  if (!built) return 1;
  const auto &subscriber = *built;
  auto runtime = xpp::Runtime::builder().subscriber(subscriber).build();
  if (!runtime) return 1;
  auto reply = runtime->block_on([&] {
    return client->get("http://127.0.0.1:8080/health")
        .and_then([](xpp::http::Response response) { return response.bytes(); })
        .into_result();
  });
  if (!subscriber.close().await()) return 1;
  return reply && *reply && subscriber.stats().dropped == 0 ? 0 : 1;
}
```

`otlp(endpoint)` exports only completed, sampled distributed spans. A dedicated
worker sends OTLP/HTTP Protobuf batches asynchronously. A bare HTTP or HTTPS
origin uses `/v1/traces`. Supply a path to override it.

The collector receives `service.name`, validated `tracestate` and application
span fields, including raw bytes, without redaction. Keep credentials,
request bodies and personal data out of span names and fields.

- The defaults are `.batch(128, 200)` for up to 128 spans or a 200 ms delay
  and `.timeout(5000)` for a five-second HTTP deadline per batch. Up to two
  retries for transient failures share that deadline.
- `.capacity(records, bytes)` limits active spans and, separately, queued plus
  in-flight spans. Each budget defaults to 2048 spans and 8 MiB. Overflow or
  an oversized update drops the whole span. Check `subscriber.stats().dropped`
  even after a successful flush.
- A failed batch or partial rejection increments `errors` and adds the lost
  spans to `dropped`. The first export error persists through subsequent
  `flush()` and `close()` calls. Dropping the wait leaves the export running.

`subscriber.flush()` covers completed spans already accepted by the exporter.
At shutdown, drain requests and streams, join their tasks and leave span
scopes. Call `span.finish()` on retained application spans or release the last
handle. Await any final [snapshot](#request-a-snapshot), then await
`subscriber.close()`. Close drains accepted spans and discards unfinished ones.

## Perfetto, sampling, and backpressure

`perfetto(path)` writes a Chrome Trace Event JSON array suitable for
[Perfetto UI](https://ui.perfetto.dev). It truncates the file on open, supports
`.capacity(records, bytes)` (8192 records and 8 MiB by default), and
`.sample(rate)` in `[0, 1]`. Span and native scheduler records require
`X_TRACING=ON`; an off build emits ordinary event instants with zero tracing
IDs. Perfetto captures producer timestamps and thread IDs before queueing, so
later writer thread activity does not distort the trace.

Sampling on a Perfetto Layer is local to that Layer. For local traces,
registry `.sample(rate)` limits Span callbacks and native records. A Layer's
`sample_rate()` can lower that Span/native ceiling, and Perfetto's `.sample(rate)`
also samples its own ordinary events. Decisions are deterministic and prefer the
trace ID, then task ID, then subject. With no explicit trace, a long-lived HTTPS
`ServeWorker` gives each TLS handshake a fresh per-connection subject, so
handshakes sample independently. With a local subscriber, registry rate zero
disables Span callbacks and the native tracer. `Metrics.events` still counts
ordinary events, while Metrics spans and `Metrics.runtime` receive nothing.

Console, file and Perfetto outputs have bounded record and byte queues. They
drop normal records when capacity runs out, preserving the WARN/ERROR reserve.
Inspect `subscriber.stats()`, including `accepted`, `dropped`, `errors`,
`callback_errors`, `runtime_dropped`, `pending_records`, and `pending_bytes`.
Dropped output records do not generate recursive logging.

## Flight Recorder

Use a recorder to investigate a slow request after it finishes. With
`X_TRACING=ON`, a recorder keeps recent native events in memory. The same
subscriber can drive multiple runtimes. Each snapshot covers all of them.
The recorder keeps numeric runtime records and trace, span and task IDs.
For distributed spans, `trace.bind` maps the local IDs to the high and low
words of the network trace ID. `span.begin` carries the parent span ID, role
and up to 256 bytes of the operation label. HTTP labels use the method and
registered route. RPC labels use the registered method. SQL client spans use
the fixed label `sql.query` and report zero on success or one on failure. Application spans
use the supplied name, so keep it free of sensitive data. `span.end` carries
the HTTP or gRPC status. An interrupted HTTP transfer has a zero status.
Use the file or Perfetto Layer alongside it for messages and named span fields.

Run the four-worker example from the repository root. It submits 64 children
that yield or wait on timers. The Python 3.9+ report uses the standard library
and opens offline. Perfetto can open the JSON file directly.

```sh
cmake -S . -B build-flight -G Ninja -DX_TRACING=ON -DCMAKE_CXX_STANDARD=20
cmake --build build-flight --target xpp_flight_recorder
build-flight/libxpp/xpp_flight_recorder batch.json
python3 tools/flight-recorder/report.py batch.json -o batch.html
```

### Request a snapshot

Configure one recorder on a single thread before registration. Copies share
the same configuration and binding. Keep a copy for taking snapshots.
Registering another recorder with the same subscriber or binding one handle
twice returns a build error. With `X_TRACING=OFF`, registration and snapshot
requests return `xErrno_NotSupported`.

```cpp
#include <cstdio>
#include <utility>

#include <xpp/runtime.h>
#include <xpp/tracing.h>

int main() {
    auto recorder = xpp::tracing::flight_recorder()
        .capacity_bytes(32 * 1024 * 1024)
        .history_ms(5000);
    auto built = xpp::tracing::registry().with(recorder).build();
    if (!built) return 1;
    auto subscriber = std::move(built).unwrap();
    auto runtime = xpp::Runtime::builder().workers(4).subscriber(subscriber).build();
    if (!runtime) return 1;
    runtime->block_on([] { return 42; });

    auto writing = recorder.snapshot("recent.json");
    auto saved = writing.await();
    if (!saved) {
        std::fprintf(stderr, "%s\n", saved.unwrap_err().message());
        return 1;
    }
    return subscriber.close().await() ? 0 : 1;
}
```

`snapshot(path)` copies the native path and freezes the history during the
call. The returned `Promise<io::Result<SnapshotInfo>>` waits for publication.
Inside a C++20 task use `co_await recorder.snapshot(path)`. A dropped wait
leaves the export running. Each recorder accepts one snapshot at a time.
Concurrent attempts report `EBUSY` through `raw_os_error()`.

The exporter merges events by monotonic timestamp and writes a temporary file
in the destination directory. A successful manual export atomically replaces
the requested file. Capturing preserves retained history for the next snapshot.
Use a distinct path for each live log, live Perfetto output and manual snapshot.

### Automatic capture

Set one or more thresholds before registering the recorder. This configuration
captures up to five seconds of history and collects 100 ms of follow-up events.

```cpp
auto recorder = xpp::tracing::flight_recorder()
    .history_ms(5000)
    .on_slow_poll_us(1000)
    .on_slow_request_ms(200)
    .on_late_timer_us(500)
    .post_trigger_ms(100)
    .cooldown_ms(30000)
    .max_files(8)
    .directory("traces");
```

- A threshold of zero disables that trigger. Poll and request durations are
  measured when the matching end arrives. Slow requests include HTTP client
  requests, server responses and [Service calls](service.md#tracing-and-cost)
  from first poll through queueing, retries and completion. Timer lateness uses
  the firing loop's clock.
- The first sampled event meeting a threshold pins the history. A second
  trigger during capture or cooldown increments `suppressed`. Cooldown starts
  at the trigger and defaults to 30 seconds. Manual snapshots bypass cooldown.
- Automatic captures require a directory. Registration can create its last
  component. The recorder keeps its most recent eight automatic files by
  default. Rotation remembers the paths and identities it published during
  this registration. Manual snapshots and previous runs have independent lifetimes.
- `recorder.flush()` waits for the current export. `recorder.close()` stops
  capture, shortens any remaining post-trigger interval and waits for publication.
  Subscriber barriers include the recorder. Await a barrier or snapshot to
  observe I/O errors before process exit. A successful retry clears the
  recorder's last export error.

### Capacity and interpretation

The default block budget is 16 MiB. Each shard needs at least four 4 KiB
blocks. The first argument of `registry().runtime_buffer(shards, per_shard)`
sets the shard count, eight by default. A quarter of each shard, rounded up,
is reserved for writes while history is pinned. A full rolling shard evicts
the least recently written block. A pinned shard drops incoming records when
its reserve fills.
The capture duration can therefore be shorter than `history_ms`. Set the
history window to zero to include all retained records.

The native sink writes compact binary events directly into preallocated blocks.
Each block carries the producer thread and a base time. A common task event
takes 16 bytes plus optional value and context words. The exporter uses
additional cursor storage proportional to the frozen block count. Manual-only
recording starts its exporter on the first snapshot. Automatic triggers start
it at registration so producers can signal it from inside runtime callbacks.

`recorder.sample(rate)` can further limit the registry's sample. Only sampled
events can trigger captures. The recorder keeps worker queue samples, steals,
spin intervals, park and wake boundaries, exhausted poll budgets, backend
polls and timer firings in its own history. These details bypass the live
delivery queue. A task submission carries its submitting task ID when available.

[`spawn_blocking`](promise/executor.md#run-blocking-tasks) records `work.submit`,
`work.begin`, `work.end` and `work.publish` with one subject and the submitting
task and span IDs when available. The interval from submit to begin measures
queueing and dispatch, including thread startup on a cold pool. Begin to end
measures the synchronous call. Rejected jobs and jobs cancelled in the queue
have only submit and publish records.

`SnapshotInfo` and the JSON `flightRecorder` object include the retained
interval, trigger time, subject, duration, effective sample rate, event count
and compact byte count. `overwritten` and `dropped` are cumulative.
`recorder.counters()` also reports accepted records, successful snapshots,
export errors, suppressed triggers and unmatched timing ends. Timed triggers
share a bounded table of start times. A collision that evicts a start can
leave its matching end unpaired.

The offline report separates ready time, polling, suspension and finalization.
Finalization covers cleanup through the last observed finish or result
publication, including time waiting for children. A cancellation during a
poll takes effect after that poll returns. A second enqueue during a steal
preserves the original queue wait. A wake during a poll makes a pending
task immediately ready. Poll share measures observed
poll intervals as a fraction of the window. Asterisks identify partial
intervals. The report selects the triggering task when its ID is available.
By default it embeds up to 4,096 tasks and 4,096 spans per input, keeping
the trigger and the longest-lived tasks. Each task shows up to 96 timeline
intervals. Worker totals and per-task durations use all observed intervals.

### Follow a request across processes

Use the tracing build above to run `libxpp/examples/distributed_tracing.cpp`
as a gateway and two downstream services. The Python driver checks sequential
and concurrent calls and saves one snapshot per process plus `traces/report.html`.

```sh
cmake --build build-flight --target xpp_distributed_tracing
python3 libxpp/bench/tracing/test_distributed.py \
  --xpp build-flight/libxpp/xpp_distributed_tracing --output traces
```

Select a trace ID in the report. The gateway's HTTP and gRPC client spans
share the gateway server span as their parent. The Python caller lies outside
the snapshots, so the gateway shows `Missing parent`. Select a span to see
its tasks and I/O. The report joins spans by full trace ID and parent span ID.
Each process measures durations on its own clock.

To inspect the same four traces in a running collector, add
`--otlp http://127.0.0.1:4318` to the Python command. Each process drains
its exporter before exiting. Compare the 28 span IDs with the offline report.

When the rolling window has overwritten a binding or a span boundary, the
report marks the gap. It leaves unbound spans with their source process.

Pass snapshots together to combine them. Use `--limit 0` to include all
tasks and spans.

```sh
python3 tools/flight-recorder/report.py traces/gateway.json traces/http.json \
  traces/grpc.json --limit 0 -o all.html
```

### Reproduce an RPC timeout

Build with `X_TRACING=ON` and `X_SIMULATION=ON`. The driver starts a caller,
gateway, and inventory service on loopback. It saves their snapshots and
checks the resulting trace.

```sh
cmake -S . -B build-flight -G Ninja -DX_TRACING=ON -DX_SIMULATION=ON -DCMAKE_CXX_STANDARD=20
cmake --build build-flight --target xpp_trace_capture xpp_trace_repro
python3 -B libxpp/bench/tracing/test_repro.py \
  --capture build-flight/libxpp/xpp_trace_capture \
  --repro build-flight/libxpp/xpp_trace_repro --output timeout-repro
```

Open `timeout-repro/report.html` and select the request. The first reservation
times out. The gateway waits for inventory to confirm cleanup, then sends a
second reservation that fails with `RESOURCE_EXHAUSTED`. The example's
inventory handler retains its permit when the first RPC is cancelled.

The simulation uses the same handlers and the configured 100 ms RPC budget,
with a 101 ms inventory delay chosen to trigger the timeout. The report
supplies the observed RPC order and statuses. The fixture supplies inputs,
initial state, and virtual timing. The driver records `fault.xsim`, replays
it strictly, and runs the corrected handler with the same inputs. The
corrected handler releases the permit during request teardown and admits the
second reservation. Changing the replay budget exercises the distinct
divergence outcome. See [Explore and replay](promise/simulation.md#explore-and-replay).

## Metrics

`Metrics metrics = xpp::tracing::metrics()` returns a copyable, thread-safe Layer
whose copies share counters. Register one copy with `.with(metrics)` and call
`metrics.snapshot()` after a flush to obtain a `MetricsSnapshot` by value.

- `events[5]` counts by `Level`; `runtime[xTraceKind_Count]` counts each native
  `xTraceKind`, excluding its exclusive `Count` bound.
- `spans_started`, `spans_closed`, `spans_active`, `enters`, `exits`, and
  `migrations` count Span lifecycle activity.
- `span_total_ns` sums completed Span lifetimes; `span_active_ns` sums entered
  intervals, including intervals still open at snapshot time. Because nested
  or overlapping re-entries can run on concurrent workers, active time may
  exceed wall-clock or completed Span time.
- `span_duration[32]` is a closed-Span histogram in microseconds: bucket 0 is
  `[0, 1)`, bucket `k` for `1 <= k <= 30` is `[2^(k-1), 2^k)`, and bucket 31 is
  overflow at `>= 2^30` µs.

Metrics uses `xMonoNs` for durations. A migrated Span means a later enter on a
different thread, never the initial enter. Closed Span tracking state is
removed; ordinary event and native counters are numeric and require no labels.

With native tracing enabled and a positive native rate, a Layer consuming
`on_runtime` gives the Subscriber an `xTracer`.
`runtime_buffer(shards, per_shard)` sets its bounded ring shards (default eight
of 2048 records; zero values are invalid). Producers map to a shard by thread ID,
so several threads can share one shard under its own lock. A full shard drops
that record without blocking producers and increments `runtime_dropped`, which
is separate from output Layer drops. A consumer thread drains batches while
preserving each record's monotonic timestamp and thread ID. An
`X_TRACING=OFF` build has no tracer, native records, or `runtime_dropped` source.

## Flush, close, and custom Layers

`subscriber.flush()` and `subscriber.close()` each return
`Promise<io::Result<void>>`. In `main()`, use the [runtime built above](#build-a-subscriber)
to wait for completion and check the result. Inside a task, return the promise
or use `co_await`.

```cpp
auto flushed = subscriber.flush();
auto done = runtime->block_on([&] { return std::move(flushed); });
if (!done) {
  std::fprintf(stderr, "flush failed: %s\n", done.unwrap_err().message());
  return 1;
}
```

The lambda returns the move-only Promise, so `Runtime::block_on` flattens it
and resolves to the `io::Result<void>` value. A successful flush dispatches all
previously accepted native records and writes output already admitted. Close
first stops admission, then drains and closes outputs. Both are safe as
operations on shared Subscriber handles. Runtime shutdown initiates one flush of
the Subscriber it selected at startup, does not wait for that flush's
result, and never closes any Subscriber. Await your own `subscriber.flush()` or
`subscriber.close()` to confirm completion or observe errors. Writer errors are
sticky and observed by subsequent barriers. Dropping one waiting Promise does
not cancel the underlying writer operation or another wait.

Custom Layers are ordinary C++ types with any supported subset of
`enabled(const Metadata&)`, `accepts(const Event&, const Context&)`,
`on_event(...)`, `on_owned_event(const Arc<OwnedEvent>&)`, Span callbacks,
`on_runtime(const xTraceRecord&)`, `open()`, `flush()`, `close()`, `stats()`, and
`sample_rate()`. Callbacks apply in registration order, can run concurrently,
and run outside registry locks. Their own mutable state must be thread-safe.
Exceptions are caught at the erased boundary and counted in `callback_errors`;
recursive dispatch into an active Layer is suppressed.

## Run the example

Configure separate C++11 and C++20 builds as shown in the
[libxpp overview](./#build-the-example-applications), then:

```sh
cmake --build build11 --target xpp_tracing
build11/libxpp/xpp_tracing
build11/libxpp/xpp_tracing --log service.jsonl --trace trace.json --sample 0.5
```

Without arguments the example emits only to the console: no files are created.
It uses `--log FILE` for append-only JSON lines, `--trace FILE` for a truncated
Perfetto file, and `--sample RATE` for a finite Perfetto sampling rate from zero
to one. `--sample` requires `--trace`. Identical `--log` and `--trace` paths
are rejected before `registry().build()` opens either output. On POSIX,
references to the same existing inode are also rejected, including hard links,
symbolic links, and equivalent spellings such as `./A`; the log is not
truncated before the conflict is reported.

The example also adds Metrics, explicitly checks `build()`, `flush()`, and
`close()` errors, and finishes with `value=42 errors=1` followed by its Span and
loss statistics. The recorded `example failure` ERROR is deliberate.

## Related

- [Runtime and tasks](promise/executor.md)
- [Task scopes and cancellation](promise/structured.md)
- [I/O errors](io/error.md)
- [Prompt and result handling](result.md)
- [Example source on GitHub](https://github.com/mivinci/x/blob/main/libxpp/examples/tracing.cpp)
