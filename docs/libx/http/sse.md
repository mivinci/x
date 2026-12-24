# Server-Sent Events

The C API in `<x/http/client.h>` runs one subscription on an existing
[HTTP client](client.md). Each subscription shares the client's connection pool,
request limit, proxy selection, TLS settings and HTTP version preferences.
Callbacks run on the owning event loop.

## Subscribing

| Function returning `xErrno` | Use |
| --- | --- |
| `xHttpClientGetSse(client, url, on_event, on_done, arg)` | GET with client defaults. |
| `xHttpClientDoSse(client, &conf, on_event, on_done, arg)` | Use `xHttpRequestConf` to select the method, headers, connection timeout, version and upload source. |

Supply a URL and a non-NULL `on_event`. The optional `on_done` argument receives
the transfer result. These callbacks replace `conf.on_response`, `conf.on_data`
and `conf.on_done`. The client copies the URL and headers at submission.
`xErrno_Ok` queues the subscription. A synchronous error invokes no callbacks.

- `Accept` defaults to `text/event-stream` and `Cache-Control` to `no-cache`.
  Explicit request fields override the defaults. An empty value suppresses a field.
- SSE ignores `follow_location`. A 4xx or 5xx response ends the stream with
  `xHttpClientError_Status` (22) before body delivery. Other final responses,
  including 3xx, feed their bodies to the parser regardless of `Content-Type`.
- For a POST, `conf.on_read` supplies bytes using the [ordinary upload contract](client.md#callbacks).
  A positive `content_length` specifies the exact size. Zero with a reader
  streams an unknown length. A NULL reader sends an empty POST. After
  `X_HTTP_READ_PAUSE`, call `xHttpClientResumeUpload(client, arg)` on the
  owning loop when data or EOF is ready.
- `on_read`, `on_event` and `on_done` receive the same `arg`. Give each active
  request a unique argument and keep its state alive through completion.

## Timeouts

A positive `conf.timeout_ms` overrides `xHttpClientConf.connect_timeout_ms`
(default 300000 ms) for a new connection. An existing handshake keeps its
original timer. The connection timeout covers DNS, proxy negotiation and TLS.
QUIC also applies the client's `connect_timeout_ms` to its own handshake.

SSE ignores the client's total and read timeouts. Queue time has no total
deadline. A fixed **30-second idle timer** starts when the client assigns a
stream, including the wait for the first body byte. Each incoming response
body chunk resets it, even a comment or a partial line. Headers and outgoing
upload bytes do not reset it. Expiry reports `xHttpClientError_Timeout` (28).

## Event delivery

`int on_event(const xSseEvent *ev, void *arg)` receives one event at a time.
A blank line dispatches an event if the parser has seen a `data` field, even an
empty one. Comments beginning with `:` and unknown fields are ignored. EOF
discards an unfinished event. Copy the NUL-terminated strings before returning.

| `xSseEvent` field | Meaning |
| --- | --- |
| `event` | Event type, defaulting to `"message"` when omitted. |
| `data` | Successive `data` lines joined with `\n`. The parser removes one optional space after the colon. |
| `id` | Last nonempty ID, initially NULL. An empty ID or one containing NUL leaves the previous ID in place. |
| `retry` | Last decimal retry delay in milliseconds, initially -1. |

The ID and retry delay persist across events. The application decides whether
to reconnect and which `Last-Event-ID` header to send on the next request.

The parser accepts LF, CR and CRLF. A CRLF pair counts as one line ending
even when it spans two body chunks.

## Stopping and completion

Return zero from `on_event` to continue. Any nonzero value stops delivery and
reports `xHttpClientError_Write` (23). Record an intentional stop in `arg`
before returning. SSE has no pause result for event delivery.
`xHttpClientCancel` returns `xErrno_InvalidArg` for an active SSE subscription
when called outside a callback. Destroying the client ends pending subscriptions
and ordinary requests with `xHttpClientError_Aborted` (42).

`void on_done(int curl_code, void *arg)` runs once for an accepted subscription
if supplied, including on connection failure or client destruction. Its integer
argument carries the same stable [transfer results](client.md#transfer-results)
as `xHttpCtx.curl_code`. A clean stream end yields `xHttpClientError_Ok` (0).
Use an ordinary request when you need the HTTP status, headers or error body.

## GET example

Register the [streaming response handler](server.md#server-sent-events-streaming-response)
on port 8080. The client prints each event and exits when the response ends.

```c
#include <stdio.h>

#include <x/base/event.h>
#include <x/http/client.h>

static int on_event(const xSseEvent *ev, void *arg) {
  (void)arg;
  printf("[%s] %s\n", ev->event, ev->data);
  return 0;
}

static void on_done(int code, void *arg) {
  int *result = arg;
  *result     = code;
  xEventLoopStop(xEventLoopCurrent());
}

int main(void) {
  xEventLoop loop = xEventLoopCreate();
  if (!loop) return 1;
  xEventLoopEnter(loop);

  xHttpClientConf options = {.proxy = ""};
  xHttpClient     client  = xHttpClientCreate(&options);
  int             result  = xHttpClientError_Aborted;
  const char     *url     = "http://127.0.0.1:8080/events";
  if (client && xHttpClientGetSse(client, url, on_event, on_done, &result) == xErrno_Ok)
    xEventLoopRun(loop, X_RUN_DEFAULT);

  xHttpClientDestroy(client);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  return result == xHttpClientError_Ok ? 0 : 1;
}
```

## POST with a JSON body

This example assumes an endpoint that accepts `POST /events` and sends
`data: [DONE]` followed by a blank line. The client stops on that marker and
checks the completion code to distinguish a requested stop from a broken stream.

```c
#include <stdio.h>
#include <string.h>

#include <x/base/event.h>
#include <x/http/client.h>

struct StreamCtx {
  const char *payload;
  size_t      remaining;
  int         got_done;
  int         success;
};

static size_t on_read(char *buf, size_t capacity, void *arg) {
  struct StreamCtx *stream = arg;
  size_t            n      = stream->remaining < capacity ? stream->remaining : capacity;
  memcpy(buf, stream->payload, n);
  stream->payload += n;
  stream->remaining -= n;
  return n;
}

static int on_event(const xSseEvent *ev, void *arg) {
  struct StreamCtx *stream = arg;
  if (strcmp(ev->data, "[DONE]") == 0) {
    stream->got_done = 1;
    return 1;
  }
  puts(ev->data);
  return 0;
}

static void on_done(int code, void *arg) {
  struct StreamCtx *stream = arg;
  stream->success          = stream->got_done && code == xHttpClientError_Write;
  xEventLoopStop(xEventLoopCurrent());
}

int main(void) {
  xEventLoop loop = xEventLoopCreate();
  if (!loop) return 1;
  xEventLoopEnter(loop);

  xHttpClientConf  options   = {.proxy = ""};
  xHttpClient      client    = xHttpClientCreate(&options);
  const char       body[]    = "{\"stream\":true}";
  struct StreamCtx stream    = {body, sizeof(body) - 1, 0, 0};
  const char      *headers[] = {"Content-Type: application/json", NULL};

  xHttpRequestConf conf = {0};
  conf.url              = "http://127.0.0.1:8080/events";
  conf.method           = xHttpMethod_POST;
  conf.content_length   = stream.remaining;
  conf.headers          = headers;
  conf.timeout_ms       = 5000;
  conf.on_read          = on_read;

  if (client && xHttpClientDoSse(client, &conf, on_event, on_done, &stream) == xErrno_Ok)
    xEventLoopRun(loop, X_RUN_DEFAULT);

  xHttpClientDestroy(client);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  return stream.success ? 0 : 1;
}
```
