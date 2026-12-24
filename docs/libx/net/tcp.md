# tcp.h — Async TCP Connection, Connector & Listener

## Introduction

`tcp.h` provides three async TCP building blocks on top of libx's event loop:

- **xTcpConn** — a thin resource wrapper that pairs an `xSocket` with an `xTransport`, plus convenience `Recv`/`Send`/`SendIov` helpers.
- **xTcpConnect** / **xTcpConnectManaged** — async connectors that perform DNS → socket → non-blocking connect → optional TLS handshake, delivering a ready-to-use `xTcpConn` via callback or releasing pending state on loop destruction.
- **xTcpListener** — an async listener that accepts connections (with optional TLS) and delivers each as an `xTcpConn`.

All callbacks run on the event loop thread, consistent with the rest of libx.

## Design Philosophy

1. **Resource Wrapper, Not Callback Framework** — Unlike `xWsCallbacks`, we intentionally do **not** provide `on_data` / `on_close` callbacks at the TCP layer. WebSocket callbacks work well because the protocol defines message boundaries, close handshakes, and ping/pong — the library does real work before invoking user code. Raw TCP is a byte stream with no framing; an `on_data` callback would still deliver arbitrary fragments, leaving the user to reassemble and parse — no better than calling `xTcpConnRecv` directly. Instead, users register their own `xSocketFunc` callback via `xSocketSetCallback()` and drive I/O with `xTcpConnRecv` / `xTcpConnSend`.

2. **Transport Transparency** — `xTcpConn` wraps an `xTransport` vtable. For plain TCP, `read`/`writev` map to `read(2)`/`writev(2)`. For TLS, they map to `SSL_read`/`SSL_write`. The `Recv`/`Send`/`SendIov` helpers hide this detail so users never need to reach into `xTransport` internals.

3. **Full Async Connector Pipeline** — `xTcpConnect` chains DNS resolution → socket creation → non-blocking `connect()` → optional TLS handshake into a single async operation with a timeout. Each phase is driven by event loop callbacks. `xTcpConnectManaged` adds a loop-shutdown cleanup callback for caller-owned state.

4. **Ownership Transfer** — `xTcpConnTakeSocket` and `xTcpConnTakeTransport` allow higher-level protocols (e.g. WebSocket upgrade) to extract the underlying resources without closing them.

## Architecture

### Connector State Machine

```mermaid
stateDiagram-v2
    [*] --> DNS: xTcpConnect() / xTcpConnectManaged()
    DNS --> TcpConnect: resolved
    DNS --> Failed: DNS error

    TcpConnect --> TlsHandshake: connected + TLS configured
    TcpConnect --> Succeed: connected (plain TCP)
    TcpConnect --> Failed: connect error

    TlsHandshake --> Succeed: handshake done
    TlsHandshake --> Failed: handshake error

    Succeed --> [*]: callback(conn, Ok)
    Failed --> [*]: callback(NULL, err)

    note right of DNS: Async via xDnsResolve
    note right of TcpConnect: Non-blocking connect()
    note right of TlsHandshake: Async SSL_do_handshake

    DNS --> Cancelled: loop destroyed
    TcpConnect --> Cancelled: loop destroyed
    TlsHandshake --> Cancelled: loop destroyed
    Cancelled --> [*]: on_cancel(arg) if supplied
```

### Listener Accept Flow

```mermaid
sequenceDiagram
    participant EL as Event Loop
    participant L as xTcpListener
    participant PC as PendingConn (TLS only)
    participant App as User Callback

    EL->>L: xEvent_Read (new connection)
    L->>L: accept()

    alt Descriptor callback
        L->>App: fd_callback(listener, fd, addr, len, arg)
    else Plain TCP
        L->>App: callback(listener, conn, addr)
    else TLS
        L->>PC: create PendingConn
        loop Handshake rounds
            EL->>PC: xEvent_Read / xEvent_Write
            PC->>PC: SSL_do_handshake()
        end
        PC->>App: callback(listener, conn, addr)
    end
```

### xTcpConn Resource Ownership

```mermaid
graph LR
    CONN["xTcpConn"]
    SOCK["xSocket<br/>(event loop registration)"]
    TP["xTransport<br/>(plain / TLS vtable)"]
    FD["fd"]

    CONN --> SOCK
    CONN --> TP
    SOCK --> FD

    style CONN fill:#4a90d9,color:#fff
    style SOCK fill:#50b86c,color:#fff
    style TP fill:#f5a623,color:#fff
```

`xTcpConnClose()` destroys in order: transport → socket → conn shell. Use `xTcpConnTakeSocket()` / `xTcpConnTakeTransport()` to extract resources before closing.

## API Reference

### xTcpConn — Connection

| Function | Signature | Description |
| --- | --- | --- |
| `xTcpConnRecv` | `ssize_t xTcpConnRecv(xTcpConn conn, void *buf, size_t len)` | Read up to `len` bytes; returns bytes read, 0 on EOF, -1 on error |
| `xTcpConnSend` | `ssize_t xTcpConnSend(xTcpConn conn, const char *buf, size_t len)` | Write `len` bytes; returns bytes written, -1 on error |
| `xTcpConnSendIov` | `ssize_t xTcpConnSendIov(xTcpConn conn, const struct iovec *iov, int iovcnt)` | Scatter-gather write; returns total bytes written, -1 on error |
| `xTcpConnTransport` | `xTransport *xTcpConnTransport(xTcpConn conn)` | Get the internal transport vtable |
| `xTcpConnSocket` | `xSocket xTcpConnSocket(xTcpConn conn)` | Get the underlying socket handle |
| `xTcpConnTakeSocket` | `xSocket xTcpConnTakeSocket(xTcpConn conn)` | Extract socket ownership (conn no longer owns it) |
| `xTcpConnTakeTransport` | `xTransport xTcpConnTakeTransport(xTcpConn conn)` | Extract transport ownership (conn no longer owns it) |
| `xTcpConnReader` | `xReader xTcpConnReader(xTcpConn conn)` | Get an `xReader` adapter bound to the connection's transport (see [io.h](../base/io.md)) |
| `xTcpConnWriter` | `xWriter xTcpConnWriter(xTcpConn conn)` | Get an `xWriter` adapter bound to the connection's transport (see [io.h](../base/io.md)) |
| `xTcpConnClose` | `void xTcpConnClose(xTcpConn conn)` | Close connection and free all resources |

### xTcpConnect — Async Connector

| Function | Signature | Description |
| --- | --- | --- |
| `xTcpConnect` | `xErrno xTcpConnect(const char *host, uint16_t port, const xTcpConnectConf *conf, xTcpConnectFunc callback, void *arg)` | Initiate async TCP connection |
| `xTcpConnectManaged` | `xErrno xTcpConnectManaged(const char *host, uint16_t port, const xTcpConnectConf *conf, xTcpConnectFunc callback, xTcpConnectCancelFunc on_cancel, void *arg)` | Initiate async connection with shutdown cleanup |
| `xTcpConnectStart` | `xErrno xTcpConnectStart(const char *host, uint16_t port, const xTcpConnectConf *conf, xTcpConnectFunc callback, xTcpConnectCancelFunc on_cancel, void *arg, xTcpConnectOp *out)` | Start a managed connection and return a cancellation handle |
| `xTcpConnectCancel` | `void xTcpConnectCancel(xTcpConnectOp op)` | Cancel a pending operation on its owner loop |

`xTcpConnect()` is `xTcpConnectManaged()` with `on_cancel = NULL`. Both require the owning loop to be current (`xEventLoopEnter(loop)`).

Use `xTcpConnectStart` to cancel during DNS, TCP or TLS setup. On successful submission, the handle in `*out` is valid until entry to the completion or cancellation callback. Clear any stored handle at that point. Explicit cancellation releases the operation and calls `on_cancel(arg)` synchronously when provided. Loop destruction uses the same cancellation path. Each accepted request runs at most one callback. The completion callback owns any connected socket it receives.

#### xTcpConnectConf Fields

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `tls_ctx` | `xTlsCtx` | `NULL` | Pre-created shared TLS context (preferred); `NULL` for plain TCP or auto-create from `tls` |
| `tls` | `const xTlsConf *` | `NULL` | TLS config for auto-created ctx; ignored when `tls_ctx` is set; `NULL` for plain TCP |
| `timeout_ms` | `int` | `10000` | Connect timeout in milliseconds |
| `nodelay` | `int` | `0` | Set `TCP_NODELAY` if non-zero |
| `keepalive` | `int` | `0` | Set `SO_KEEPALIVE` if non-zero |

The connector retains `tls_ctx` when supplied. Otherwise it loads `tls` during submission, or uses plain TCP when both fields are `NULL`. You can release your context and configuration after the call. The transport keeps its own reference for the connection's lifetime. Address retries share one timeout and use the original host name for TLS verification.

#### xTcpConnectFunc

```c
typedef void (*xTcpConnectFunc)(xTcpConn conn, xErrno err, void *arg);
typedef void (*xTcpConnectCancelFunc)(void *arg);
```

On success, `conn` is valid and `err` is `xErrno_Ok`. On failure, `conn` is `NULL` and `err` indicates the error. For `xErrno_SysError`, capture `errno` at callback entry. It holds the last TCP connection error, including an asynchronous `SO_ERROR`, or zero when the connector has no specific OS error.

### Managed Connect Lifecycle

- **Synchronous failure** — `NULL` host, `NULL` callback, or no current loop returns `xErrno_InvalidArg`; allocation, host-copy, or timer failures return `xErrno_NoMemory`; DNS submission failure returns `xErrno_SysError`. No user callback runs, and `arg` remains the caller's to release.
- **Accepted submission** — when `xTcpConnectManaged()` returns `xErrno_Ok`, ownership of `arg` transfers to the pending request. The loop eventually invokes exactly one path: `callback(conn, err, arg)` after connection success, failure, or timeout; or `on_cancel(arg)` if `on_cancel` is non-`NULL` and loop destruction cancels the still-pending request.
- **Normal callback** — on success, `callback` receives an `xTcpConn` that it must close; on failure, `conn` is `NULL`. After `callback` starts, `arg` belongs to the callback. `on_cancel` is not invoked after a normal callback; `arg` is not handed to both paths.
- **Loop-destroy cancellation** — loop destruction suppresses `callback` and runs `on_cancel(arg)` once on the loop thread after the connector releases its internal timer, DNS query, socket, and transport. A `NULL` `on_cancel` still releases the internal request without invoking user code.
- **Destroy-time constraints** — `on_cancel` may release `arg`, but must not submit new work or call back into the loop being destroyed; loop structures are already being torn down. Keep `arg` alive until `callback` or `on_cancel` returns. `xTcpConnectManaged()` offers no explicit cancellation call; loop destruction is its only cancellation source.

### xTcpListener — Async Listener

| Function | Signature | Description |
| --- | --- | --- |
| `xTcpListenerCreate` | `xTcpListener xTcpListenerCreate(const char *host, uint16_t port, const xTcpListenerConf *conf, xTcpListenerFunc callback, void *arg)` | Create and start a TCP listener |
| `xTcpListenerCreateFd` | `xTcpListener xTcpListenerCreateFd(const char *host, uint16_t port, const xTcpListenerConf *conf, xTcpListenerFdFunc callback, void *arg)` | Deliver connected descriptors before event registration |
| `xTcpListenerSetCallback` | `xErrno xTcpListenerSetCallback(xTcpListener listener, xTcpListenerFunc callback, void *arg)` | Replace a callback on the owner loop, or pause plain TCP accepts |
| `xTcpListenerSetFdCallback` | `xErrno xTcpListenerSetFdCallback(xTcpListener listener, xTcpListenerFdFunc callback, void *arg)` | Switch a plain listener to descriptor delivery, or pause it with `NULL` |
| `xTcpListenerSocket` | `xSocket xTcpListenerSocket(xTcpListener listener)` | Borrow the registered listening socket |
| `xTcpListenerDestroy` | `void xTcpListenerDestroy(xTcpListener listener)` | Stop listening and free resources |

#### xTcpListenerConf Fields

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `tls_ctx` | `xTlsCtx` | `NULL` | TLS context from `xTlsCtxCreate()`; `NULL` for plain TCP |
| `backlog` | `int` | `128` | `listen()` backlog |
| `reuseport` | `int` | `0` | Set `SO_REUSEPORT` if non-zero |

#### xTcpListenerFunc

```c
typedef void (*xTcpListenerFunc)(xTcpListener listener, xTcpConn conn,
                                 const struct sockaddr *addr, socklen_t addrlen,
                                 void *arg);
```

The callback owns each delivered `conn`. It may call `xTcpListenerDestroy(listener)` to stop accepting and cancel pending TLS handshakes. Delivered connections remain usable. A TLS listener holds its own reference to `tls_ctx`, so the creator can release its reference after `xTcpListenerCreate()` returns.

On the listener's event loop, `xTcpListenerSetCallback(listener, NULL, NULL)` pauses a plain TCP listener even inside its current callback. Queued connections stay in the kernel backlog. Installing a callback resumes acceptance. TLS listeners require a callback because a handshake may already be in progress. A failed replacement preserves the previous callback and argument.

[`xHttpServerListenOn`](../http/server.md#lifecycle) takes over a listener on success. The HTTP server then owns the listener and receives subsequent connections, including pending TLS handshakes.

#### xTcpListenerFdFunc

```c
typedef void (*xTcpListenerFdFunc)(xTcpListener listener, int fd,
                                   const struct sockaddr *addr, socklen_t addrlen,
                                   void *arg);
```

Use a plain listener with `conf->tls_ctx` set to `NULL` for handoff between event loops. The callback owns the connected descriptor, including fd zero. The descriptor has `FD_CLOEXEC` set. The peer address is borrowed for the duration of the callback. Copy the address if another loop needs it.

Transfer the descriptor to one destination or close it if the transfer fails. On the destination loop, `xSocketCreateFromFd` sets nonblocking mode and registers the socket. The caller closes the descriptor if registration fails. For an [HTTP worker](../http/server.md#lifecycle), `xHttpServerAcceptFd` takes ownership even on failure.

Either callback setter can pause or resume a plain listener. To bound outstanding handoffs, reserve a queue slot before accepting and pause inside the callback when the last slot fills. Resume on the listener loop when a destination has space.

## Usage Examples

### Echo Server

Start this loopback server before the client below. The client expects exactly the bytes it sent and closes the connection once it has them. The server accepts further connections. These short-message examples treat a short send as a failed transfer. A streaming sender should retain the unsent bytes and resume on `xEvent_Write`.

```c
#include <errno.h>

#include <x/base/event.h>
#include <x/base/socket.h>
#include <x/net/tcp.h>

static void on_conn_event(xSocket sock, xEventMask mask, void *arg) {
    xTcpConn conn = (xTcpConn)arg;
    (void)sock;

    if (!(mask & xEvent_Read)) return;
    for (;;) {
        char buf[4096];
        ssize_t n = xTcpConnRecv(conn, buf, sizeof(buf));
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0 || xTcpConnSend(conn, buf, (size_t)n) != n) {
            xTcpConnClose(conn);
            return;
        }
    }
}

static void on_accept(xTcpListener listener, xTcpConn conn,
                      const struct sockaddr *addr, socklen_t addrlen,
                      void *arg) {
    (void)listener; (void)addr; (void)addrlen; (void)arg;

    /* Register our own event callback on the connection's socket */
    xSocket sock = xTcpConnSocket(conn);
    if (xSocketSetCallback(sock, on_conn_event, conn) != xErrno_Ok ||
        xSocketSetMask(sock, xEvent_Read) != xErrno_Ok)
        xTcpConnClose(conn);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;

    xEventLoopEnter(loop);

    xTcpListener listener =
        xTcpListenerCreate("127.0.0.1", 8080, NULL, on_accept, NULL);
    if (!listener) {
        xEventLoopLeave();
        xEventLoopDestroy(loop);
        return 1;
    }

    xEventLoopRun(loop, X_RUN_DEFAULT);

    xTcpListenerDestroy(listener);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return 0;
}
```

### Async Client

```c
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <x/base/event.h>
#include <x/base/socket.h>
#include <x/net/tcp.h>

static const char message[] = "Hello, server!";

struct Reply {
    xTcpConn conn;
    size_t received;
    char bytes[sizeof(message)];
    int ok;
};

static void on_response(xSocket sock, xEventMask mask, void *arg) {
    struct Reply *reply = arg;
    (void)sock;
    (void)mask;

    size_t len = sizeof(message) - 1;
    while (reply->received < len) {
        ssize_t n = xTcpConnRecv(reply->conn, reply->bytes + reply->received,
                                 len - reply->received);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) break;
        reply->received += (size_t)n;
    }
    reply->ok = reply->received == len && memcmp(reply->bytes, message, len) == 0;
    if (reply->ok) printf("Received: %s\n", reply->bytes);
    xEventLoopStop(xEventLoopCurrent());
}

static void on_connected(xTcpConn conn, xErrno err, void *arg) {
    struct Reply *reply = arg;
    if (err != xErrno_Ok) {
        fprintf(stderr, "Connect failed: %d\n", err);
        xEventLoopStop(xEventLoopCurrent());
        return;
    }

    reply->conn = conn;
    xSocket sock = xTcpConnSocket(conn);
    size_t len = sizeof(message) - 1;
    if (xSocketSetCallback(sock, on_response, reply) != xErrno_Ok ||
        xSocketSetMask(sock, xEvent_Read) != xErrno_Ok ||
        xTcpConnSend(conn, message, len) != (ssize_t)len)
        xEventLoopStop(xEventLoopCurrent());
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;

    xEventLoopEnter(loop);

    xTcpConnectConf conf = {0};
    conf.nodelay = 1;

    struct Reply reply = {0};
    if (xTcpConnect("127.0.0.1", 8080, &conf, on_connected, &reply) == xErrno_Ok)
        xEventLoopRun(loop, X_RUN_DEFAULT);
    xTcpConnClose(reply.conn);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return reply.ok ? 0 : 1;
}
```

### TLS Client (auto-create context)

Call these helpers with the event loop entered. Pass the certificate hostname as `host` and the path to a trusted CA file as `ca_file`. Check the submission result and run the loop to receive the callback. This example closes the connection after the handshake.

```c
#include <stdio.h>

#include <x/net/tcp.h>
#include <x/net/tls.h>

static void on_tls_connected(xTcpConn conn, xErrno err, void *arg) {
    (void)arg;
    if (err != xErrno_Ok) {
        fprintf(stderr, "TLS connection failed (%d)\n", err);
        return;
    }
    puts("TLS connected");
    xTcpConnClose(conn);
}

xErrno connect_tls(const char *host, uint16_t port, const char *ca_file) {
    xTlsConf tls = {0};
    tls.ca = ca_file;

    xTcpConnectConf conf = {0};
    conf.tls = &tls;

    return xTcpConnect(host, port, &conf, on_tls_connected, NULL);
}
```

### TLS Client (shared context)

Reuse `on_tls_connected` above. This helper returns the number of submitted connections. Each successful submission retains the shared context, even if the other submission fails.

```c
#include <x/net/tcp.h>
#include <x/net/tls.h>

int connect_with_shared_ctx(const char *host, uint16_t port, const char *ca_file) {
    xTlsConf tls = {0};
    tls.ca = ca_file;
    xTlsCtx ctx = xTlsCtxCreate(&tls);
    if (!ctx) return 0;

    xTcpConnectConf conf = {0};
    conf.tls_ctx = ctx;

    int submitted = 0;
    for (int i = 0; i < 2; ++i) {
        if (xTcpConnect(host, port, &conf, on_tls_connected, NULL) == xErrno_Ok)
            ++submitted;
    }
    xTlsCtxDestroy(ctx);
    return submitted;
}
```

### TLS Server

This server uses mutual TLS. Supply the CA that signs client certificates in `client-ca.pem`. A connecting peer must present a trusted client certificate. The two client snippets above demonstrate server authentication alone.

Pass the echo server's `on_accept` to this helper. Keep the returned listener alive while accepting and call `xTcpListenerDestroy()` when finished. A TLS connection needs its callback and read mask set after the handshake.

```c
#include <x/net/tcp.h>
#include <x/net/transport.h>

xTcpListener start_tls_server(uint16_t port, xTcpListenerFunc on_accept) {
    xTlsConf tls_conf = {
        .cert = "server.pem",
        .key  = "server-key.pem",
        .ca   = "client-ca.pem",
    };
    xTlsCtx tls_ctx = xTlsCtxCreate(&tls_conf);
    if (!tls_ctx) return NULL;

    xTcpListenerConf conf = {0};
    conf.tls_ctx = tls_ctx;

    xTcpListener listener =
        xTcpListenerCreate("127.0.0.1", port, &conf, on_accept, NULL);
    xTlsCtxDestroy(tls_ctx);
    return listener;
}
```

### Ownership Transfer (Protocol Upgrade)

```c
/* After receiving an HTTP upgrade response on a TCP connection,
 * extract the socket and transport for the new protocol layer. */
xSocket    sock = xTcpConnTakeSocket(conn);
xTransport tp   = xTcpConnTakeTransport(conn);

/* Close the empty conn shell (no-op on resources) */
xTcpConnClose(conn);

/* sock and tp are now owned by the new protocol handler */
```

## Thread Safety

| Operation | Thread Safety |
| --- | --- |
| `xTcpConnect()` / `xTcpConnectManaged()` | Call from event loop thread with owning loop entered |
| `xTcpListenerCreate()` | Call from event loop thread only |
| `xTcpListenerSetCallback()` | Call on the owning event loop, including from its accept callback |
| `xTcpListenerDestroy()` | Call from event loop thread only |
| `xTcpConnRecv/Send/SendIov()` | Call from event loop thread only |
| `xTcpConnClose()` | Call from event loop thread only |
| `xTcpConnectFunc` callback | Always invoked on event loop thread |
| `xTcpConnectCancelFunc` callback | Always invoked on event loop thread during loop destruction |
| `xTcpListenerFunc` callback | Always invoked on event loop thread |

## Error Handling

| Scenario | Behavior |
| --- | --- |
| No current loop, `NULL` host, or `NULL` callback in `xTcpConnect` / `xTcpConnectManaged` | Returns `xErrno_InvalidArg`; no user callback runs; caller retains `arg` |
| Allocation, host-copy, or timer failure in `xTcpConnectManaged` | Returns `xErrno_NoMemory`; no user callback runs; caller retains `arg` |
| DNS query submission failure in `xTcpConnectManaged` | Returns `xErrno_SysError`; no user callback runs; caller retains `arg` |
| DNS resolution failure | Callback receives `xErrno_DnsError` or `xErrno_DnsNotFound` |
| `connect()` failure | Callback receives `xErrno_SysError` |
| TLS handshake failure | Callback receives `xErrno_SysError` |
| Connect timeout | Callback receives `xErrno_Timeout` |
| Loop destroyed with managed request pending | `callback` is suppressed; `on_cancel(arg)` runs once if supplied |
| `xTcpListenerCreate` bind/listen failure | Returns `NULL` |
| `xTcpConnRecv/Send` on `NULL` conn | Returns `-1` |
| `xTcpConnClose(NULL)` | No-op (safe) |
| `xTcpListenerDestroy(NULL)` | No-op (safe) |

## Best Practices

- **Always close connections with `xTcpConnClose()`** — it destroys the transport (TLS cleanup), removes the socket from the event loop, closes the fd, and frees the conn.
- **Register your own `xSocketFunc`** on the connection's socket via `xSocketSetCallback()` to receive read/write events, then use `xTcpConnRecv` / `xTcpConnSend` inside the callback.
- **Use `xTcpConnSendIov`** for multi-buffer writes (e.g. header + body) to avoid copying into a single buffer.
- **Set `nodelay = 1`** in `xTcpConnectConf` for latency-sensitive protocols (HTTP, WebSocket).
- **Use `xTcpConnTakeSocket` / `xTcpConnTakeTransport`** when upgrading protocols (e.g. HTTP → WebSocket) to avoid double-free.
- **Cancel or close before freeing context** — if you destroy the object that owns the connect callback context, ensure the connection attempt has completed or timed out first.
- **Use `xTcpConnectManaged()` for pending context** — let `callback` or `on_cancel` release `arg`, never both, and do not free `arg` after an `xErrno_Ok` return. Keep `on_cancel` free of loop submissions because it also runs during loop destruction.
