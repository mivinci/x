# server.h — Asynchronous HTTP Server

## Introduction

`xHttpServer` runs HTTP/1.1, HTTP/2 and optional [HTTP/3](#http3) on one xbase event loop. A TCP listener detects HTTP/1.1 and cleartext HTTP/2 by the connection preface. For HTTPS, `xHttpServerListenTls()` negotiates HTTP/1.1 or HTTP/2 over TLS. `xHttpServerListenHttp3()` also accepts QUIC on the same port number over UDP.

Routing is decoupled from the server: `xHttpServerCreate(conf)` takes a resolver callback that maps each incoming request to a `xHttpRouteInfo` (a struct of `on_request`, `on_data`, `on_done` and `on_close` callbacks). The built-in `xHttpMux` provides pattern-based routing; custom resolvers can dispatch on any criterion.

## Design Philosophy

1. **Single-Threaded Event-Driven I/O** — Accept, read, parse, dispatch, and write all happen on the event loop thread, eliminating synchronization overhead.

2. **Protocol handling** — `xHttpProto` selects llhttp for HTTP/1.1, nghttp2 for HTTP/2 or nghttp3 for [HTTP/3](#http3). They share routing, body callbacks and response writing. Read `ctx->http_version` in the resolver or handler to identify the actual protocol.

3. **Decoupled Resolver** — `xHttpServerConf.resolve` is a function pointer. The server does not own route state — your resolver returns a `xHttpRouteInfo *` (which may come from a `xHttpMux`, a static table, or computed on the fly). This makes routing trivially extensible.

4. **Streaming Request Body** — Request body chunks arrive via `on_data`; the request is complete when `on_done` fires. There is no `body`/`body_len` field on `xHttpCtx` and no `max_body_size` limit — the application decides how much to buffer.

5. **Responses** — Call `xHttpCtxSend` once or stream chunks with `xHttpCtxTryWrite` and finish with `xHttpCtxEndStream`. An asynchronous handler can do this later on the same loop.

6. **Request limits** — The default header budget is 8 KiB per request. An oversized request receives 431. An idle connection closes after 60 seconds by default.

7. **Pluggable TLS** — TLS via `xHttpServerListenTls()` with `xTlsConf`. ALPN negotiation selects HTTP/1.1 or HTTP/2 over TLS. mTLS is supported when `ca` is set (verification enabled by default).

## Architecture

```mermaid
graph TD
    subgraph "Application"
        APP["User Code"]
        HANDLER["on_request / on_data / on_done / on_close"]
    end

    subgraph "xhttp Server"
        SERVER["xHttpServer"]
        TLS["TLS Layer<br/>(OpenSSL / Mbed TLS)"]
        RESOLVER["Resolver<br/>(xHttpMuxResolve or custom)"]
        MUX["xHttpMux<br/>(pattern table)"]
        CONN["xHttpConn_<br/>(per connection)"]
        DETECT["Protocol Detection<br/>(Prior Knowledge / ALPN)"]
        PROTO["xHttpProto (vtable)"]
        PARSER_H1["proto_h1 (llhttp)"]
        PARSER_H2["proto_h2 (nghttp2)"]
        PARSER_H3["proto_h3 (nghttp3)"]
        STREAM["xHttpStream_<br/>(per request)"]
    end

    subgraph "xbase"
        LOOP["xEventLoop"]
        SOCK["xSocket"]
        TIMER["Idle Timeout"]
    end

    APP -->|"xHttpMuxHandle"| MUX
    APP -->|"Listen, ListenOn, ListenTls or ListenHttp3"| SERVER
    SERVER --> LISTENER["xTcpListener"]
    LISTENER -->|"accepted connection"| CONN
    SERVER -->|"ListenHttp3"| QUIC["xQuicEndpoint (UDP)"]
    QUIC -->|"h3 over QUIC"| PARSER_H3
    QUIC --> LOOP
    SERVER -.->|"TLS handshake"| TLS
    TLS -.-> CONN
    CONN --> DETECT
    DETECT -->|"H1"| PARSER_H1
    DETECT -->|"H2 preface"| PARSER_H2
    PARSER_H1 --> PROTO
    PARSER_H2 --> PROTO
    PARSER_H3 --> PROTO
    PROTO -->|"headers complete"| STREAM
    STREAM --> RESOLVER
    RESOLVER --> MUX
    MUX -->|"first match"| HANDLER
    HANDLER -->|"xHttpCtxSend / xHttpCtxTryWrite"| STREAM
    STREAM -->|"H1: xIOBuffer / H2: nghttp2 frames"| CONN
    STREAM -->|"H3 frames"| QUIC
    CONN --> SOCK
    SOCK --> LOOP
    TIMER --> LOOP

    style SERVER fill:#4a90d9,color:#fff
    style LOOP fill:#50b86c,color:#fff
    style PROTO fill:#9b59b6,color:#fff
    style PARSER_H1 fill:#f5a623,color:#fff
    style PARSER_H2 fill:#e74c3c,color:#fff
    style DETECT fill:#1abc9c,color:#fff
    style TLS fill:#2ecc71,color:#fff
```

## API Reference

### Types

| Type | Description |
| --- | --- |
| `xHttpServer` | Opaque handle to an HTTP server bound to an event loop |
| `xHttpMux` | Opaque handle to the built-in pattern router |
| `xHttpCtx` | Per-request context (method, url, headers, internal response state) |
| `xHttpInitFunc` | `int (*)(xHttpCtx *ctx, void *arg)` — `on_request`, fired after headers |
| `xHttpDataFunc` | `int (*)(const char *data, size_t len, void *arg)` — `on_data`, request body chunks |
| `xHttpDoneFunc` | `void (*)(xHttpCtx *ctx, void *arg)` — `on_done`, request complete |
| `xHttpResolveFunc` | `const xHttpRouteInfo *(*)(void *router, xHttpCtx *ctx)` — maps a request to a route |
| `xHttpCloseFunc` | `void (*)(xHttpCtx *ctx, void *arg)` runs when a request ends, including a disconnect |
| `xHttpDrainedFunc` | `void (*)(void *arg)` runs after the connections included in the shutdown have closed |
| `xHttpRouteInfo` | The four route callbacks and their shared argument |
| `xHttpServerConf` | Server creation config: `resolve`, `router`, `idle_timeout_ms`, `max_header_size` |
| `xHttpRouteConf` | Route registration for `xHttpMux`: `pattern` + the four callbacks + `arg` |
| `xTlsConf` | TLS configuration for HTTPS listeners |

### xHttpServerConf

```c
XDEF_STRUCT(xHttpServerConf) {
    xHttpResolveFunc resolve;         /* NULL → all requests get 404 */
    void            *router;          /* Opaque, passed to resolve  */
    int              idle_timeout_ms; /* 0 = default (60000 ms)     */
    size_t           max_header_size; /* 0 = default (8192 bytes)   */
};
```

Zero-initialize for defaults. If `resolve` is NULL, every request gets a 404.

### xHttpRouteConf

```c
XDEF_STRUCT(xHttpRouteConf) {
    const char  *pattern;     /* "METHOD /path" or "/path" (any method) */
    xHttpInitFunc on_request; /* After headers (may be NULL)            */
    xHttpDataFunc on_data;    /* Per body chunk (may be NULL)           */
    xHttpDoneFunc on_done;    /* At request completion (may be NULL)    */
    xHttpCloseFunc on_close;  /* Before destruction or reuse           */
    void         *arg;        /* Route argument                         */
};
```

### xHttpRouteInfo

Returned by the resolver. The library does not copy this struct — the pointer must remain valid for the duration of the request (typically it lives inside the `xHttpMux`'s route table or a static array).

```c
XDEF_STRUCT(xHttpRouteInfo) {
    xHttpInitFunc on_request;
    xHttpDataFunc on_data;
    xHttpDoneFunc on_done;
    xHttpCloseFunc on_close;
    void         *arg;
};
```

### Lifecycle

| Function | Signature | Description |
| --- | --- | --- |
| `xHttpServerCreate` | `xHttpServer xHttpServerCreate(const xHttpServerConf *conf)` | Create a server. `conf` may be NULL for defaults (no resolver → 404). |
| `xHttpServerListen` | `xErrno xHttpServerListen(xHttpServer server, const char *host, uint16_t port)` | Start listening for HTTP (cleartext). |
| `xHttpServerListenOn` | `xErrno xHttpServerListenOn(xHttpServer server, xTcpListener listener)` | Adopt a bound listener on the same event loop. |
| `xHttpServerSetTls` | `xErrno xHttpServerSetTls(xHttpServer server, const xTlsConf *config)` | Create the TLS context for handed-off sockets on this server's loop. |
| `xHttpServerAcceptFd` | `xErrno xHttpServerAcceptFd(xHttpServer server, int fd)` | Consume a connected TCP descriptor, register it and start serving it. |
| `xHttpServerPort` | `uint16_t xHttpServerPort(xHttpServer server)` | Return the primary port, the HTTPS port if it is the only port, or zero after admission stops. |
| `xHttpServerShutdown` | `xErrno xHttpServerShutdown(xHttpServer server, xHttpDrainedFunc on_drained, void *arg)` | Stop admission and drain existing HTTP requests. |
| `xHttpServerShutdownAll` | `xErrno xHttpServerShutdownAll(xHttpServer server, xHttpDrainedFunc on_drained, void *arg)` | Drain HTTP requests and close upgraded WebSockets. |
| `xHttpServerListenTls` | `xErrno xHttpServerListenTls(xHttpServer server, const char *host, uint16_t port, const xTlsConf *config)` | Start listening for HTTPS. ALPN selects H1/H2. Returns `xErrno_NotSupported` if no TLS backend was compiled. Can coexist with `Listen` on a different port. |
| `xHttpServerSupportsHttp3` | `int xHttpServerSupportsHttp3(void)` | Test whether xhttp includes the HTTP/3 backend. |
| `xHttpServerListenHttp3` | `xErrno xHttpServerListenHttp3(xHttpServer server, const char *host, uint16_t port, const xTlsConf *config)` | Start HTTPS on TCP and HTTP/3 on UDP together. |
| `xHttpServerDestroy` | `void xHttpServerDestroy(xHttpServer server)` | Destroy server, close all connections. Safe to call with NULL. |

Call the listen and shutdown functions on the server loop. `xHttpServerListenOn` replaces the [TCP listener](../net/tcp.md)'s callback and takes ownership on success, including any pending TLS handshakes. On failure the caller keeps ownership. Choose one of `Listen` and `ListenOn` for the primary port. A separate `ListenTls` port can coexist with it.

The server enables `TCP_NODELAY` on HTTPS connections so a short final TLS record can be sent while earlier records still await acknowledgement. This also applies to TLS listeners passed to `xHttpServerListenOn` and TLS sockets handed to `xHttpServerAcceptFd`.

To share a TCP port across event loops, create an HTTP server on each destination loop. Configure HTTPS once per destination with `xHttpServerSetTls` before accepting any sockets. Omit that step for cleartext. Use [`xTcpListenerCreateFd`](../net/tcp.md#xtcplistenerfdfunc) on the listening loop and transfer each unregistered descriptor to one destination. Call `xHttpServerAcceptFd` on that loop. It takes ownership even if the server is draining, the loop is wrong or registration fails. Each connection stays on its destination through the handshake, HTTP/2 multiplexing, upgrades and shutdown. Read the port from the listener socket when the HTTP workers have no listeners of their own.

`xHttpServerShutdown` stops admitting connections on every listener. HTTP/1.1 closes idle connections and finishes the admitted request with connection reuse disabled. HTTP/2 and HTTP/3 send GOAWAY and drain admitted streams. The optional callback runs once after the remaining HTTP connections close and can run synchronously if the server is idle. It may destroy the server. A second shutdown or a new listen attempt returns `xErrno_InvalidState`. Destruction during the drain closes active connections and cancels the callback. Upgraded WebSockets live until they close or the server is destroyed.

`xHttpServerShutdownAll` also initiates a 1001 Close on each open [WebSocket](ws_server.md#flow-control) and rejects late upgrades with HTTP 503. Its drain callback waits for all HTTP and WebSocket connections, including their close callbacks. A WebSocket whose peer misses the close deadline ends locally with 1006. An idle server can invoke `on_drained` inside the shutdown call.

An admitted upload can finish during shutdown even if the handler has already replied. A successful upload reaches `on_done`, then `on_close`. An interrupted or rejected upload can skip `on_done`, so release request state in `on_close`.

### HTTP/3

Configure with `-DX_QUIC=ON -DX_HTTP3=ON`. The server needs the [QUIC dependencies](../quic.md#build), a TCP TLS backend and nghttp3 1.12 or newer. The xhttp target exports `X_HAS_HTTP3` when enabled. The listen function returns `xErrno_NotSupported` in a build without this backend. See the [runnable example](../../libxpp/http/server.md#http3).

```c
#include <x/http/server.h>

xErrno serve_https(xHttpServer server, const char *cert, const char *key) {
    xTlsConf tls = {0};
    tls.cert = cert;
    tls.key = key;
    return xHttpServerListenHttp3(server, "127.0.0.1", 0, &tls);
}
```

Call this on the owning loop. TCP picks the port when the requested port is zero. UDP binds the same IPv4 address and port. If either step fails, the server releases both resources and allows another attempt. A separate primary HTTP listener retains its own port and takes precedence in `xHttpServerPort`.

The paired listener selects `h2` or `http/1.1` on TCP and `h3` on QUIC. Both present the same certificate. Set `ca` and leave `skip_verify` clear to require client certificates on both transports. Without a client CA the paired listener uses server authentication. HTTPS responses on TCP advertise the actual UDP port through `Alt-Svc`. A handler can supply its own value, including `clear`.

Shutdown ends admission and advertising immediately. HTTP/3 sends GOAWAY and retains the UDP socket to drive active streams and acknowledgements. Each session has five seconds to drain before the server closes it and releases outstanding requests.

With `X_WEBTRANSPORT=ON`, a `CONNECT` route can [accept WebTransport](../../libxpp/webtransport.md#c-api). HTTP/3 dispatches the route after receiving the request headers and peer SETTINGS. The request body callbacks finish at that boundary. The session handles subsequent capsules, streams and datagrams while other requests continue to use the router.

With `X_HAS_HTTP3`, use `xHttpServerJoinHttp3(server, dispatcher, index, &tls)`
on each worker of a [shared QUIC listener](../quic.md#one-port-on-several-workers).
This configures TLS for `xHttpServerAcceptFd` and registers the worker's
HTTP/3 endpoint. Bind TCP and UDP to the same address and port before starting
the dispatcher. A worker owns its endpoint and the caller owns the dispatcher.

### Configuration

| Function | Description | Default |
| --- | --- | --- |
| `xHttpServerSetMaxHeaderSize(server, max_size)` | Set the header budget before starting a listener. Exceeding it yields 431. | 8192 bytes |

Set `idle_timeout_ms` and `max_header_size` in `xHttpServerConf` at creation time. HTTP/1.1 counts the request target, field names and values. HTTP/2 and HTTP/3 count decoded names and values, including pseudo-headers, separately for each stream. HTTP/3 also counts trailers. Exceeding the limit on one stream leaves the others available.

### Mux (built-in router)

| Function | Signature | Description |
| --- | --- | --- |
| `xHttpMuxCreate` | `xHttpMux xHttpMuxCreate(void)` | Create a new multiplexer. |
| `xHttpMuxDestroy` | `void xHttpMuxDestroy(xHttpMux mux)` | Destroy the mux and free all registered routes. |
| `xHttpMuxHandle` | `xErrno xHttpMuxHandle(xHttpMux mux, const xHttpRouteConf *conf)` | Register a route. |
| `xHttpMuxResolve` | `const xHttpRouteInfo *xHttpMuxResolve(void *router, xHttpCtx *ctx)` | Resolver function — pass as `xHttpServerConf.resolve` with the mux as `router`. |

`pattern` follows Go's `http.HandleFunc` convention:

- `"GET /users/:id"` — matches only GET to `/users/:id`
- `"/users/:id"` — matches all methods to `/users/:id`

Routes are matched in registration order (first match wins). Path segments support `:param` capture — read with `xHttpCtxParam(ctx, "id", &len)`.

### Request body flow control

| Function | When to call it |
| --- | --- |
| `xErrno xHttpCtxPauseBody(xHttpCtx *ctx)` | Inside the server's `on_data` callback, after taking the current bytes. Return zero from the callback to accept the chunk. |
| `xErrno xHttpCtxResumeBody(xHttpCtx *ctx)` | On the server loop, outside request callbacks, when the consumer has space again. |

A pause defers subsequent bytes and `on_done`. On HTTP/1.1 the server stops reading the socket after the current parser batch. On HTTP/2 the server continues to return connection credit and withholds only the paused stream's credit. The first callback after a resume can combine bytes from that batch or receive window.

HTTP/3 withholds credit for paused DATA and continues to process other requests, control frames and QPACK updates. The connection window reserves space for the unidirectional streams even when all 64 request streams have filled their 64 KiB windows.

Save the context in per-request state during `on_request`. Each accepted chunk is delivered once. A nonzero `on_data` return still requests a 413 response. Resuming can synchronously call `on_data`, `on_done` or `on_close`, and a consumer can pause again. Cancel outstanding resume work in `on_close` before releasing the context.

### Response writing — `xHttpCtx*` functions

On the serving loop, `xHttpCtxActiveRequests(ctx)` reports the connection's
current number of request streams, including the caller and paused uploads.
Use the value as a scheduling hint for multiplexed connections.

| Function | Signature | Description |
| --- | --- | --- |
| `xHttpCtxSetStatus` | `void xHttpCtxSetStatus(xHttpCtx *ctx, int code)` | Set HTTP status (default 200). |
| `xHttpCtxSetHeader` | `xErrno xHttpCtxSetHeader(xHttpCtx *ctx, const char *key, const char *value)` | Add a response header. Call before `Send` or the first `Write`. |
| `xHttpCtxSetTrailer` | `xErrno xHttpCtxSetTrailer(xHttpCtx *ctx, const char *key, const char *value)` | Append an [HTTP/2 response trailer](#response-trailers). |
| `xHttpCtxSend` | `xErrno xHttpCtxSend(xHttpCtx *ctx, const char *body, size_t body_len)` | Send a complete response (status + headers + body). Mutually exclusive with `Write`. May only be called once. |
| `xHttpCtxWrite` | `xErrno xHttpCtxWrite(xHttpCtx *ctx, const char *data, size_t len)` | Start or extend a streaming response. The first call writes the headers. |
| `xHttpCtxTryWrite` | `xErrno xHttpCtxTryWrite(xHttpCtx *ctx, const char *data, size_t len, xHttpDoneFunc ready, void *arg)` | Accept a whole chunk or register a one-shot callback for capacity. |
| `xHttpCtxAbortStream` | `xErrno xHttpCtxAbortStream(xHttpCtx *ctx)` | Stop a failed stream, including a writer waiting for capacity. |
| `xHttpCtxEndStream` | `xErrno xHttpCtxEndStream(xHttpCtx *ctx)` | Finish a streaming response after the last write. |
| `xHttpCtxSetUser` | `xErrno xHttpCtxSetUser(xHttpCtx *ctx, void *user)` | Set the per-request argument passed to `on_data` and `on_done`. |
| `xHttpCtxUser` | `void *xHttpCtxUser(xHttpCtx *ctx)` | Retrieve the per-request argument. `on_close` receives the route argument. |
| `xHttpCtxParam` | `const char *xHttpCtxParam(xHttpCtx *ctx, const char *name, size_t *len)` | Look up a path parameter by name. Returns a pointer (NOT NUL-terminated) and sets `*len`, or NULL if not found. |

An accepted write may still be buffered. A permanent transport error during the call returns `xErrno_SysError` and closes the connection. A later write failure also closes it and releases the request through `on_close`. The drain callback reports that all HTTP connections have closed. It cannot confirm delivery to a peer that disconnected.

### Response trailers

Call `xHttpCtxSetTrailer` on the server loop before `xHttpCtxSend` or
`xHttpCtxEndStream`, including after streaming writes. The stream copies
both strings and sends lowercase names in insertion order, including duplicates.
Trailers follow the body even when it is empty. A reset discards pending
trailers. Stop using `ctx` when `on_close` runs, which can happen during finalization.

The call returns `xErrno_NotSupported` on HTTP/1 and HTTP/3, `xErrno_InvalidState`
after finalization and `xErrno_InvalidContext` on the wrong loop. Malformed
fields, pseudo-headers, framing, routing and connection-specific fields yield
`xErrno_InvalidArg`. Values must have no leading or trailing spaces or tabs.

### Response flow control

Use `xHttpCtxTryWrite` on the server loop for each chunk of a streaming response. Supply a non-null `ready(ctx, arg)` callback. Let the server set the framing headers. The write checks the connection buffer and the current stream's pending buffer before accepting the chunk. HTTP/1 and HTTP/2 use a 64 KiB threshold per buffer. HTTP/3 counts queued and unacknowledged response data against 64 KiB per stream and 1 MiB per connection. An accepted chunk can take a buffer past the threshold, so choose bounded chunk sizes.

| Return value | Producer action |
| --- | --- |
| `xErrno_Ok` | Advance by the whole chunk. Its input storage can be reused. |
| `xErrno_Again` | Keep the current bytes and pause the producer. Retry the same chunk when `ready` runs. |
| `xErrno_Busy` | A previous callback is still armed. Wait for that callback before another write or end. |

The callback is disarmed before invocation, so a retry can register a new wait. Closing the request cancels the wait. Use `on_close` to release pending producer state. Finish a successful stream with `xHttpCtxEndStream`. If the source fails after streaming starts, `xHttpCtxAbortStream` closes the HTTP/1 connection or resets the affected HTTP/2 or HTTP/3 stream. It can invoke `on_close` synchronously. Release all references to the context on success.

### TLS Configuration

| `xTlsConf` Field | Description |
| --- | --- |
| `cert` | Path to PEM certificate file (**required** for `ListenTls`). |
| `key` | Path to PEM private key file (**required**). |
| `ca` | Path to CA cert file for client verification (optional — enables mTLS). |
| `skip_verify` | Non-zero to skip peer verification. Default 0 (verify enabled). |

For `xHttpServerListenTls`, the default `skip_verify = 0` requires a client certificate. Set `ca` to the CA that issues those certificates. For one-way TLS set `skip_verify = 1` on the **server**. The [paired listener](#http3) enables client authentication when a CA is supplied and verification is enabled. The client independently verifies the server certificate.

## Usage Examples

### Minimal server with graceful shutdown

The loop delivers SIGINT to `stop_accepting`. The callback asks the server to drain. The loop stops once the server reports completion.

```c
#include <signal.h>
#include <stdio.h>

#include <x/base/event.h>
#include <x/http/server.h>

static void on_hello(xHttpCtx *ctx, void *arg) {
    (void)arg;
    xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
    xHttpCtxSend(ctx, "Hello, World!\n", 14);
}

static void drained(void *arg) {
    xEventLoopStop(arg);
}

static void stop_accepting(int signo, void *arg) {
    (void)signo;
    xHttpServerShutdown(arg, drained, xEventLoopCurrent());
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    xHttpMux mux = xHttpMuxCreate();
    xHttpRouteConf route = {.pattern = "GET /hello", .on_done = on_hello};
    xHttpServerConf conf = {.resolve = xHttpMuxResolve, .router = mux};
    xHttpServer server = xHttpServerCreate(&conf);
    int ready = mux && server && xHttpMuxHandle(mux, &route) == xErrno_Ok &&
                xHttpServerListen(server, "127.0.0.1", 8080) == xErrno_Ok &&
                xSignal(SIGINT, stop_accepting, server) == xErrno_Ok;
    if (ready) {
        printf("Listening on 127.0.0.1:8080\n");
        xEventLoopRun(loop, X_RUN_DEFAULT);
        xSignal(SIGINT, NULL, NULL);
    }
    xHttpServerDestroy(server);
    xHttpMuxDestroy(mux);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return ready ? 0 : 1;
}
```

To use an existing listener, replace the listen call above with `xHttpServerListenOn(server, listener)`. Transfer ownership only after routing is ready. The following helper consumes a listener on either outcome.

```c
static xErrno serve_bound(xHttpServer server, xTcpListener listener) {
    xErrno rc = xHttpServerListenOn(server, listener);
    if (rc != xErrno_Ok) xTcpListenerDestroy(listener);
    return rc;
}
```

### Echo server with streaming upload

Each request owns a separate buffer. This example accepts up to 1 MiB. `on_done` sends the response and `on_close` releases the buffer, including on interrupted uploads.

```c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <x/base/event.h>
#include <x/http/server.h>

struct Echo {
    char  *buf;
    size_t len, cap;
};

static int on_request(xHttpCtx *ctx, void *arg) {
    (void)arg;
    struct Echo *e = calloc(1, sizeof(*e));
    if (!e) return 1;
    xHttpCtxSetUser(ctx, e);
    return 0;
}

static int on_data(const char *data, size_t len, void *arg) {
    struct Echo *e = arg;
    if (len > 1024 * 1024 - e->len) return 1;
    if (e->len + len > e->cap) {
        size_t ncap = e->cap ? e->cap * 2 : 1024;
        while (ncap < e->len + len) ncap *= 2;
        char *p = realloc(e->buf, ncap);
        if (!p) return 1;
        e->buf = p;
        e->cap = ncap;
    }
    memcpy(e->buf + e->len, data, len);
    e->len += len;
    return 0;
}

static void on_done(xHttpCtx *ctx, void *arg) {
    struct Echo *e = arg;
    xHttpCtxSetStatus(ctx, 200);
    xHttpCtxSetHeader(ctx, "Content-Type", "application/octet-stream");
    xHttpCtxSend(ctx, e->buf ? e->buf : "", e->len);
}

static void on_close(xHttpCtx *ctx, void *arg) {
    (void)arg;
    struct Echo *e = xHttpCtxUser(ctx);
    if (!e) return;
    xHttpCtxSetUser(ctx, NULL);
    free(e->buf);
    free(e);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    xHttpMux mux = xHttpMuxCreate();

    xHttpRouteConf route = {
        .pattern = "POST /echo",
        .on_request = on_request,
        .on_data = on_data,
        .on_done = on_done,
        .on_close = on_close,
    };
    xHttpServerConf conf = {.resolve = xHttpMuxResolve, .router = mux};
    xHttpServer server = xHttpServerCreate(&conf);
    int ready = mux && server && xHttpMuxHandle(mux, &route) == xErrno_Ok &&
                xHttpServerListen(server, "127.0.0.1", 9090) == xErrno_Ok;
    if (ready) xEventLoopRun(loop, X_RUN_DEFAULT);
    xHttpServerDestroy(server);
    xHttpMuxDestroy(mux);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return ready ? 0 : 1;
}
```

### Path parameters

This route accepts a numeric user ID. The parameter is a byte range, so the handler checks its length and uses a precision when formatting it.

```c
static int on_get_user(xHttpCtx *ctx, void *arg) {
    (void)arg;
    size_t id_len = 0;
    const char *id = xHttpCtxParam(ctx, "id", &id_len);

    int valid = id && id_len > 0 && id_len <= 100;
    for (size_t i = 0; valid && i < id_len; ++i)
        valid = id[i] >= '0' && id[i] <= '9';
    if (!valid) {
        xHttpCtxSetStatus(ctx, 400);
        xHttpCtxSend(ctx, NULL, 0);
        return 0;
    }
    char body[128];
    int n = snprintf(body, sizeof(body),
                     "{\"user_id\": \"%.*s\"}\n", (int)id_len, id);

    xHttpCtxSetHeader(ctx, "Content-Type", "application/json");
    if (n < 0 || (size_t)n >= sizeof(body)) return 1;
    xHttpCtxSend(ctx, body, (size_t)n);
    return 0;
}

/* ... */
xHttpRouteConf route = {
    .pattern    = "GET /users/:id",
    .on_request = on_get_user,
};
xHttpMuxHandle(mux, &route);
```

### Server-Sent Events (streaming response)

```c
static int on_events(xHttpCtx *ctx, void *arg) {
    (void)arg;
    xHttpCtxSetHeader(ctx, "Content-Type", "text/event-stream");
    xHttpCtxSetHeader(ctx, "Cache-Control", "no-cache");

    xHttpCtxWrite(ctx, "data: hello\n\n", 13);
    xHttpCtxWrite(ctx, "data: world\n\n", 13);
    xHttpCtxEndStream(ctx);
    return 0;
}

xHttpRouteConf route = {
    .pattern    = "GET /events",
    .on_request = on_events,
};
xHttpMuxHandle(mux, &route);
```

### Deferred responses

A callback can return while the response is pending. Finish it on the same loop with `xHttpCtxSend` or with `xHttpCtxWrite` followed by `xHttpCtxEndStream`. Keep the context only until the request ends. Use `on_close` to cancel a timer or other outstanding operation when a client disconnects.

```c
static void send_later(void *arg) {
    xHttpCtx *ctx = arg;
    xHttpCtxSetUser(ctx, NULL);
    xHttpCtxSend(ctx, "done\n", 5);
}

static void defer_reply(xHttpCtx *ctx, void *arg) {
    (void)arg;
    xTimer timer = xTimerStart(send_later, ctx, NULL, 50, 0);
    if (timer) {
        xHttpCtxSetUser(ctx, timer);
    } else {
        xHttpCtxSetStatus(ctx, 500);
        xHttpCtxSend(ctx, NULL, 0);
    }
}

static void cancel_reply(xHttpCtx *ctx, void *arg) {
    (void)arg;
    xTimer timer = xHttpCtxUser(ctx);
    if (timer) xTimerStop(timer);
}

xHttpRouteConf delayed = {
    .pattern = "GET /later",
    .on_done = defer_reply,
    .on_close = cancel_reply,
};
```

### HTTPS server

```c
xHttpMux mux = xHttpMuxCreate();
/* ... xHttpMuxHandle(mux, &route) ... */

xHttpServerConf sconf = {0};
sconf.resolve = xHttpMuxResolve;
sconf.router  = mux;

xHttpServer server = xHttpServerCreate(&sconf);

xTlsConf tls = {
    .cert = "/path/to/server.pem",
    .key  = "/path/to/server-key.pem",
    .skip_verify = 1, /* Server accepts clients without a client certificate. */
};
xHttpServerListenTls(server, "0.0.0.0", 8443, &tls);
```

### HTTPS with mutual TLS (mTLS)

```c
xTlsConf tls = {
    .cert = "/path/to/server.pem",
    .key  = "/path/to/server-key.pem",
    .ca   = "/path/to/ca.pem",              /* enables client cert verification */
};
xHttpServerListenTls(server, "0.0.0.0", 8443, &tls);
```

### HTTP + HTTPS on different ports

```c
xHttpServerListen(server,   "0.0.0.0", 8080);
xHttpServerListenTls(server,"0.0.0.0", 8443, &tls);
```

Routes are shared — the same `xHttpMux` serves both listeners.

### Multiple routes with shared state

```c
typedef struct { int counter; } AppState;

static int on_count(xHttpCtx *ctx, void *arg) {
    AppState *s = arg;
    s->counter++;

    char body[64];
    int n = snprintf(body, sizeof(body), "{\"count\": %d}\n", s->counter);
    xHttpCtxSetHeader(ctx, "Content-Type", "application/json");
    if (n < 0 || (size_t)n >= sizeof(body)) return 1;
    xHttpCtxSend(ctx, body, (size_t)n);
    return 0;
}

static int on_health(xHttpCtx *ctx, void *arg) {
    (void)arg;
    xHttpCtxSend(ctx, "ok\n", 3);
    return 0;
}

/* ... */
AppState state = {0};

xHttpRouteConf count_route = {
    .pattern    = "POST /count",
    .on_request = on_count,
    .arg        = &state,
};
xHttpMuxHandle(mux, &count_route);

xHttpRouteConf health_route = {
    .pattern    = "GET /health",
    .on_request = on_health,
};
xHttpMuxHandle(mux, &health_route);
```

### Custom resolver (skip the mux)

The resolver is just a function pointer — you can dispatch on any criterion without using `xHttpMux`:

```c
static const xHttpRouteInfo *my_resolve(void *router, xHttpCtx *ctx) {
    (void)router;
    if (strcmp(ctx->url, "/health") == 0) {
        static const xHttpRouteInfo r = { .on_request = on_health };
        return &r;
    }
    return NULL;                             /* 404 */
}

xHttpServerConf sconf = { .resolve = my_resolve };
xHttpServer server = xHttpServerCreate(&sconf);
```

## Best Practices

- **Don't block in handlers.** All callbacks run on the event loop thread. Blocking delays every other connection.
- **Complete each response.** Returning from `on_done` leaves an unfinished response pending until you finish it, the connection closes or the idle timeout expires.
- **Don't mix `Send` and `Write`.** `Send` is for one-shot responses (sets `Content-Length`); `Write` is for streaming (no `Content-Length`). They are mutually exclusive.
- **End streaming responses** with `xHttpCtxEndStream()` after the last chunk.
- **Configure limits before listening.** To change the header budget after creating the server, call `xHttpServerSetMaxHeaderSize()` before attaching a listener.
- **Register routes before listening.** Finish the `xHttpMuxHandle()` calls before `Listen`, `ListenOn` or `ListenTls`. The server consults the mux on every request.
- **Release per-request state** in `on_close`. An interrupted upload can skip `on_done`.
- **Respect borrowed data.** Copy `on_data` bytes before the callback returns. The request context and its method, URL, headers and parameters are available through `on_close`. A deferred send can trigger that callback before returning.
- **Destroy server before event loop.** `xHttpServerDestroy()` closes all connections and frees all resources.

## Comparison with Other Libraries

| Feature | xhttp server.h | libuv + http-parser | libmicrohttpd | Go net/http | Node.js http |
| --- | --- | --- | --- | --- | --- |
| **I/O Model** | Async (event loop) | Async (event loop) | Threaded / select | Goroutines | Async (event loop) |
| **HTTP Parser** | llhttp (H1) + nghttp2 (H2) | http-parser / llhttp | Internal | Internal | llhttp |
| **Streaming Request Body** | `on_data` callback | Manual | Manual | `Body` reader | `data` event |
| **Streaming Response** | `xHttpCtxWrite` | Manual | Manual | `Flusher` | `write` |
| **Routing** | Pluggable resolver + `xHttpMux` | None | None | `ServeMux` | None |
| **Keep-Alive** | Automatic | Manual | Automatic | Automatic | Automatic |
| **HTTP/2** | h2c + h2 (ALPN) | Manual | No | Yes | No |
| **TLS/HTTPS** | Built-in (`ListenTls`, mTLS) | Manual | Built-in | Built-in | Built-in |
| **Language** | C99 | C | C | Go | JavaScript |

**Key Differentiator:** xhttp server combines a single-threaded event-loop model with a decoupled resolver pattern, streaming request/response bodies, and built-in HTTP/1.1 + HTTP/2 (h2c + ALPN) on the same port. Routing is not bolted onto the server object — any function matching `xHttpResolveFunc` can dispatch requests, so the same server can serve a `xHttpMux`, a hand-written dispatcher, or a hybrid.

## Implementation Details

### Connection Lifecycle

The next two diagrams follow an HTTP/1.1 handler that replies from `on_done`. A handler can also reply early or defer the response. HTTP/2 tracks each stream separately and dispatches completed uploads after `nghttp2_session_mem_recv()` returns.

```mermaid
stateDiagram-v2
    [*] --> Accepted: accept() on listen fd
    Accepted --> Reading: xSocket registered (Read)
    Reading --> Parsing: Data received
    Parsing --> HeadersDone: All headers parsed
    HeadersDone --> Resolve: call resolve(router, ctx)
    Resolve --> HandlerRunning: route matched
    Resolve --> ErrorSent: NULL → 404
    HandlerRunning --> StreamingBody: on_data chunks
    StreamingBody --> HandlerDone: on_done fires
    HandlerDone --> ResponseQueued: xHttpCtxSend
    ResponseQueued --> Flushing: xHttpConnTryFlush()
    Flushing --> KeepAlive: All written + keep-alive
    Flushing --> Backpressure: EAGAIN (register Write)
    Backpressure --> Flushing: Write event fires
    KeepAlive --> Reading: on_close and reset parser
    Flushing --> Closed: All written + !keep-alive
    ErrorSent --> Closed: Error responses close connection

    Reading --> Closed: Idle timeout
    Reading --> Closed: Client disconnect
    Reading --> Closed: Parse error (400)
    Parsing --> ErrorSent: Header too large (431)
```

### Request Parsing Flow

```mermaid
sequenceDiagram
    participant Client
    participant Conn as xHttpConn_
    participant Proto as xHttpProto (vtable)
    participant Parser as proto_h1 (llhttp)
    participant Bufs as xBuffer (url/headers)
    participant Router as Resolver
    participant Handler as User Callbacks

    Client->>Conn: TCP data
    Conn->>Proto: proto.on_data(data)
    Proto->>Parser: llhttp_execute(data)
    Parser->>Bufs: on_url → xBufferAppend(url)
    Parser->>Bufs: on_header_field → xBufferAppend(headers_raw)
    Parser->>Bufs: on_header_value → xBufferAppend(headers_raw)
    Proto->>Router: resolve(router, ctx)
    Router-->>Proto: route
    Proto->>Handler: on_request(ctx, route_arg)
    Parser->>Handler: on_body → on_data(chunk)
    Parser->>Proto: on_message_complete
    Conn->>Handler: on_done(ctx, arg)
    Handler->>Conn: xHttpCtxSend
    Conn->>Client: HTTP response (async flush)
    Conn->>Handler: on_close(ctx, route_arg)
```

### Routing

1. **Path match** — Segment-by-segment comparison. Static segments require exact match; `:param` segments match any non-empty string and capture the value.
2. **Method match** — Case-insensitive. A pattern without a method prefix (e.g. `"/any"`) matches any HTTP method.
3. **Fallback** — Path matches but no method matches → 405 Method Not Allowed. No path matches → 404 Not Found. Resolver returns NULL → 404.
4. **Parameter access** — Inside a handler, call `xHttpCtxParam(ctx, "id", &len)` to retrieve the captured value.

### Response Serialization

For an HTTP/1.1 response, `xHttpCtxSend()` writes the following fields in order.

1. Status line (`HTTP/1.1 <code> <reason>\r\n`) is written to the `xIOBuffer`.
2. `Content-Length` header is added automatically.
3. The server chooses `Connection: keep-alive` or `Connection: close` based on the request and shutdown state.
4. User-set headers are appended, excluding `Connection`.
5. Header section is terminated with `\r\n`.
6. Body is appended.
7. `xHttpConnTryFlush()` attempts an immediate write through the transport. On `EAGAIN`, the loop resumes the write when the socket becomes writable.

Choose a single writing API per response. `xHttpCtxTryWrite` uses chunked framing on HTTP/1.1 and permits connection reuse. HTTP/1.0 uses connection close as the delimiter. The original `xHttpCtxWrite` sends raw HTTP/1 bytes and closes the connection at the end. Both APIs use DATA frames on HTTP/2 and HTTP/3. Finish a successful stream with `xHttpCtxEndStream()`.

### Keep-Alive & Pipelining

- HTTP/1.1 connections default to keep-alive. After a response is fully flushed, the parser is reset and the connection waits for the next request.
- The parser pauses at the message boundary and saves any pipelined bytes. Once the upload is complete and the response is written, `on_close` runs before the context is reused for the next request.
- HTTP/1.1 errors generated by the parser or mux set `Connection: close`. A response status set by the application follows the connection's normal reuse policy.

### HTTP/2 Support (h2c Prior Knowledge)

The server supports cleartext HTTP/2 (h2c) via the Prior Knowledge mechanism. HTTP/1.1 and HTTP/2 coexist on the same port — no TLS or Upgrade header required.

#### Protocol Detection

When a new connection is accepted, protocol detection is deferred until the first bytes arrive:

1. If the first 24 bytes match the HTTP/2 connection preface (`PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n`), `xHttpProtoH2Init()` is called.
2. Otherwise, `xHttpProtoH1Init()` is called.
3. If fewer than 24 bytes have arrived but the prefix matches so far, the server waits for more data.

#### Stream Multiplexing

Under HTTP/2, a single TCP connection carries multiple concurrent streams:

- **`xHttpStream_`** — Per-request state (URL, headers, response state). HTTP/1.1 uses a single implicit stream (stream_id = 0); HTTP/2 creates a new stream for each request.
- **Deferred dispatch** — Completed streams are queued during `nghttp2_session_mem_recv()` and dispatched after it returns, avoiding re-entrancy.
- **Response framing** — nghttp2 compresses headers with HPACK. The server queues [response trailers](#response-trailers) with `nghttp2_submit_trailer()` after the body.

#### Key Differences: H1 vs H2

| Feature | HTTP/1.1 (proto_h1) | HTTP/2 (proto_h2) |
| --- | --- | --- |
| Parser | llhttp (byte stream → request) | nghttp2 (byte stream → frame → stream) |
| Multiplexing | None (pipelining at best) | Native, multiple concurrent streams |
| Headers | Plain text `Key: Value` | HPACK compressed pseudo-headers + regular headers |
| Keep-alive | `Connection: keep-alive` header | Always persistent (multiplexed) |
| Response framing | Raw HTTP/1.1 status line + headers + body | HEADERS, optional DATA frames and optional trailing HEADERS |
| Upload backpressure | Pause reads on the connection | Withhold window updates for the paused stream while other streams continue |

### Idle Timeout

Each connection has an idle timeout (default 60 s). If no data is received within this period, the connection is closed automatically. The timeout is reset after each response is sent on a keep-alive connection.

## Relationship with Other Modules

- **xbase** — Uses [`xEventLoop`](../base/event.md) for I/O multiplexing, [`xSocket`](../base/socket.md) for non-blocking socket management, and socket timeouts for idle connection detection.
- **xbuf** — Uses [`xBuffer`](../buf/buf.md) for request parsing accumulation (URL, headers) and [`xIOBuffer`](../buf/io.md) for read/write buffering with scatter-gather I/O.
- **xnet** — Provides `xTlsConf` and the TLS backend abstraction used by `xHttpServerListenTls`.
- **llhttp** — External dependency. Incremental HTTP/1.1 parsing via callbacks, isolated behind the `xHttpProto` vtable in `proto_h1.c`.
- **nghttp2** — External dependency. HTTP/2 frame processing, HPACK header compression, and stream management, isolated behind the `xHttpProto` vtable in `proto_h2.c`.
- **[xquic](../quic.md) and nghttp3** — xquic manages QUIC transport and acknowledgements. `proto_h3.c` uses nghttp3 for HTTP/3 framing and QPACK.
- **OpenSSL / Mbed TLS** — External dependency (TLS backend, compile-time selection via `X_TLS_BACKEND`). Provides TLS handshake, encryption, certificate verification, and ALPN negotiation for `xHttpServerListenTls()`.
