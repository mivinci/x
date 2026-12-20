# dns.h — Asynchronous DNS Resolution

## Introduction

`dns.h` offloads `getaddrinfo()` to the event loop's thread pool. Completion callbacks run on the event loop thread, keeping libx's single-threaded callback model. A query can be cancelled before dispatch.

## Design Philosophy

1. **Thread-Pool Offload** — `getaddrinfo()` runs on a worker via `xWorkSubmit()`, reusing the event loop's task system instead of a dedicated DNS thread.

2. **Event-Loop-Thread Callbacks** — Completion and cancellation callbacks run on the loop thread, so user code needs no synchronization.

3. **Linked-List Result** — Each `xDnsAddr` preserves the full `getaddrinfo()` entry: address, length, family, socket type, and protocol.

4. **Managed Cancellation** — `xDnsResolveManaged()` supports cleanup on cancellation and loop destruction. `xDnsResolve()` is its convenience wrapper with no cancellation callback.

5. **IP Literal Fast Path** — IPv4 and IPv6 literals are detected with `inet_pton()`; `AI_NUMERICHOST` is added so `getaddrinfo()` skips DNS lookup.

## Architecture

```mermaid
sequenceDiagram
    participant App as Application
    participant EL as Event Loop Thread
    participant TP as Thread Pool Worker

    App->>EL: xDnsResolveManaged("127.0.0.1", ...)
    EL->>TP: xWorkSubmit(NULL, work_fn, done_fn, on_cancel, arg)
    Note over TP: getaddrinfo() (blocking)
    TP-->>EL: work result queued
    alt Completed before cancellation or destroy
        EL->>App: callback(result, arg)
    else Cancelled or loop destroyed
        EL->>App: on_cancel(arg) if supplied
    end
```

## API Reference

### Core Functions

| Function | Signature | Description |
| --- | --- | --- |
| `xDnsResolve` | `xDnsQuery xDnsResolve(const char *hostname, const char *service, const struct addrinfo *hints, xDnsCallback callback, void *arg)` | Start async DNS resolution without cancellation cleanup |
| `xDnsResolveManaged` | `xDnsQuery xDnsResolveManaged(const char *hostname, const char *service, const struct addrinfo *hints, xDnsCallback callback, xDnsCancelFunc on_cancel, void *arg)` | Resolve with exactly-once completion or cancellation cleanup |
| `xDnsCancel` | `void xDnsCancel(xDnsQuery query)` | Cancel a pending query on the submitting loop |
| `xDnsResultFree` | `void xDnsResultFree(xDnsResult *result)` | Free a result and its address list |

### Types

| Type | Description |
| --- | --- |
| `xDnsQuery` | Opaque pending-query handle |
| `xDnsResult` | `error` plus the linked list of `xDnsAddr` entries |
| `xDnsAddr` | One resolved address and its `getaddrinfo()` metadata |
| `xDnsCallback` | `void (*)(xDnsResult *result, void *arg)` |
| `xDnsCancelFunc` | `void (*)(void *arg)` |

### xDnsResult Fields

| Field | Type | Description |
| --- | --- | --- |
| `error` | `xErrno` | `xErrno_Ok` on success; an error code otherwise |
| `addrs` | `xDnsAddr *` | Resolved addresses, or `NULL` (including on failure and empty success) |

### xDnsAddr Fields

| Field | Type | Description |
| --- | --- | --- |
| `addr` | `struct sockaddr_storage` | Resolved socket address |
| `addrlen` | `socklen_t` | Length of `addr` |
| `family` | `int` | `AF_INET` or `AF_INET6` |
| `socktype` | `int` | `SOCK_STREAM` or `SOCK_DGRAM` |
| `protocol` | `int` | `IPPROTO_TCP` or `IPPROTO_UDP` |
| `next` | `xDnsAddr *` | Next address, or `NULL` |

### Parameters

| Parameter | Required | Description |
| --- | --- | --- |
| `hostname` | Yes | Hostname or IP literal (non-empty) |
| `service` | No | Port or service string (e.g. `"443"`), or `NULL` |
| `hints` | No | `addrinfo` hints; `NULL` defaults to `AF_UNSPEC` with `SOCK_STREAM` |
| `callback` | Yes | Completion callback (non-`NULL`) |
| `on_cancel` | No | Cleanup callback for cancellation or loop destruction |
| `arg` | No | Context forwarded to `callback` and `on_cancel` |

Call the submission APIs with the owning event loop entered via `xEventLoopEnter(loop)`, and cancel on that same entered loop. `xDnsResolve()` and `xDnsResolveManaged()` copy the hostname and service. A non-`NULL` return transfers `arg` to the loop; a `NULL` return leaves it with the caller and invokes neither callback.

### Managed Lifecycle

After `xDnsResolveManaged()` returns a handle, the loop invokes **exactly one** completion path: `callback` on completion, or `on_cancel` when supplied and cancellation or loop destruction wins.

- **Success or error result** — `callback(result, arg)` runs on the loop thread. `result` may be `NULL` if allocation failed; otherwise the callee owns it and must call `xDnsResultFree(result)`. A successful lookup can still have `addrs == NULL` (empty result).
- **Cancellation** — `xDnsCancel(query)` suppresses `callback` when accepted. `on_cancel(arg)` runs later on the loop thread, after any running worker releases the request. It may arrive after `xDnsCancel()` returns. If cancellation wins, the worker's result is freed internally, not passed to `callback`.
- **Loop destruction** — an undispatched query selects `on_cancel(arg)` during destruction. Destroy-time cleanup must not call back into the loop being destroyed.
- **Handle expiry** — the handle expires on cancellation, callback entry, or loop destruction.

`xDnsResolve()` behaves the same without `on_cancel`: cancellation or loop destruction releases the result without invoking user code.

## Usage Examples

### Basic Resolution (C99)

The IPv4 and IP literal examples below reuse these headers and `on_resolved`. The callback frees each result. `X_RUN_DEFAULT` returns after the last request finishes, so one lookup can complete while another is still pending.

```c
#include <arpa/inet.h>
#include <stdio.h>

#include <x/base/event.h>
#include <x/net/dns.h>

static void on_resolved(xDnsResult *result, void *arg) {
  (void)arg;
  if (!result || result->error != xErrno_Ok) {
    fprintf(stderr, "DNS failed: %d\n", result ? result->error : xErrno_NoMemory);
    xDnsResultFree(result);
    return;
  }
  for (xDnsAddr *a = result->addrs; a; a = a->next) {
    char buf[INET6_ADDRSTRLEN];
    const void *src = a->family == AF_INET
                        ? (const void *)&((struct sockaddr_in *)&a->addr)->sin_addr
                        : (const void *)&((struct sockaddr_in6 *)&a->addr)->sin6_addr;
    inet_ntop(a->family, src, buf, sizeof(buf));
    printf("  %s (family=%d)\n", buf, a->family);
  }
  xDnsResultFree(result);
}

int main(void) {
  xEventLoop loop = xEventLoopCreate();
  if (!loop) return 1;
  xEventLoopEnter(loop);
  if (!xDnsResolve("127.0.0.1", "8080", NULL, on_resolved, loop)) {
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 1;
  }
  xEventLoopRun(loop, X_RUN_DEFAULT);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  return 0;
}
```

### IPv4-Only Resolution (C99)

```c
int main(void) {
  struct addrinfo hints = {0};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;

  xEventLoop loop = xEventLoopCreate();
  if (!loop) return 1;
  xEventLoopEnter(loop);
  if (!xDnsResolve("127.0.0.1", "8080", &hints, on_resolved, loop)) {
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 1;
  }
  xEventLoopRun(loop, X_RUN_DEFAULT);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  return 0;
}
```

### Cancelling a Query (C99)

Use the same headers as the first example. Call `cancel_demo()` from `main()`.

```c
struct State {
  int completed;
  int cancelled;
};

static void on_result(xDnsResult *result, void *arg) {
  ++((struct State *)arg)->completed;
  xDnsResultFree(result);
}

static void on_cancel(void *arg) {
  ++((struct State *)arg)->cancelled;
}

static void cancel_demo(void) {
  xEventLoop loop = xEventLoopCreate();
  if (!loop) return;
  xEventLoopEnter(loop);

  struct State state = {0};
  xDnsQuery query = xDnsResolveManaged(
      "127.0.0.1", "8080", NULL, on_result, on_cancel, &state);
  if (query) {
    xDnsCancel(query);
    xEventLoopRun(loop, X_RUN_DEFAULT);
  }

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}
```

`on_cancel()` only records state; it does not call back into the loop because it may also run during loop destruction. The completion callback is suppressed when cancellation wins, and the worker's result is freed internally. Keep `arg` alive until the loop dispatches either path.

### IP Literal (C99)

```c
int main(void) {
  xEventLoop loop = xEventLoopCreate();
  if (!loop) return 1;
  xEventLoopEnter(loop);
  if (!xDnsResolve("127.0.0.1", "8080", NULL, on_resolved, loop) ||
      !xDnsResolve("::1", "8080", NULL, on_resolved, loop)) {
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 1;
  }
  xEventLoopRun(loop, X_RUN_DEFAULT);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  return 0;
}
```

Both use `AI_NUMERICHOST` and avoid a DNS lookup.

## Thread Safety

| Operation | Thread Safety |
| --- | --- |
| `xDnsResolve()` | Call with the owning loop entered |
| `xDnsResolveManaged()` | Call with the owning loop entered |
| `xDnsCancel()` | Call on the submitting loop while pending |
| `xDnsResultFree()` | Result owner only; `NULL` is safe |
| `xDnsCallback` / `xDnsCancelFunc` | Invoked on the event loop thread |

## Error Handling

| Scenario | Behavior |
| --- | --- |
| No loop entered, `NULL`/empty hostname, or `NULL` callback | Returns `NULL`; `arg` stays with caller |
| Allocation or work submission failure | Returns `NULL`; no callback runs |
| `getaddrinfo()` failure | `error != xErrno_Ok`; `addrs == NULL` |
| Successful lookup with no valid entries | `error == xErrno_Ok`; `addrs == NULL` |
| Cancelled query | `callback` is suppressed; `on_cancel` runs when supplied |
| Result allocation failure | `callback` receives `NULL` `result` or `error == xErrno_NoMemory` |

## Best Practices

- Enter the loop before submitting or cancelling, and leave before destroying it.
- In `callback`, check for `NULL` and `result->error == xErrno_Ok` before iterating `addrs`; handle an empty list.
- Always call `xDnsResultFree(result)` for a non-`NULL` result received by `callback`.
- Use `xDnsResolveManaged()` when `arg` must be released on every path, and keep it alive until `callback` or `on_cancel` returns.
- Call `xDnsCancel()` at most once while the query is pending; do not reuse the handle afterward.
- Pass `NULL` hints to accept the defaults, which suit HTTP and WebSocket connections.
- `xDnsCancel(NULL)` is a safe no-op.

## Implementation Details

### Internal Request Lifecycle

```mermaid
stateDiagram-v2
    [*] --> Queued: xDnsResolveManaged() returns handle
    Queued --> Working: Thread pool runs getaddrinfo()
    Queued --> Cancelled: xDnsCancel() before start
    Working --> Completed: getaddrinfo() returns
    Working --> Cancelled: xDnsCancel() while running
    Completed --> Delivered: callback(result, arg)
    Completed --> Cancelled: xDnsCancel() or loop destroy
    Cancelled --> Cleaned: on_cancel(arg) on loop thread
    Delivered --> [*]
    Cleaned --> [*]
```

### Error Mapping

| `getaddrinfo()` code | `xErrno` | Meaning |
| --- | --- | --- |
| `0` | `xErrno_Ok` | Success |
| `EAI_NONAME` | `xErrno_DnsNotFound` | Host not found |
| `EAI_AGAIN` | `xErrno_DnsTempFail` | Temporary failure |
| `EAI_MEMORY` | `xErrno_NoMemory` | Out of memory |
| Other | `xErrno_DnsError` | DNS error |

### IP Literal Detection

The worker checks the hostname with `inet_pton()` before `getaddrinfo()`. A literal adds `AI_NUMERICHOST`, skipping DNS lookup.
