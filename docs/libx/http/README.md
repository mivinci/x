# xhttp — Asynchronous HTTP

## Introduction

**xhttp** is libx's HTTP module: a fully asynchronous HTTP **client** and **server**, plus **WebSocket** and **SSE** support — all powered by xbase's event loop.

- The **client** uses libcurl's multi-socket API for non-blocking HTTP, SSE streaming, and WebSocket connections. TLS is configured at client creation time via `xTlsConf` (custom CA, mTLS, verification control).
- The **server** uses an `xHttpProto` vtable for protocol-abstracted parsing, supporting both HTTP/1.1 (llhttp) and HTTP/2 (nghttp2, h2c Prior Knowledge) on the same port. Routing is decoupled into an `xHttpMux` and resolved per-request via a pluggable resolver callback. TLS listeners via `xHttpServerListenTls`.
- **WebSocket** support is symmetric: `xWsConnect()` for clients, `xWsUpgrade()` (inside an HTTP handler) or `xWsServe()` (one-liner) for servers. Frame codec, ping/pong, fragment reassembly, and close negotiation are handled automatically.

## Unified Type Model

The client and server share `xHttpCtx` and the callbacks for headers, body chunks and completion. The client can also pull upload bytes from a producer. The server has a separate callback for the end of each request's lifetime.

### The `xHttpCtx` struct

```c
XDEF_STRUCT(xHttpCtx) {
  const char *method;       /* Request method (server: from request line; client: NULL) */
  const char *url;          /* Request target on the server, effective URL on the client */
  long        status_code;  /* HTTP status code (e.g. 200), 0 on failure                 */
  int         curl_code;    /* CURLcode (client only; 0 = CURLE_OK)                      */
  const char *curl_error;   /* Human-readable curl error, or NULL (client only)          */
  const char *headers;      /* Raw headers (NUL-terminated)                              */
  size_t      headers_len;  /* Length of headers in bytes                               */
  void       *internal_;    /* Internal use (server-side response state)                 */
};
```

Body bytes arrive in `on_data`. Copy any bytes you need to keep before the callback returns. A client can supply an upload incrementally through `on_read`.

### Request callbacks

| Type | Signature | Client | Server |
| --- | --- | --- | --- |
| `xHttpInitFunc` | `int (xHttpCtx *, void *)` | `on_response` — fired once after response headers | `on_request` — fired once after request headers |
| `xHttpDataFunc` | `int (const char *, size_t, void *)` | `on_data` — response body chunks | `on_data` — request body chunks |
| `xHttpReadFunc` | `size_t (char *, size_t, void *)` | `on_read` — pull request body for upload | *(not used)* |
| `xHttpDoneFunc` | `void (xHttpCtx *, void *)` | `on_done` — transfer complete | `on_done` — request fully received |
| `xHttpCloseFunc` | `void (xHttpCtx *, void *)` | — | `on_close` — request context about to be released or reused |

Return zero from `on_data` to accept a chunk. A client can return a positive value to pause and call `xHttpClientResume` to receive that chunk again. A negative value aborts the transfer. On the server any nonzero return rejects the upload with 413 if a response can still be sent.

### Callback lifetime

The diagram shows a completed request. The two columns describe independent operations. A server handler can reply as soon as it receives the headers or finish its response later on the same loop.

```
 ┌─────────────── Client (libcurl) ───────────────┐     ┌─────────────── Server (llhttp / nghttp2) ───────────────┐
 │                                                 │     │                                                          │
 │  xHttpClientDo(client, &conf, arg)              │     │  resolver(router, ctx) → xHttpRouteInfo                  │
 │         │                                       │     │         │                                                │
 │         ▼                                       │     │         ▼                                                │
 │  headers received ──► on_response(ctx, arg)     │     │  headers received ──► on_request(ctx, arg)               │
 │         │                  (xHttpInitFunc)      │     │         │                  (xHttpInitFunc)                │
 │         ▼                                       │     │         ▼                                                │
 │  each body chunk ──► on_data(data, len, arg)    │     │  each body chunk ──► on_data(data, len, arg)            │
 │         │                  (xHttpDataFunc)      │     │         │                  (xHttpDataFunc)                │
 │         ▼                                       │     │         ▼                                                │
 │  upload pulled ◄── on_read(buf, n, arg)         │     │  (no on_read on server)                                  │
 │         │                  (xHttpReadFunc)      │     │                                                          │
 │         ▼                                       │     │         ▼                                                │
 │  transfer done ───► on_done(ctx, arg)           │     │  request complete ──► on_done(ctx, arg)                 │
 │                          (xHttpDoneFunc)        │     │         ▼                                                │
 │                                                 │     │  request ends ──────► on_close(ctx, route_arg)           │
 └─────────────────────────────────────────────────┘     └──────────────────────────────────────────────────────────┘
```

## Design Philosophy

1. **Event Loop Integration** — xhttp registers libcurl's sockets (client) and the listening + connection sockets (server) with [`xEventLoop`](../base/event.md). All callbacks run on the event loop thread — no locks.

2. **Streaming First** — Bodies flow through callbacks as chunks, never buffered in full by the library. Uploads are pulled via `on_read`, downloads pushed via `on_data`. Collect-into-buffer helpers are a few lines of user code (see [client.md](client.md#body-collection-pattern)).

3. **Decoupled Routing (server)** — `xHttpServerCreate(conf)` takes a resolver callback. The built-in `xHttpMux` + `xHttpMuxResolve` covers the common case; custom resolvers can dispatch on any criterion (method, host, header).

4. **Request lifetime** — The client context is borrowed for each callback. On the server, release per-request state in `on_close`. A disconnect or a rejected upload can skip `on_done`.

5. **Shutdown** — `xHttpServerShutdown` stops admission and drains active HTTP requests. The [server guide](server.md#lifecycle) covers listener ownership and the optional drain callback.

## Architecture

```mermaid
graph TD
    subgraph "Application"
        APP["User Code"]
    end

    subgraph "xhttp Client"
        CLIENT["xHttpClient"]
        TLS_CLI["TLS Config<br/>(xTlsConf)"]
        ONESHOT["Oneshot Request<br/>(Do / Get / Post)"]
        SSE["SSE Request<br/>(GetSse / DoSse)"]
        WS_C["WebSocket Client<br/>(xWsConnect)"]
        PARSER["SSE Parser<br/>(W3C spec)"]
    end

    subgraph "xhttp Server"
        SERVER["xHttpServer"]
        RESOLVER["Resolver<br/>(xHttpMuxResolve or custom)"]
        MUX["xHttpMux<br/>(pattern router)"]
        PROTO["xHttpProto vtable<br/>(H1 / H2)"]
        WS_S["WebSocket Server<br/>(xWsUpgrade / xWsServe)"]
    end

    subgraph "xbase"
        LOOP["xEventLoop"]
        TIMER["Timers"]
        FD["FD Events"]
    end

    APP -->|"xHttpClientDo/Get/Post"| ONESHOT
    APP -->|"xHttpClientGetSse/DoSse"| SSE
    APP -->|"xWsConnect"| WS_C
    APP -->|"xHttpServerCreate + Listen"| SERVER
    APP -->|"xHttpMuxHandle"| MUX
    APP -->|"xWsUpgrade / xWsServe"| WS_S
    APP -->|"xHttpClientConf.tls"| TLS_CLI

    ONESHOT --> CLIENT
    SSE --> PARSER --> CLIENT
    WS_C --> CLIENT
    TLS_CLI --> CLIENT

    SERVER --> RESOLVER
    RESOLVER --> MUX
    SERVER --> PROTO
    MUX --> WS_S

    CLIENT --> LOOP
    SERVER --> LOOP
    TIMER --> LOOP
    FD --> LOOP

    style CLIENT fill:#4a90d9,color:#fff
    style SERVER fill:#4a90d9,color:#fff
    style LOOP fill:#50b86c,color:#fff
    style PROTO fill:#9b59b6,color:#fff
```

## Sub-Module Overview

| File | Description | Doc |
| --- | --- | --- |
| `client.h` | Async HTTP client (xHttpCtx, xHttpRequestConf, GET/POST/Do, SSE) | [client.md](client.md) |
| `server.h` | Async HTTP/1.1 & HTTP/2 server (resolver, xHttpMux, xHttpCtx write API) | [server.md](server.md) |
| `sse.c` | SSE stream parser and request handler | [sse.md](sse.md) |
| `ws.h` (server) | WebSocket server API (xWsUpgrade, xWsServe, send, close) | [ws_server.md](ws_server.md) |
| `ws.h` (client) | WebSocket client API (xWsConnect, send, close) | [ws_client.md](ws_client.md) |
| *(guide)* | TLS deployment guide (cert generation, one-way TLS, mTLS) | [tls.md](tls.md) |

## Quick Start

Run the server example first. The client connects to its `GET /hello` route on the loopback interface.

### Client (GET request)

```c
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <x/base/event.h>
#include <x/http/client.h>

/* A tiny accumulator — body chunks arrive via on_data. */
struct Resp { long status; char *buf; size_t len; };

static int on_data(const char *data, size_t len, void *arg) {
    struct Resp *r = arg;
    if (len > SIZE_MAX - r->len - 1) return -1;
    char *buf = realloc(r->buf, r->len + len + 1);
    if (!buf) return -1;
    r->buf = buf;
    memcpy(r->buf + r->len, data, len);
    r->len += len;
    r->buf[r->len] = '\0';
    return 0;
}

static void on_done(xHttpCtx *ctx, void *arg) {
    struct Resp *r = arg;
    r->status = ctx->curl_code == 0 ? ctx->status_code : 0;
    if (ctx->curl_code != 0)
        printf("Error: %s\n", ctx->curl_error ? ctx->curl_error : "?");
    else
        printf("HTTP %ld: %s\n", r->status, r->buf ? r->buf : "(empty)");
    xEventLoopStop(xEventLoopCurrent());
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    xHttpClient client = xHttpClientCreate(NULL);

    xHttpRequestConf conf = {0};
    conf.url     = "http://127.0.0.1:8080/hello";
    conf.on_data = on_data;
    conf.on_done = on_done;

    struct Resp r = {0};
    if (client && xHttpClientGet(client, &conf, &r) == xErrno_Ok)
        xEventLoopRun(loop, X_RUN_DEFAULT);

    xHttpClientDestroy(client);
    free(r.buf);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return r.status == 200 ? 0 : 1;
}
```

### Server (router + handler)

```c
#include <stdio.h>

#include <x/base/event.h>
#include <x/http/server.h>

static void on_hello(xHttpCtx *ctx, void *arg) {
    (void)arg;
    xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
    xHttpCtxSend(ctx, "Hello, World!\n", 14);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    xHttpMux mux = xHttpMuxCreate();
    xHttpRouteConf route = {
        .pattern    = "GET /hello",
        .on_done    = on_hello,
    };

    xHttpServerConf sconf = {0};
    sconf.resolve = xHttpMuxResolve;
    sconf.router  = mux;

    xHttpServer server = NULL;
    if (mux && xHttpMuxHandle(mux, &route) == xErrno_Ok)
        server = xHttpServerCreate(&sconf);
    int listening = server && xHttpServerListen(server, "127.0.0.1", 8080) == xErrno_Ok;
    if (listening) {
        printf("Listening on 127.0.0.1:8080\n");
        xEventLoopRun(loop, X_RUN_DEFAULT);
    }

    xHttpServerDestroy(server);
    xHttpMuxDestroy(mux);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return listening ? 0 : 1;
}
```

## Relationship with Other Modules

- **xbase** — Uses [`xEventLoop`](../base/event.md) for I/O multiplexing and [`xTimerStart`](../base/event.md#timers) for request and idle-connection timeouts.
- **xbuf** — Uses [`xBuffer`](../buf/buf.md) for header accumulation and [`xIOBuffer`](../buf/io.md) for connection read/write buffering.
- **xnet** — Provides `xTlsConf`, `xTlsCtx`, and DNS resolution used by client, server, and WebSocket code.
- **libcurl** — External dependency (client). Multi-socket API (`curl_multi_socket_action`) for non-blocking HTTP and SSE.
- **llhttp** — External dependency (server). Incremental HTTP/1.1 parsing, isolated behind the `xHttpProto` vtable in `proto_h1.c`.
- **nghttp2** — External dependency (server). HTTP/2 frame processing and HPACK, isolated behind the `xHttpProto` vtable in `proto_h2.c`.
