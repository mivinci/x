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
filters, and `unwrap_err().message()` gives an `io::Error`'s display message:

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
xpp::Runtime runtime(2, subscriber);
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

This is the example's structure. The Span is created on `Runtime::block_on`,
inside the Runtime's default Subscriber, before the lazy Promise is returned:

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

int value = runtime.block_on(run);
```

`Promise<T>::instrument(span)` enters the Span around each poll and promise
destruction, restoring the previous binding afterward. Applying it to the
completed lazy/then chain covers both stages without leaking the Span into a
sibling branch. With `X_TRACING=ON`, an `xpp::work` callable carries the
Subscriber and Span that were active when the work was created, including when
it runs later on a work-pool thread and during its cleanup. With
`X_TRACING=OFF`, no Span is installed around the work callable.

`Runtime(subscriber)` and `Runtime(threads, subscriber)` install an explicit
Subscriber default. A Runtime created without a non-empty explicit Subscriber
adopts the process default from `set_global_default(subscriber)`. `block_on`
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

## Perfetto, sampling, and backpressure

`perfetto(path)` writes a Chrome Trace Event JSON array suitable for
[Perfetto UI](https://ui.perfetto.dev). It truncates the file on open, supports
`.capacity(records, bytes)` (8192 records and 8 MiB by default), and
`.sample(rate)` in `[0, 1]`. Span and native scheduler records require
`X_TRACING=ON`; an off build emits ordinary event instants with zero tracing
IDs. Perfetto captures producer timestamps and thread IDs before queueing, so
later writer thread activity does not distort the trace.

Sampling on a Perfetto Layer is local to that Layer. Registry `.sample(rate)`
limits Span creation and native records, not ordinary event logging; a Layer's
`sample_rate()` can lower that Span/native ceiling, and Perfetto's `.sample(rate)`
also samples its own ordinary events. Decisions are deterministic and prefer the
trace ID, then task ID, then subject. With no explicit trace, a long-lived HTTPS
`ServeWorker` gives each TLS handshake a fresh per-connection subject, so
handshakes sample independently. Registry rate zero disables Span callbacks and
opens no native tracer: `Metrics.events` still counts ordinary events, while
Metrics spans and `Metrics.runtime` receive nothing.

Every output has bounded record and byte queues. Normal records are dropped when
their remaining capacity is exhausted, leaving the WARN/ERROR reserve usable.
Inspect `subscriber.stats()`, including `accepted`, `dropped`, `errors`,
`callback_errors`, `runtime_dropped`, `pending_records`, and `pending_bytes`.
Dropped output records do not generate recursive logging.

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
`Promise<io::Result<void>>`; drive these through a Runtime and inspect the
result. Do not block on them from a worker:

```cpp
auto flushed = subscriber.flush();
auto done = runtime.block_on([&] { return std::move(flushed); });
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
the Subscriber it selected at construction, does not wait for that flush's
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
