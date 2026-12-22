# client.h — Asynchronous HTTP Client

## Introduction

`client.h` provides `xHttpClient`, an asynchronous HTTP client that integrates libcurl's multi-socket API with xbase's event loop. All network I/O is non-blocking and driven by the event loop; completion callbacks are dispatched on the event loop thread. The client supports GET, POST, PUT, DELETE, PATCH, HEAD methods, streaming upload/download, and Server-Sent Events (SSE).

## Design Philosophy

1. **libcurl Multi-Socket Integration** — xhttp uses `CURLMOPT_SOCKETFUNCTION` + `CURLMOPT_TIMERFUNCTION` so libcurl delegates socket monitoring to `xEventLoop`. No dedicated threads, no polling.

2. **Single-Threaded Callback Model** — All callbacks (`on_response`, `on_data`, `on_read`, `on_done`) run on the event loop thread. No locks needed in callback code.

3. **Streaming Bodies** — Response bytes arrive via `on_data` and the client pulls request bytes via `on_read`. Each direction can pause independently. During a pause libcurl can buffer data already in flight, particularly on a multiplexed connection.

4. **One Config Struct, Four Optional Callbacks** — `xHttpRequestConf` carries the URL, method, headers, and the four callbacks. Any callback left `NULL` is skipped — set `on_done` only for fire-and-forget with completion notification, or set all four for full streaming.

5. **Request lifecycle** — Regular HTTP and SSE requests share the client's curl multi handle. Each has its own completion and cleanup callbacks.

## Architecture

```mermaid
graph TD
    subgraph xHttpClientInternal[xHttpClient Internal]
        MULTI[curl multi handle]
        TIMER_CB[timer callback - CURLMOPT TIMERFUNCTION]
        SOCKET_CB[socket callback - CURLMOPT SOCKETFUNCTION]
        CHECK[check multi info]
    end

    subgraph PerRequest[Per Request]
        REQ[xHttpReq]
        EASY[curl easy handle]
        HDR[xBuffer headers]
        VT[vtable - oneshot or SSE]
    end

    subgraph xbaseEventLoop[xbase Event Loop]
        LOOP[xEventLoop]
        FD_EVT[FD events]
        TIMER_EVT[Timer events]
    end

    SOCKET_CB --> FD_EVT
    TIMER_CB --> TIMER_EVT
    FD_EVT --> LOOP
    TIMER_EVT --> LOOP
    LOOP -->|fd ready| CHECK
    LOOP -->|timeout| CHECK
    CHECK --> VT
    VT -->|on_response / on_data / on_done| APP[User Callbacks]

    REQ --> EASY
    REQ --> HDR
    REQ --> VT

    style MULTI fill:#f5a623,color:#fff
    style LOOP fill:#50b86c,color:#fff
```

## API Reference

### Types

| Type | Description |
| --- | --- |
| `xHttpClient` | Opaque handle to an HTTP client bound to an event loop |
| `xHttpCtx` | Per-request context (status, headers, curl error) — no body field |
| `xHttpInitFunc` | `int (*)(xHttpCtx *ctx, void *arg)` — `on_response`, fired once after headers |
| `xHttpDataFunc` | `int (*)(const char *data, size_t len, void *arg)` — `on_data`, per body chunk |
| `xHttpReadFunc` | `size_t (*)(char *buf, size_t bufsize, void *arg)` — `on_read`, upload pull |
| `xHttpDoneFunc` | `void (*)(xHttpCtx *ctx, void *arg)` — `on_done`, completion |
| `xHttpMethod` | `GET`, `POST`, `PUT`, `DELETE`, `PATCH`, `HEAD`, `OPTIONS`, `TRACE` |
| `xHttpVersion` | `Default`, `H1`, `H2`, `H2TLS`, `H2C`, `H3`, `H3Only` |
| `xHttpRequestConf` | Per-request configuration (URL, method, headers, callbacks) |
| `xHttpClientConf` | Client creation config (TLS, default HTTP version) |
| `xSseEvent` | SSE event delivered to `xSseEventFunc` |
| `xSseEventFunc` | `int (*)(const xSseEvent *ev, void *arg)` — return 0 to continue, non-zero to close |
| `xSseDoneFunc` | `void (*)(int curl_code, void *arg)` — SSE stream end |
| `xTlsConf` | TLS configuration (CA, client cert/key, skip verify) |

### xHttpCtx

```c
XDEF_STRUCT(xHttpCtx) {
    const char *method;       /* Client: NULL             */
    const char *url;          /* Effective URL, or NULL   */
    long        status_code;  /* HTTP status, 0 on failure*/
    int         curl_code;    /* CURLcode, 0 = success    */
    const char *curl_error;   /* Human-readable, or NULL  */
    const char *headers;      /* Raw response headers     */
    size_t      headers_len;
    void       *internal_;    /* Internal (client: NULL)  */
    xHttpVersion http_version; /* Negotiated protocol     */
};
```

All pointers are valid only for the duration of the callback. The library manages their lifetime. There is no `body` field — body data is delivered via `on_data` (or discarded if `on_data` is NULL).

### xHttpRequestConf

```c
XDEF_STRUCT(xHttpRequestConf) {
    const char  *url;            /* Required                       */
    xHttpMethod  method;         /* Default GET                    */
    size_t       content_length; /* Size for on_read (0 = unknown) */
    const char **headers;        /* NULL-terminated "Key: Value"   */
    long         timeout_ms;     /* 0 = no limit                   */
    xHttpVersion http_version;   /* 0 = client default             */

    xHttpInitFunc on_response;   /* Once after response headers    */
    xHttpDataFunc on_data;       /* Per body chunk (NULL = discard)*/
    xHttpReadFunc on_read;       /* Upload provider (NULL = no body) */
    xHttpDoneFunc on_done;       /* Completion (NULL = fire-and-forget) */
};
```

Zero-initialize for defaults: GET, no headers, no body, no callbacks, no timeout.

| Field | Notes |
| --- | --- |
| `content_length` | Set a known upload size or use `0` for an unknown length. The latter uses chunked encoding on HTTP/1.1 and DATA frames on HTTP/2 and HTTP/3. |
| `timeout_ms` | For regular HTTP: total transfer timeout. For SSE: connection-phase timeout only; stalled streams are detected via libcurl's low-speed-time. |
| `on_response` | Called before the first response chunk. Return nonzero to abort. For a bodyless response it runs at completion and its return value is ignored. |
| `on_data` | Return zero to accept, a positive value to pause for redelivery or a negative value to abort. |
| `on_read` | Return the byte count, zero at EOF, `X_HTTP_READ_PAUSE` while waiting for input or `X_HTTP_READ_ABORT` on failure. Leave it `NULL` to send an empty POST. |

### xHttpClientConf

```c
XDEF_STRUCT(xHttpClientConf) {
    const xTlsConf *tls;
    xHttpVersion    http_version;
    int             follow_location;
    long            max_redirects;
    long            timeout_ms;
    long            connect_timeout_ms;
    long            read_timeout_ms;
    const char     *user_agent;
    const char     *proxy;
    const char     *no_proxy;
};
```

`xHttpClientCreate(NULL)` follows up to ten redirects for regular HTTP requests. A zero-initialized configuration disables redirects. Set `follow_location` to a nonzero value to enable them. A `max_redirects` value of zero selects ten. An upload source must be able to provide its bytes again if a redirect requires a replay.

### Lifecycle

| Function | Signature | Description |
| --- | --- | --- |
| `xHttpClientCreate` | `xHttpClient xHttpClientCreate(const xHttpClientConf *conf)` | Create a client. `conf` may be NULL for defaults. |
| `xHttpClientDestroy` | `void xHttpClientDestroy(xHttpClient client)` | Release the client on its loop. Pending regular HTTP requests receive an error via `on_done`. Destruction inside a data callback takes effect after dispatch. |

### Request Submission

All three take `(client, conf, arg)` — there is no separate `on_response` parameter. `Get`/`Post` force the method and delegate to `Do`.

| Function | Signature | Description |
| --- | --- | --- |
| `xHttpClientGet` | `xErrno xHttpClientGet(xHttpClient client, const xHttpRequestConf *conf, void *arg)` | Force `conf->method = GET`, delegate to `Do`. |
| `xHttpClientPost` | `xErrno xHttpClientPost(xHttpClient client, const xHttpRequestConf *conf, void *arg)` | Force `conf->method = POST`, delegate to `Do`. Body via `conf->on_read`. |
| `xHttpClientDo` | `xErrno xHttpClientDo(xHttpClient client, const xHttpRequestConf *conf, void *arg)` | Fully-configured async request. All callbacks come from `conf`. |

`arg` is forwarded unchanged to every callback (`on_response`, `on_data`, `on_read`, `on_done`).

### Flow control and cancellation

Use a unique `arg` for each active transfer. Call these functions from the client's loop outside libcurl data callbacks. A paused upload can still receive a response. The upload and download pause independently.

| Function | Effect |
| --- | --- |
| `xHttpClientResumeUpload(client, arg)` | After `X_HTTP_READ_PAUSE`, ask the provider for more bytes using a fresh destination buffer. |
| `xHttpClientResume(client, arg)` | Replay the paused response chunk to `on_data`. Returning a positive value pauses again. |
| `xHttpClientCancel(client, arg)` | Cancel one `xHttpClientDo` request and invoke its completion callback with an error. Other requests remain active. |

Each function returns `xErrno_Unknown` if the request has finished. A resume also returns that value when its direction is already running. A total timeout continues to apply while the transfer waits for input.

A successful response can start before upload EOF. Keep servicing `on_read` until it returns zero or the transfer completes. When a paused producer finishes, resume the upload so the callback can report EOF.

`xHttpClientResume` can synchronously deliver the saved chunk and additional response bytes. Accept the saved chunk exactly once. A negative return aborts the transfer. If libcurl finishes while the final chunk is paused, libx offers that chunk once more immediately before `on_done`. Release the request's callback state in `on_done` and retire any scheduled resume work there.

### SSE Requests

| Function | Signature | Description |
| --- | --- | --- |
| `xHttpClientGetSse` | `xErrno xHttpClientGetSse(xHttpClient client, const char *url, xSseEventFunc on_event, xSseDoneFunc on_done, void *arg)` | Simple GET SSE subscription. |
| `xHttpClientDoSse` | `xErrno xHttpClientDoSse(xHttpClient client, const xHttpRequestConf *config, xSseEventFunc on_event, xSseDoneFunc on_done, void *arg)` | Fully-configured SSE request — POST + JSON body for LLM APIs. `Accept: text/event-stream` is added automatically. |

See [sse.md](sse.md) for SSE details.

### HTTP Version Configuration

The `xHttpClientConf.http_version` field sets the default for all requests; `xHttpRequestConf.http_version` overrides per-request (0 = use client default).

| Value | Description |
| --- | --- |
| `xHttpVersion_Default` | Inherit the client setting, then libcurl's default |
| `xHttpVersion_H1` | Force HTTP/1.1 |
| `xHttpVersion_H2` | Request HTTP/2 with fallback to HTTP/1.1 |
| `xHttpVersion_H2TLS` | Try HTTP/2 over TLS and use HTTP/1.1 for cleartext |
| `xHttpVersion_H2C` | HTTP/2 cleartext (Prior Knowledge) |
| `xHttpVersion_H3` | Prefer HTTP/3 for HTTPS, allowing libcurl to reuse a connection or fall back. Plain HTTP and builds without H3 use default negotiation. |
| `xHttpVersion_H3Only` | Require HTTPS and HTTP/3 for the request and each redirect. |

Both regular and SSE requests use the policy. The [server option](server.md#http3) is independent. `xHttpClientSupportsHttp3()` checks strict HTTP/3 support in the compiled headers and the loaded libcurl. Preference requires libcurl 7.66 or later with `CURL_VERSION_HTTP3`. Strict selection requires 7.88 or later with that feature.

```c
#include <x/http/client.h>

xErrno get_http3(xHttpClient client, const char *url, xHttpDoneFunc done, void *arg) {
    xHttpRequestConf request = {0};
    request.url = url;
    request.http_version = xHttpVersion_H3Only;
    request.on_done = done;
    return xHttpClientGet(client, &request, arg);
}
```

Strict requests use a dedicated libcurl connection cache, created on first use. A cleartext URL returns `xErrno_InvalidArg` and missing strict support returns `xErrno_NotSupported` before the first upload read. A failed submission leaves callback ownership with the caller. After submission, a redirect to HTTP or failed negotiation reaches `on_done` with a nonzero curl code. For regular requests, inspect `ctx->http_version` in `on_response` or `on_done` for the actual final protocol. It is `xHttpVersion_Default` when unknown.

### TLS Configuration

TLS is configured at client creation time via `xHttpClientConf.tls`. The `xTlsConf` fields are deep-copied internally.

| `xTlsConf` Field | Description |
| --- | --- |
| `ca` | Path to a CA cert file. When set, system CA bundle is bypassed. |
| `cert` | Path to a client cert (PEM) for mTLS. |
| `key` | Path to the client private key (PEM). |
| `key_password` | Passphrase for an encrypted private key. |
| `skip_verify` | Non-zero to skip server cert verification (dev only). |

To change TLS config, destroy and recreate the client.

## Usage Examples

### Simple GET (collect body via `on_data`)

Start the [hello server](server.md#minimal-server-with-graceful-shutdown) on port 8080.

```c
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <x/base/event.h>
#include <x/http/client.h>

struct Resp {
    long       status;
    int        curl_code;
    char      *buf;
    size_t     len;
};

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
    r->status    = ctx->status_code;
    r->curl_code = ctx->curl_code;
    if (ctx->curl_code != 0)
        printf("Error: %s\n", ctx->curl_error ? ctx->curl_error : "?");
    else
        printf("HTTP %ld, %zu bytes\n", r->status, r->len);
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

### HTTPS with TLS configuration

To use a custom CA in the GET example, replace the client creation and set `conf.url` to the HTTPS endpoint.

```c
xTlsConf tls = {0};
tls.ca = "ca.pem";
xHttpClientConf options = {.tls = &tls};
xHttpClient client = xHttpClientCreate(&options);
```

### POST with a static body (`on_read`)

This sends JSON to the [echo server](server.md#echo-server-with-streaming-upload) on port 9090.

```c
#include <stdio.h>
#include <string.h>
#include <x/base/event.h>
#include <x/http/client.h>

struct Upload {
    const char *data;
    size_t      len;
    size_t      off;
    long        status;
};

static size_t on_read(char *buf, size_t bufsize, void *arg) {
    struct Upload *u = arg;
    size_t remaining = u->len - u->off;
    if (remaining == 0) return 0;            /* EOF */
    size_t n = bufsize < remaining ? bufsize : remaining;
    memcpy(buf, u->data + u->off, n);
    u->off += n;
    return n;
}

static void on_done(xHttpCtx *ctx, void *arg) {
    struct Upload *u = arg;
    u->status = ctx->status_code;
    if (ctx->curl_code == 0)
        printf("POST → HTTP %ld\n", ctx->status_code);
    else
        printf("Error: %s\n", ctx->curl_error);
    xEventLoopStop(xEventLoopCurrent());
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    xHttpClient client = xHttpClientCreate(NULL);

    const char *body = "{\"key\": \"value\"}";
    struct Upload up = { body, strlen(body), 0, 0 };

    const char *headers[] = {
        "Content-Type: application/json",
        NULL,
    };

    xHttpRequestConf conf = {0};
    conf.url            = "http://127.0.0.1:9090/echo";
    conf.method         = xHttpMethod_POST;
    conf.content_length = up.len;
    conf.headers        = headers;
    conf.on_read        = on_read;
    conf.on_done        = on_done;

    xErrno rc = xHttpClientPost(client, &conf, &up);
    if (rc == xErrno_Ok) xEventLoopRun(loop, X_RUN_DEFAULT);
    xHttpClientDestroy(client);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return up.status == 200 ? 0 : 1;
}
```

### POST with chunked streaming upload

Leave `content_length` at zero for a generated stream of unknown length. In this example the producer owns the source bytes until the callback has copied them. Once a paused source has data or reaches EOF, set its fields and call `xHttpClientResumeUpload(client, source)` on the owner loop.

```c
struct Source {
    const char *data;
    size_t remaining;
    int finished;
};

static size_t on_read_chunked(char *buf, size_t bufsize, void *arg) {
    struct Source *source = arg;
    if (!source->remaining) return source->finished ? 0 : X_HTTP_READ_PAUSE;
    size_t n = source->remaining < bufsize ? source->remaining : bufsize;
    memcpy(buf, source->data, n);
    source->data += n;
    source->remaining -= n;
    return n;
}

static xErrno upload(xHttpClient client, const char *url, struct Source *source,
                     xHttpDoneFunc done) {
    xHttpRequestConf conf = {0};
    conf.url = url;
    conf.on_read = on_read_chunked;
    conf.on_done = done;
    return xHttpClientPost(client, &conf, source);
}
```

### Streaming download (write to file as chunks arrive)

This snippet uses a synchronous file write. For a slow sink, pause and schedule a resume on the client loop once the sink can accept the chunk.

```c
static int on_data_to_file(const char *data, size_t len, void *arg) {
    FILE *f = arg;
    return fwrite(data, 1, len, f) == len ? 0 : -1;
}

static void close_file(xHttpCtx *ctx, void *arg) {
    if (fclose(arg) != 0 || ctx->curl_code != 0)
        fprintf(stderr, "Download failed\n");
}

static xErrno download(xHttpClient client, const char *url) {
    FILE *f = fopen("out.bin", "wb");
    if (!f) return xErrno_SysError;
    xHttpRequestConf conf = {0};
    conf.url     = url;
    conf.on_data = on_data_to_file;
    conf.on_done = close_file;
    xErrno rc = xHttpClientGet(client, &conf, f);
    if (rc != xErrno_Ok) fclose(f);
    return rc;
}
```

### Inspect headers before deciding to download

`on_response` runs immediately before the first chunk reaches `on_data`. Return nonzero to abort delivery. If the response has no body, the callback runs at completion. In the GET example, set `conf.on_response = on_response;` before submitting the request.

```c
static int on_response(xHttpCtx *ctx, void *arg) {
    (void)arg;
    if (ctx->status_code != 200) {
        printf("Not OK: %ld, aborting\n", ctx->status_code);
        return 1;                         /* abort — on_done fires with error */
    }
    return 0;                             /* continue to on_data */
}
```

## Body Collection Pattern

The library deliberately does not provide a built-in "collect body into a buffer" helper — it is a few lines of user code, and inlining it lets you choose your own allocator and growth strategy. The pattern is always the same:

```c
struct Body { char *data; size_t len, cap; };

static int body_collect(const char *data, size_t len, void *arg) {
    struct Body *b = arg;
    if (len > SIZE_MAX - b->len - 1) return -1;
    size_t needed = b->len + len + 1;
    if (needed > b->cap) {
        size_t ncap = b->cap ? b->cap : 4096;
        while (ncap < needed && ncap <= SIZE_MAX / 2) ncap *= 2;
        if (ncap < needed) ncap = needed;
        char *p = realloc(b->data, ncap);
        if (!p) return -1;                /* abort on OOM */
        b->data = p;
        b->cap  = ncap;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    b->data[b->len] = '\0';               /* NUL-terminate for convenience */
    return 0;
}
```

Pass `body_collect` as `conf.on_data` and read `b->data` / `b->len` from `on_done`. The same pattern works for `on_read` upload in reverse — keep an offset and copy out of your source buffer.

## Use Cases

1. **REST API Integration** — Async calls to microservices, cloud APIs, or webhooks from an event-driven C application.
2. **Streaming Uploads / Downloads** — Large file transfers without buffering the whole payload in memory. Use `on_read` to pull from a file or generator; use `on_data` to write chunks to disk as they arrive.
3. **LLM API Calls** — `xHttpClientDoSse()` with POST + JSON body to stream from OpenAI, Anthropic, or any OpenAI-compatible API. See [sse.md](sse.md).
4. **Conditional Fetches** — Inspect status and headers in `on_response`, abort early on 3xx/4xx before any body data is transferred.
5. **Health Checks / Monitoring** — Periodically poll endpoints from a timer callback on the same event loop.

## Best Practices

- **Don't block in callbacks.** All callbacks run on the event loop thread. Blocking delays every other I/O on the loop.
- **Copy data you need to keep.** Pointers in `xHttpCtx` (`headers`, `curl_error`) and the `data` pointer in `on_data` are valid only during the callback.
- **Use `xHttpClientDo()` for full control.** `Get`/`Post` are thin wrappers that force the method — `Do` accepts whatever is in `conf`.
- **Destroy the client before the event loop.** Keep callback arguments alive until the last completion callback returns. A regular HTTP request can complete during `xHttpClientDestroy()`.
- **Check `curl_code` first.** A `curl_code` of 0 means the HTTP transfer succeeded; then check `status_code` for the HTTP-level result. Non-zero `curl_code` indicates a transport/DNS/TLS failure.
- **Never use `skip_verify` in production.** It disables all certificate validation. Use a proper CA path or system CA bundle instead.
- **For SSE, `timeout_ms` only covers the connection phase.** Once the stream is established, stalled streams are detected via libcurl's low-speed-time mechanism, preventing premature disconnection during slow LLM token generation.

## Comparison with Other Libraries

| Feature | xhttp client.h | libcurl easy API | cpp-httplib | Python requests |
| --- | --- | --- | --- | --- |
| **I/O Model** | Async (event loop) | Blocking | Blocking | Blocking |
| **Event Loop** | xEventLoop integration | None (or manual multi) | None | None (asyncio separate) |
| **Streaming Upload** | `on_read` callback | `READFUNCTION` | No | No (stream=...) |
| **Streaming Download** | `on_data` callback | `WRITEFUNCTION` | No | `iter_content` |
| **SSE Support** | Built-in (`GetSse`/`DoSse`) | Manual parsing | No | No (needs `sseclient`) |
| **TLS Config** | `xHttpClientConf.tls` at creation | `curl_easy_setopt` (manual) | Built-in | `verify`/`cert` params |
| **Thread Model** | Single-threaded callbacks | One thread per request | One thread per request | One thread per request |
| **Language** | C99 | C | C++ | Python |

## Implementation Details

### libcurl + xEventLoop Integration

```mermaid
sequenceDiagram
    participant App as Application
    participant Client as xHttpClient
    participant Curl as CurlMulti
    participant L as xEventLoop

    App->>Client: xHttpClientDo(client, &conf, arg)
    Client->>Curl: curl_multi_add_handle(easy)
    Curl->>Client: socket callback fd POLL_IN
    Client->>L: xEventAdd(fd, READ)
    L->>Client: fd ready
    Client->>Curl: curl_multi_socket_action(fd)
    opt Streaming upload
        Curl->>Client: read callback
        Client->>App: on_read(buf, size, arg)
        opt Source waits for input
            App-->>Client: X_HTTP_READ_PAUSE
            App->>Client: xHttpClientResumeUpload(client, arg)
        end
    end
    Curl->>Client: header callback / write callback
    Client->>App: on_response(ctx, arg)
    loop Each response chunk
        Client->>App: on_data(data, len, arg)
        opt Consumer needs capacity
            App-->>Client: positive return
            App->>Client: xHttpClientResume(client, arg)
            Client->>App: on_data with the saved bytes
        end
    end
    Note over Curl: Transfer complete
    Client->>Curl: curl_multi_info_read()
    Client->>App: on_done(ctx, arg)
```

### Socket Callback Flow

When libcurl needs to monitor a socket, it calls `socket_callback`:

1. **`CURL_POLL_REMOVE`** — Unregister the fd from the event loop (`xEventDel`).
2. **`CURL_POLL_IN`/`OUT`/`INOUT`** — Register or update the fd with the event loop (`xEventAdd`/`xEventMod`).

Each socket gets an `xHttpSocketCtx_` mapping the fd back to the client and event source.

### Timer Callback Flow

When libcurl needs a timeout:

1. **`timeout_ms == -1`** — Cancel any existing timer.
2. **`timeout_ms == 0`** — Defer work with a zero-delay `xTimerStart` so that the current libcurl call returns first.
3. **`timeout_ms > 0`** — Schedule a one-shot `xTimerStart` with a delay of at most 200 ms for threaded DNS progress.

When the timer fires, `curl_multi_socket_action(CURL_SOCKET_TIMEOUT)` is called.

### Request Lifecycle

```mermaid
stateDiagram-v2
    [*] --> Submitted: xHttpClientDo/Get/Post
    Submitted --> InFlight: curl_multi_add_handle
    InFlight --> HeadersReceived: all headers parsed
    HeadersReceived --> Streaming: on_response fires
    Streaming --> Done: curl reports CURLMSG_DONE
    Done --> CallbackInvoked: on_done(ctx)
    CallbackInvoked --> CleanedUp: free buffers + easy handle
    CleanedUp --> [*]

    InFlight --> Aborted: xHttpClientDestroy
    Aborted --> CallbackInvoked: on_done(error ctx)
```
