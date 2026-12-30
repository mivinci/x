# Service

A service wraps a callable in a reusable request policy. The same code can
limit an HTTP route, a client operation or a local async function. Include
`<xpp/service.h>`. The API works in C++11, including builds with
`-fno-exceptions`.

```cpp
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/service.h>

int main() {
  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) return 1;
  auto lookup = xpp::service([](int id) {
    return xpp::after(2).then([id] { return id * 10; });
  }).concurrency_limit(128).buffer(256).timeout(3000).load_shed();

  auto reply = runtime->block_on([&] { return lookup(7); });
  if (reply.is_err()) return 1;
  return reply.unwrap() == 70 ? 0 : 1;
}
```

On the [caller's loop](promise/executor.md#start-a-runtime), `lookup(7)` captures
its argument by value and returns a lazy `Promise<ServiceResult<int>>`.
The first poll starts the timeout and attempts admission. Up to 128 calls
can run and 256 more can wait. With all 384 places occupied, the next call
returns `ServiceErrorKind::Overloaded` immediately.

## Results and ownership

| Handler returns | The call resolves to |
| --- | --- |
| `T` or `Promise<T>` | `ServiceResult<T>` |
| `Result<T, E>` or `Promise<Result<T, E>>` | `ServiceResult<T, E>` |
| `void` or `Promise<void>` | `ServiceResult<void>` |
| An existing `ServiceResult<T, E>`, optionally in a promise | `ServiceResult<T, E>` |

`ServiceResult<T, E>` is `Result<T, ServiceError<E>>`. Check `is_err()`, then
inspect `unwrap_err().kind()`. Only `Handler` carries an application error.
Read it with `cause()` or move it out with `std::move(error).cause()`.
Runtime failures such as rejected submissions and aborted joins propagate
through the promise. Add [`.into_result()`](promise/error.md#handle-a-runtime-failure) to
handle them separately.

Service copies share the handler and the configured limits. The handler
can own move-only state. The service holds it at a stable address until
the returned operation is destroyed, including a coroutine that borrows
its closure. The polling task invokes the handler and can migrate between
polls. Synchronize mutable captures across concurrent calls. Keep the owners
of borrowed arguments such as `Str` or `Span<T>` alive throughout the call.

## Admission and cancellation

Use `ServicePolicy` to share limits between different handlers. Changing a
setting on one copy replaces that setting for future calls on that copy.
Previously created calls retain their configuration. Configure the handle
before sharing it among threads.

```cpp
#include <xpp/service.h>
#include <xpp/test/runtime.h>

int main() {
  xpp::test::Runtime rt;
  auto policy = xpp::ServicePolicy().concurrency_limit(1).buffer(1).load_shed();
  auto slow = policy.wrap([] { return xpp::after(10); });
  auto fast = policy.wrap([] { return 7; }).timeout(3);

  auto active = rt.spawn(slow);
  rt.run_until_idle();
  auto queued = rt.spawn(fast);
  rt.run_until_idle();
  auto excess = fast().await();
  if (excess.is_ok() || excess.unwrap_err().kind() != xpp::ServiceErrorKind::Overloaded)
    return 1;
  rt.advance(3);
  auto expired = queued.join().await();
  if (expired.is_ok() || expired.unwrap_err().kind() != xpp::ServiceErrorKind::TimedOut)
    return 2;
  rt.advance(7);
  return active.join().await().is_ok() && fast().await().is_ok() ? 0 : 3;
}
```

- `concurrency_limit(n)` requires a positive count. With just this limit,
  excess calls wait on the shared [semaphore](promise/tasks.md#permit-ownership-and-fifo-order).
  The FIFO orders waiters by registration. Releasing a permit reserves it
  for the oldest waiter before waking that waiter.
- `buffer(n)` bounds the number waiting behind a concurrency limit. A full
  queue rejects the next arrival. `load_shed()` selects a zero-length queue
  when the policy has no explicit buffer. An explicit buffer takes precedence
  in either configuration order.
- `timeout(ms)` covers queueing, handler execution and all retry delays. A zero
  timeout rejects before handler invocation. At the exact deadline, expiry
  wins. Long synchronous code runs to the next poll boundary, where the
  service checks the clock again. Use [cooperative checkpoints](promise/structured.md#cooperative-scheduling)
  in long loops.
- `service_deadline_ns()` exposes the earliest enclosing service or task
  deadline as an `Option<uint64_t>` in the runtime's monotonic clock domain.
  Nested calls and scoped children inherit that budget. Keep time-based
  limits in one clock domain. A [paused test runtime](promise/timers.md#test-with-a-paused-clock)
  has its own clock.
- Dropping a queued call removes it or transfers an assigned slot. Dropping
  an active call destroys its child promise before releasing the permit.
  An abandoned or failed attempt also requests abort for scoped children
  it submitted. Their parent scope owns the cleanup barrier. On success,
  scoped children stay with that parent, which allows an HTTP response
  producer to continue streaming.
- `handle.cancel()` is cooperative. Handlers can await `task::cancelled()`.
  `handle.abort()` ends a pending task at a poll boundary. A detached task
  created with `xpp::spawn` has an independent lifetime. See
  [structured cancellation](promise/structured.md#cancellation).

## Retries, rate limits and recovery

Opt into retries only for idempotent operations with copyable arguments.
The predicate sees the original application error. A retry releases the
running slot, waits, then competes for a fresh slot. The first retry waits
the configured delay. Each successive delay doubles within the same
deadline. A zero delay uses the task's cooperative budget. Policy rejections
and runtime failures end the call.

```cpp
#include <utility>

#include <xpp/http/client.h>
#include <xpp/service.h>
#include <xpp/string.h>

xpp::Promise<xpp::ServiceResult<xpp::http::Response, xpp::http::Error>>
read_item(xpp::http::Client client, xpp::String url) {
  auto get = xpp::service([client](xpp::String address) mutable {
    return client.get(address);
  }).timeout(1000).retry(2, 25, [](const xpp::http::Error &error) {
    return error.status() &&
           error.status().unwrap() == xpp::http::StatusCode::ServiceUnavailable;
  });
  return get(std::move(url));
}
```

`rate_limit(count, window_ms)` starts a fixed window on the first admitted
attempt. Both parameters must be positive. Each start, including a retry,
uses one credit. Exhaustion returns `RateLimited`. An attempt consumes a
credit after obtaining concurrency and circuit admission.

`circuit_breaker(failures, cooldown_ms)` opens on that many consecutive
handler errors or execution timeouts. A success resets the streak.
Queue timeouts, cancellations and rejections leave the streak alone.
While open the service returns `CircuitOpen`. After the cooldown one caller
may probe. Success closes the circuit, failure starts another cooldown,
and cancellation makes the probe available again. A late completion from
before the circuit opened cannot change the new state.

`xpp::round_robin(std::move(endpoints))` accepts a nonempty `xpp::Vec<Handler>`.
Each invocation takes one atomic ticket. Copies share the cursor. Wrapping
this dispatcher with `xpp::service` selects the next endpoint on every
admitted attempt, including retries. Configure each endpoint separately
before wrapping the dispatcher if each needs its own circuit.

## HTTP

Include `<xpp/http/service.h>`. Use `http::service_layer(policy)` to apply
a shared policy to router dispatches. Use `http::service_handler(endpoint)`
for a single handler accepting `Request`. It can return `Response` or
`http::Result<Response>` directly or in a promise. The adapter keeps the
original request task, so [`request.scope()`](http/server.md#handler-execution)
is available in a server handler.

```cpp
#include <xpp/http/service.h>
#include <xpp/string.h>

xpp::http::Router catalog() {
  namespace http = xpp::http;
  auto policy = xpp::ServicePolicy().concurrency_limit(64).buffer(32).timeout(500);
  http::Router router;
  router.layer(http::service_layer(policy));
  router.route("GET /items/:id", [](http::Request, xpp::String id) {
    return http::Response::ok(id);
  });
  router.route("GET /health", http::service_handler([](http::Request) {
    return xpp::resolve(http::Response::ok("ok"));
  }));
  return router;
}
```

Each HTTP/2 or HTTP/3 request competes independently. The running permit
covers the handler through response creation, including any request-body
reads. The server sends a streaming response afterwards. The listener's
`queue_capacity` controls TCP connections separately. An incoming `Request`
owns a move-only body. For retries, build a fresh outbound request from
owned, replayable values.

Use `http::streaming_service_handler(endpoint)` to keep a concurrency permit
through a channel-backed response. The [body](http/body.md#resource-lifetime)
releases it on EOF, transfer error or drop. Buffered responses release the
permit when the handler returns. The timeout, circuit decision and
`service.end` event still cover the call through response creation.
See the [reverse proxy](http/proxy.md) for a shared multi-worker policy.

| Outcome | HTTP adapter |
| --- | --- |
| `Overloaded` or `CircuitOpen` | 503 Service Unavailable |
| `RateLimited` | 429 Too Many Requests |
| `TimedOut` | 504 Gateway Timeout |
| `Handler` with `http::Error` | Propagates the original `Err` to the router |

## Service lifecycle

Use `xpp::ServiceGroup<E>` to start long-running services together. Each
factory takes a `ServiceContext` and returns `Result<void, E>` or its promise.
`add` stores the factory. The first poll of `run` starts the group on the
polling loop. Each service calls `ready()` once it can accept work. The
group's `on_ready` runs once after every member is ready.

This C++11 program serves a banner on a single POSIX event loop. Send
`SIGHUP` to replace the banner from a local file. Each response owns its
snapshot. A failed read or a size outside 1–1024 bytes keeps the previous
banner. Send `SIGINT` or `SIGTERM` to stop both services.

```cpp
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/fs/file.h>
#include <xpp/http/error.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>
#include <xpp/http/server.h>
#include <xpp/io/error.h>
#include <xpp/net/tcp.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/service.h>
#include <xpp/signal.h>
#include <xpp/vec.h>

int main() {
  xpp::EventLoop loop;
  xpp::WaitScope wait(loop);
  auto stop = xpp::signal::listen_shutdown();
  auto reload = xpp::signal::listen(SIGHUP);
  auto bound = xpp::net::TcpListener::bind("127.0.0.1:0").await();
  if (!stop || !reload || !bound) return 1;
  auto banner = xpp::Bytes::from("Welcome");
  xpp::ServiceGroup<xpp::http::Error> services;
  XPP_IF_SOME(address, bound->local_addr()) {
    unsigned port = address->port();
    services.startup_timeout(3000).on_ready([port] {
      std::printf("Ready on port %u\n", port);
      std::fflush(stdout);
    });
  } else {
    return 1;
  }
  services.add([&](xpp::ServiceContext service) {
    xpp::http::ServeOptions options;
    options.on_ready = [service] { service.ready(); };
    options.shutdown = service.shutdown();
    return xpp::http::serve(std::move(*bound), [&banner] {
      xpp::http::Router routes;
      routes.route("GET /", [&banner](xpp::http::Request) {
        return xpp::http::Response::ok(banner);
      });
      return routes;
    }, std::move(options));
  });
  services.add([&](xpp::ServiceContext service) {
    auto updates = xpp::repeat_while([&] {
      return reload->recv().then([](int) { return xpp::fs::read("banner.txt"); })
        .then([&banner](xpp::io::Result<xpp::Vec<uint8_t>> result) {
          XPP_IF_OK(data, result) {
            if (!data->empty() && data->len() <= 1024) {
              banner = xpp::Bytes::from(std::move(*data));
              return true;
            }
          }
          std::fputs("Rejected banner update\n", stderr);
          return true;
        });
    });
    service.ready();
    return xpp::race(service.shutdown(), std::move(updates))
      .then([] { return xpp::http::Result<void>(xpp::ok); });
  });
  auto result = std::move(services).run(stop->token().cancelled(), 2000).await();
  return result ? 0 : 2;
}
```

`listen` and `listen_shutdown` register immediately on the current loop.
Keep the handles alive through the drain. Multiple signals can coalesce.
`recv()` returns the signal number and `token()` records the first delivery.
Closing the handle cancels pending receives. See [POSIX signal delivery](../libx/base/event.md#watching-posix-signals).

If shutdown is already ready, the group skips startup. A failed service,
an early exit or a startup timeout signals all siblings to stop. The
second argument to `run` gives them a grace period in milliseconds starting
at that point or at normal shutdown. When it expires the group aborts
outstanding work. The [task scope](promise/structured.md#joining-a-subtree)
waits for cleanup before returning. Dropping a running group requests cancellation.

On error, `result.unwrap_err().kind` identifies `Empty`, `StartupTimeout`,
`Exited`, `Service` or `DrainTimeout`. For `Service`, `cause` holds the first
service error even if a sibling later exceeds its grace period.
For multi-worker handlers, publish validated settings through a
[watch channel](channels/watch.md). For certificate changes on a shared
TLS context, use [TlsContext::reload](net/tls.md#reloading-credentials).

## Tracing and cost

With `X_TRACING=ON`, an active subscriber receives `service.begin`,
`service.queue`, `service.admit`, `service.retry` and `service.end`.
Their shared `subject` identifies one call across attempts and workers.
Queue and admission events carry a one-based attempt number. The retry
event carries the delay in milliseconds. The end value distinguishes
success (0), handler failure (1), overload (2), timeout (3), rate limiting
(4), open circuit (5), cancellation or drop (6) and runtime failure (7).
[Flight Recorder](tracing.md#automatic-capture) includes the entire call
in `on_slow_request_ms`.

The policy uses one typed promise node per call. Configuration allocates
shared state up front. The built-in policies use direct calls within that
node. The promise driver still polls the node and any asynchronous handler
through the usual virtual interface. A contended wait uses a semaphore
waiter. A deadline arms a timer
only when work suspends. Backoff reuses the timer slot. The handler's own
promises, task submissions and copies of request data have their usual
costs. Run `service_bench` in a Release build with `XPP_BUILD_BENCHMARKS=ON`
to measure ready calls and batches with one or four workers.

### Measurement on 2026-12-28

The benchmark used Apple M4, macOS 27.0.1, Apple Clang 21, C++20,
`-O3 -DNDEBUG -fno-exceptions`, OpenSSL, fibers enabled and `X_TRACING=OFF`.
Each number is the median of nine repetitions. A ready call increments one
integer. The batch uses one producer and 256 tasks per iteration. Each
handler yields once. Timing covers submission through the final join.

| Policy | Ready, ns/call | 1 worker, million calls/s | 4 workers, million calls/s |
| --- | ---: | ---: | ---: |
| Baseline, lazy call or direct spawn | 8.35 | 7.11 | 3.06 |
| Service | 22.22 | 5.26 | 2.82 |
| 128 running, 256 waiting | 25.44 | 4.72 | 2.51 |
| Add a 3 s deadline | 55.62 | 1.96 | 2.28 |
| Add rate limit, circuit and retry | 74.86 | 2.01 | 1.75 |

The final row exercises first-attempt success. Workers share the limiter
and circuit. These short tasks include scheduling and synchronization
costs. Measure the actual handler when sizing a worker pool.

An independent Linux ARM64 probe used GCC 12.2, C++11, `-O3` and
`-fno-exceptions`. After 32 warm-up calls, one million ready calls with
all policies used zero additional heap allocations on the calling thread.
For 10,000 sequential calls yielding once, the direct handler, Service,
and Service with a deadline each used 20,000 heap allocations.
The probe counted C allocation calls and C++ `new` after setup. Concurrent
requests, larger payloads and a cold [promise cache](promise/internals.md)
can require additional allocations.

## Run the example

```sh
cmake --build build --target xpp_service
./build/libxpp/xpp_service
```

The example sends three reads to two replicas using a paused clock.
The first read retries after an unavailable replica, the second runs
during backoff and the third encounters a full queue.
