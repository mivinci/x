# xhttp — Asynchronous HTTP

`xhttp` provides HTTP clients and servers, Server-Sent Events (SSE) and WebSockets
on [`xEventLoop`](../base/event.md). The client and server use llhttp for
HTTP/1.1 and nghttp2 for HTTP/2 over TCP. Optional HTTP/3 uses nghttp3 and
[xquic](../quic.md) over UDP.

| Guide | C API |
| --- | --- |
| [HTTP client](client.md) | `xHttpClient` in `<x/http/client.h>` owns the connection pool, proxy routes, TLS settings and request deadlines. |
| [SSE client](sse.md) | `xHttpClientGetSse` and `xHttpClientDoSse` use the same pool and deliver parsed events. |
| [HTTP server](server.md) | `xHttpServer` in `<x/http/server.h>` uses a custom resolver or `xHttpMuxResolve` and the same response API across protocols. |
| [WebSocket client](ws_client.md) | `xWsConnect` in `<x/http/ws.h>` opens an independent TCP or TLS connection. |
| [WebSocket server](ws_server.md) | `xWsUpgrade` upgrades a request in a handler. `xWsServe` starts a WebSocket server at `GET /`. |
| [TLS](tls.md) | `xTlsConf` configures trust, certificates and mutual TLS. |

## Architecture

```mermaid
graph TD
    HTTP["Do / DoBytes / Get / Post"] --> CLIENT["xHttpClient"]
    SSE["GetSse / DoSse"] --> CLIENT
    CLIENT --> POOL["Route queues and connection pool"]
    POOL --> TCP["TCP and TLS · H1 / H2"]
    POOL --> QUIC["QUIC · H3"]
    WS["xWsConnect"] --> WSTCP["WebSocket over TCP or TLS"]
    SERVER["xHttpServer"] --> TCP
    SERVER --> QUIC
    SERVER --> ROUTES["xHttpMux or custom resolver"]
    TCP --> LOOP["xEventLoop"]
    QUIC --> LOOP
    WSTCP --> LOOP
```

The [client protocol preference](client.md#http-version-configuration) defaults
to H1 for HTTP and TLS negotiation of H2 or H1 for HTTPS. Enable `X_QUIC` and
`X_HTTP3` to build both HTTP/3 paths. Set `http_version` on the client or
request to select H3.
The server can [listen on UDP](server.md#http3) alongside TCP on the same port.

## Request callbacks

Client and server callbacks run on their owning loops and share `xHttpCtx`.
On the client, `url` is the effective URL and `headers` contains response
header text. On the server, `method`, `url` and `headers` describe the incoming
request. `http_version` reports the actual protocol when known.

| Type | Ordinary client request | Server request |
| --- | --- | --- |
| `xHttpInitFunc` | `on_response` runs before the first body chunk or at completion, including early failure. | `on_request` runs after the request headers. |
| `xHttpReadFunc` | `on_read` supplies upload bytes. `xHttpClientDoBytes` accepts a borrowed buffer instead. | — |
| `xHttpDataFunc` | `on_data` consumes response bytes. | `on_data` consumes request bytes. |
| `xHttpDoneFunc` | `on_done` reports transfer completion. | `on_done` runs when the request is fully received. |
| `xHttpCloseFunc` | — | `on_close` runs before the server releases or reuses the request context. |

### Client lifetime and flow control

An accepted request can receive a response while still uploading. Return zero
from `on_data` to accept a chunk, a positive value to pause for redelivery with
`xHttpClientResume`, or a negative value to abort. An upload source can return
`X_HTTP_READ_PAUSE` and later resume with `xHttpClientResumeUpload`. Copy any
data needed beyond the callback. See the [body collection example](client.md#body-collection-pattern).

Check the submission `xErrno` first. Only accepted requests receive callbacks.
At completion, check `ctx->curl_code` against `xHttpClientError_Ok` before
using `ctx->status_code`. A successful transfer can carry a 4xx or 5xx status.
`ctx->curl_error` provides an optional diagnostic.
[SSE completion](sse.md#stopping-and-completion) uses the same
[transfer results](client.md#transfer-results) and treats 4xx and 5xx as errors.

### Server lifetime and flow control

Use `xHttpCtxSetUser` to set the argument for `on_data` and `on_done`. Retrieve
it with `xHttpCtxUser` in `on_close` to release per-request state, including
after a disconnect or rejected upload. To pause, call `xHttpCtxPauseBody` in
`on_data` and return zero to accept the current chunk. `xHttpCtxResumeBody`
continues with the next bytes. A nonzero return rejects the upload with 413
when the server can still respond.

Send a complete response with `xHttpCtxSend` or stream with `xHttpCtxWrite` and
`xHttpCtxEndStream`. `xHttpServerShutdown` stops admission and drains active
requests. The [server guide](server.md#lifecycle) covers listener ownership
and the drain callback.

## Quick Start

Run the server first. The client requests `GET /hello` on the loopback interface.

### Client (GET request)

```c
#include <stdio.h>

#include <x/base/event.h>
#include <x/http/client.h>

static int on_data(const char *data, size_t len, void *arg) {
  (void)arg;
  return fwrite(data, 1, len, stdout) == len ? 0 : -1;
}

static void on_done(xHttpCtx *ctx, void *arg) {
  int *success = arg;
  *success     = ctx->curl_code == xHttpClientError_Ok && ctx->status_code == 200;
  if (ctx->curl_error) fprintf(stderr, "%s\n", ctx->curl_error);
  xEventLoopStop(xEventLoopCurrent());
}

int main(void) {
  xEventLoop loop = xEventLoopCreate();
  if (!loop) return 1;
  xEventLoopEnter(loop);

  xHttpClientConf  options = {.proxy = "", .timeout_ms = 5000};
  xHttpClient      client  = xHttpClientCreate(&options);
  xHttpRequestConf conf    = {0};
  conf.url                 = "http://127.0.0.1:8080/hello";
  conf.on_data             = on_data;
  conf.on_done             = on_done;

  int success = 0;
  if (client && xHttpClientGet(client, &conf, &success) == xErrno_Ok)
    xEventLoopRun(loop, X_RUN_DEFAULT);

  xHttpClientDestroy(client);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  return success ? 0 : 1;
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

  xHttpMux       mux   = xHttpMuxCreate();
  xHttpRouteConf route = {
    .pattern = "GET /hello",
    .on_done = on_hello,
  };

  xHttpServerConf sconf = {0};
  sconf.resolve         = xHttpMuxResolve;
  sconf.router          = mux;

  xHttpServer server = NULL;
  if (mux && xHttpMuxHandle(mux, &route) == xErrno_Ok) server = xHttpServerCreate(&sconf);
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

- **xbase** drives socket readiness and [timers](../base/event.md#timers).
- **xbuf** provides [linear buffers](../buf/buf.md) for header and event parsing
  and [I/O buffers](../buf/io.md) for queued data.
- **xnet** provides DNS resolution, TCP connections and TLS.
- **xquic** supplies QUIC connections, TLS 1.3 and stream flow control for HTTP/3.
