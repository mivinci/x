# client.h — Asynchronous HTTP Client

`xHttpClient` runs ordinary requests and [SSE subscriptions](sse.md) on the current
[event loop](../base/event.md). Each client owns its connections. Reuse the handle
across requests to share handshakes and multiplex HTTP/2 and HTTP/3 streams.

## Lifecycle

1. Enter the loop with `xEventLoopEnter(loop)`. Call `xHttpClientCreate(&options)`
   with an `xHttpClientConf` or pass `NULL` for defaults. Creation returns `NULL`
   if the loop is missing, the user agent is invalid or allocation fails.
   The client copies configuration strings, including TLS paths and the key password.
2. Submit work on that loop. An `xErrno_Ok` return queues the request. Submission
   copies the URL, header strings and callbacks before returning. Keep the callback
   argument and any borrowed body alive through completion.
3. Drive the loop with `xEventLoopRun`. All callbacks run on the owning loop.
   A blocking callback delays other transfers and timers.
4. Call `xHttpClientDestroy(client)` on the same loop before leaving it. Pending
   HTTP and SSE requests complete with `xHttpClientError_Aborted`. Destruction can
   invoke callbacks synchronously. From a callback, it takes effect as the current
   dispatch unwinds.

`xHttpClientCreate(NULL)` follows up to ten redirects on ordinary requests.
Passing a zero-initialized `xHttpClientConf` disables redirects. Set
`follow_location` explicitly when adding options to a client that should follow them.

## Request submission

Zero-initialize `xHttpRequestConf` and set `url` to an absolute HTTP or HTTPS URL.
Use brackets around IPv6 literals. The client rejects origin URLs containing user
information and removes fragments from the request target.

| Function returning `xErrno` | Method and body |
| --- | --- |
| `xHttpClientGet(client, &conf, arg)` | Force GET on a copy of the configuration. |
| `xHttpClientPost(client, &conf, arg)` | Force POST. A missing `on_read` sends an empty POST. |
| `xHttpClientDo(client, &conf, arg)` | Use `conf.method` and the optional `on_read` source. |
| `xHttpClientDoBytes(client, &conf, data, len, arg)` | Use `conf.method` and borrow a replayable byte buffer. |

`xHttpMethod_GET` is the default. The other methods are `POST`, `PUT`, `DELETE`,
`PATCH`, `HEAD`, `OPTIONS` and `TRACE` with the same `xHttpMethod_` prefix.

For `xHttpClientDoBytes`, set `on_read` to `NULL` and `content_length` to zero or
`len`. Keep the bytes valid and immutable until `on_done`, or through completion
or client destruction if you omit it. Use `NULL, 0` for an empty body. Conflicting
sources or lengths return `xErrno_InvalidArg`. Upload lengths must fit in `INT64_MAX`.

### Headers

`headers` is a NULL-terminated array of `"Name: value"` strings. Supply up to
1,024 lines totaling at most 64 KiB including their NUL terminators. The client
builds the authority and framing from the URL and body source. A supplied
`Content-Length` must match a known length. Only an unknown-length reader can
specify `Transfer-Encoding: chunked`.

`Accept` defaults to `*/*`. Set `xHttpClientConf.user_agent` for an optional
default `User-Agent`. Request fields override these defaults and an empty value
such as `"User-Agent:"` suppresses the field. Use `"X-Tag;"` to send an
explicit zero-length value. A custom `Host` changes the HTTP
authority. The URL still determines routing and TLS verification.

### Submission errors

A synchronous error invokes no callbacks. The caller can release the argument
and body immediately. Common results include `xErrno_InvalidContext` on another
loop, `xErrno_InvalidState` during shutdown, `xErrno_Busy` at the request limit,
`xErrno_InvalidArg` for malformed URLs, headers or proxy settings, and
`xErrno_NotSupported` when the route has no usable protocol. After acceptance,
inspect the [transfer result](#transfer-results) in the completion callback.

## Callbacks

All four callbacks are optional for ordinary requests and receive the original `arg`.
Upload and response callbacks can interleave. A response can start before upload EOF.

| Callback | Type | When it runs and what to return |
| --- | --- | --- |
| `on_read(buf, capacity, arg)` | `xHttpReadFunc` | Fill the borrowed buffer when the connection can send. Return the byte count, zero for EOF, `X_HTTP_READ_PAUSE` to wait or `X_HTTP_READ_ABORT` on failure. |
| `on_response(ctx, arg)` | `xHttpInitFunc` | Once just before the first response body chunk, even if `on_data` is NULL. A nonzero return rejects delivery with `xHttpClientError_Write`. |
| `on_data(data, len, arg)` | `xHttpDataFunc` | Return zero to accept a chunk, positive to pause or negative to fail with `xHttpClientError_Write`. A NULL callback discards the body. |
| `on_done(ctx, arg)` | `xHttpDoneFunc` | Once after the client releases the request slot and stops its timers. You can release the argument or reuse it for another request here. |

If the transfer ends before any body bytes arrive, `on_response` runs immediately
before `on_done`, even for an error or cancellation. Its return value is ignored
at that point. Followed redirects and informational responses stay internal.

For a reader, a positive `content_length` specifies the exact byte count. The
client can stop pulling as soon as it has that many bytes. Early EOF, an oversized
return or `X_HTTP_READ_ABORT` produces `xHttpClientError_Read`. Zero length with
a reader selects chunked encoding on H1 and DATA frames on H2 or H3. A 303 or
4xx/5xx response stops further upload reads.

### Flow control and cancellation

Give each active request a unique `arg`. Call the following functions on the
owning loop. From `on_read`, `on_response`, `on_data` or an SSE event callback,
schedule the call for later. Calling directly there returns `xErrno_InvalidState`.

| Function | Effect |
| --- | --- |
| `xHttpClientResumeUpload(client, arg)` | Resume a paused reader when bytes or EOF are ready. The next read gets a fresh buffer. A resume after the server stopped the upload succeeds while the response is still arriving. |
| `xHttpClientResume(client, arg)` | Synchronously offer the saved chunk again, then any other buffered chunks in order. Another positive return keeps the current chunk paused. |
| `xHttpClientCancel(client, arg)` | Cancel one queued or active ordinary request with `xHttpClientError_Aborted`. An active SSE subscription returns `xErrno_InvalidArg`. |

A finished or missing request returns `xErrno_Unknown`, as does resuming a
direction already running. Either direction may pause independently. The client
normally retains up to 64 KiB of paused response data per request. On H2, up
to two active streams per connection can grow to 512 KiB each after consuming
about 32 KiB. Each stream keeps its own credit when another pauses. Successful completion
waits for acceptance of the final chunk. Resuming or cancelling may invoke
`on_done` before returning. Retire scheduled resume work in `on_done`.

## Transfer results

The compatibility field `xHttpCtx.curl_code` and the first argument to
`xSseDoneFunc` are integers with stable `xHttpClientError` values. Compare
them with the named constants. Use `ctx->curl_error` for diagnostics.

| `xHttpClientError_` suffix | Value | Meaning |
| --- | ---: | --- |
| `Ok` | 0 | Transfer completed. Inspect `status_code` for the HTTP result. |
| `Unsupported` | 1 | Incompatible negotiated protocol or route on a redirect or retry. |
| `Url` | 3 | Invalid redirect target. |
| `Proxy` | 5 | Proxy lookup or tunnel negotiation failed. |
| `Dns` | 6 | Origin name lookup failed. |
| `Connect` | 7 | TCP connection failed. |
| `Protocol` | 8 | Invalid HTTP response or framing. |
| `H2` | 16 | HTTP/2 error. |
| `Truncated` | 18 | Response ended prematurely. |
| `Status` | 22 | An SSE endpoint returned 4xx or 5xx. |
| `Write` | 23 | Response delivery failed or an event handler stopped the stream. |
| `Read` | 26 | Upload source failed. |
| `NoMemory` | 27 | Resource allocation failed. |
| `Timeout` | 28 | Total, connection or read timeout. |
| `Tls` | 35 | TCP TLS setup, handshake or verification failed. |
| `Aborted` | 42 | Request cancelled or client destroyed. |
| `Redirect` | 47 | Redirect limit exceeded. |
| `Empty` | 52 | Connection closed without a final response. |
| `Send` | 55 | Request transmission failed. |
| `Receive` | 56 | Receive failure or stream refusal that cannot be retried. |
| `Certificate` | 60 | QUIC TLS verification failed. |
| `Replay` | 65 | Redirect requires replaying a single-pass upload. |
| `H3` | 95 | HTTP/3 error. |
| `Quic` | 96 | QUIC transport error. |

### xHttpCtx

On ordinary requests, 4xx and 5xx responses deliver their bodies and can finish
with `xHttpClientError_Ok`. Check `curl_code` again in `on_done` even after a
successful `on_response`. A later failure sets `status_code` to zero at completion.

`url` is the effective URL. `http_version` reports `xHttpVersion_H1`,
`xHttpVersion_H2` or `xHttpVersion_H3`, or `xHttpVersion_Default` when unknown.
`headers` contains the final status line and fields as NUL-terminated text,
excluding trailers. The client allows 64 KiB for this representation including
its terminator. `headers_len` excludes the terminator. On failure before
complete headers, the string is empty.
`method` and `internal_` are NULL on the client. Copy any context fields or body
bytes you need after a callback returns.

When a peer interrupts an HTTP/2 response with RST_STREAM, `on_done` reports
`ctx->h2_reset` and the peer's numeric `ctx->h2_reset_code`, including zero.

Read `ctx->trailers` in `on_done` when `ctx->curl_code == xHttpClientError_Ok`.
The final response's [HTTP/2 trailers](server.md#response-trailers) are
`name: value\r\n` lines in wire order, including duplicates, with no status
line or final blank line. To retain them, copy `ctx->trailers_len` bytes
before the callback returns. The length excludes the terminating NUL.
During `on_response`, on failure or when trailers are absent, the pointer
is NULL and the length is zero.

## Connection pool and deadlines

When upgrading from the libcurl client, rebuild the library and every caller
that passes an `xHttpClientConf`. The five fields from `max_requests` through
`idle_timeout_ms` extend the structure. Zero-initialize it before setting
individual fields. Zero selects the listed default. All times are in milliseconds.

| Field | Default | Scope |
| --- | ---: | --- |
| `max_requests` | 1024 | Queued and active requests, including SSE. Redirects and retries keep the same slot. |
| `max_connections` | 64 | All connections, including idle connections and outstanding handshakes. |
| `max_connections_per_origin` | 8 | Connections for one scheme, host, effective port and proxy route. |
| `max_concurrent_streams` | 64 | Per H2 or H3 session, capped at 64 and subject to peer credit. H1 handles one request at a time. |
| `idle_timeout_ms` | 30000 | Idle connection retention. The pool can evict the oldest idle connection earlier to free capacity. Also configures QUIC transport idle time. |
| `timeout_ms` | Disabled | Total ordinary request deadline from submission through queueing, connection setup, redirects, retries, pauses and body delivery. |
| `connect_timeout_ms` | 300000 | Each new connection, including DNS, proxy negotiation and TLS. Requests sharing a handshake share its timer. |
| `read_timeout_ms` | Disabled | Ordinary response inactivity. Starts with the first body bytes and resets when another body chunk arrives. |

The pool looks for a compatible connection on the same route, including proxy
credentials. It prefers the highest permitted protocol with capacity, then the
least busy connection of that version. Requests that can negotiate H2 or H3
can share a pending handshake with matching protocol choices. If a session
fills up, the pool can open another connection within the limits. Otherwise
requests wait in per-route queues. Each pass scans requests in arrival order
and gives each route a chance to dispatch before starting another pass.

A positive `xHttpRequestConf.timeout_ms` overrides the ordinary total deadline.
The earliest applicable timer wins. Use a total deadline to bound the wait for
headers and the first body byte. Pauses keep timers running, and replaying a
saved chunk does not reset the read timer. [SSE uses separate timeout rules](sse.md#timeouts).

## Redirects and retries

With `follow_location` enabled, the client follows 301, 302, 303, 307 and 308
with a nonempty `Location`. A nonpositive `max_redirects` selects ten hops.
Relative paths, network paths and query-only references resolve against the
current URL. Each hop checks the proxy route and protocol preference again.

- Every followed redirect preserves the method. A 303 discards the body and its
  associated headers for subsequent hops. A POST therefore continues as an empty POST.
- The other four statuses retain the body. `xHttpClientDoBytes` rewinds the
  buffer. A reader is single-pass even with a known length, before its first
  read or while paused. Only a reader that already returned EOF without
  producing bytes can replay an empty body. Otherwise `xHttpClientError_Replay`
  ends the transfer before the next request.
- Once the scheme, host or port changes, the client drops `Authorization`,
  `Cookie`, `Cookie2` and explicit `Host` for the rest of the chain. Other
  application headers can travel to the new origin.

The client can retry once when the peer identifies a stream as unprocessed
through H2 `REFUSED_STREAM`, H3 `H3_REQUEST_REJECTED` or a GOAWAY cutoff.
This requires a replayable body and a method other than POST or PATCH, before
response delivery begins. Before assigning another request to an idle H1
connection, the pool checks for EOF and unexpected bytes. If either has
arrived, the queued request can use another connection before its first write.

## Proxy routing

The client selects the proxy for each target. `proxy = ""` forces a direct
connection. `proxy = NULL` uses the first nonempty environment variable in order.

| Target | Environment lookup |
| --- | --- |
| HTTP | `http_proxy`, `all_proxy`, `ALL_PROXY`. Uppercase `HTTP_PROXY` is ignored. |
| HTTPS | `https_proxy`, `HTTPS_PROXY`, `all_proxy`, `ALL_PROXY`. |

`no_proxy = NULL` reads `no_proxy` then `NO_PROXY`, even with an explicit proxy.
Set `no_proxy = ""` to disable bypasses. The comma-separated list accepts `*`,
case-insensitive names matching the domain and its subdomains, IPv4 or IPv6
literals, and CIDR ranges. IP rules compare literal targets before DNS. A port
limits a match to that port. For example, `.example.org,127.0.0.0/8,[::1]:8080`
bypasses the domain, IPv4 loopback and IPv6 loopback on port 8080.

| Proxy URL | Request path |
| --- | --- |
| `http://host:port` or `host:port` | Forward HTTP using H1 and an absolute URI. For HTTPS, open an HTTP CONNECT tunnel and verify TLS against the origin inside it. |
| `socks5://host:port` | Resolve the target locally and ask SOCKS5 to connect to its IP. |
| `socks5h://host:port` | Send the target hostname to SOCKS5 for resolution. Literal IPs use address form. |

The default proxy port is 1080. Bracket an IPv6 address when specifying a port.
CONNECT requires a final 2xx response and accepts up to 32 KiB of response
headers. Unsupported schemes, including `https://` for the proxy itself, fail
routing. A failed proxy connection or negotiation ends the attempt without
a direct retry.

Proxy URLs can include percent-encoded `user:password@` credentials. HTTP proxies
receive Basic authentication on the forwarded request or CONNECT. SOCKS5 can
select username/password authentication when both values contain 1–255 decoded
bytes each. Proxy negotiation precedes origin TLS. The client keeps these
credentials out of tunneled origin requests. A supplied `Proxy-Authorization`
header applies only to forwarding when the proxy URL supplies no credentials
and all hops have stayed on the same origin.

## HTTP Version Configuration

A nondefault `xHttpRequestConf.http_version` overrides
`xHttpClientConf.http_version` for ordinary requests and SSE.

| Preference | HTTP | HTTPS |
| --- | --- | --- |
| `xHttpVersion_Default` | Inherit the client setting, then H1. | Inherit the client setting, then negotiate H2 or H1 by ALPN. |
| `xHttpVersion_H1` | H1 | H1 |
| `xHttpVersion_H2` | Reuse H2 or offer h2c Upgrade on H1, allowing H1. | Negotiate H2 or H1. |
| `xHttpVersion_H2TLS` | H1 | Negotiate H2 or H1. |
| `xHttpVersion_H2C` | Send the H2 preface directly (prior knowledge). | Require ALPN `h2`. |
| `xHttpVersion_H3` | H1 | Prefer H3 on direct routes, allowing H2 or H1 over TCP. |
| `xHttpVersion_H3Only` | Reject the URL. | Require direct H3 on every hop. |

An HTTP forward proxy uses H1 and rejects `H2C` for cleartext targets.
`Connection: close` also suppresses h2c Upgrade. HTTPS over TCP needs an enabled
TLS backend. `xHttpClientSupportsHttp3()` reports build capability. Enable
`X_HTTP3` and `X_QUIC` with nghttp3 1.12 or newer and a TCP TLS backend to build the
[HTTP/3 client and server](server.md#http3).

`H3` can reuse an eligible TCP connection. On a new direct HTTPS connection
with H3 available, QUIC starts first. TCP can start after a short delay or an
early QUIC failure. Concurrent attempts each consume a connection slot. With
one slot, the client switches transports serially. Only the selected connection
sends the request. A certificate verification failure ends negotiation. Proxied
routes and builds without H3 use TCP for this preference.

`H3Only` rejects an initial HTTP URL with `xErrno_InvalidArg` and an unavailable
H3 build or selected proxy with `xErrno_NotSupported` before any upload read.
A redirect to an incompatible route fails asynchronously with
`xHttpClientError_Unsupported`.

## TLS Configuration

`xHttpClientConf.tls` points to an `xTlsConf`. The defaults verify the origin
against system trust. Set `ca` to a custom CA file, or supply `cert` and `key`
together for mutual TLS and `key_password` for an encrypted key. A nonzero
`skip_verify` disables peer and host verification. HTTP version selection
controls ALPN and overrides `tls.alpn`. See the [TLS guide](tls.md).

```c
#include <x/http/client.h>

xHttpClient create_https_client(void) {
  xTlsConf        tls     = {.ca = "ca.pem"};
  xHttpClientConf options = {.tls = &tls, .follow_location = 1};
  return xHttpClientCreate(&options);
}
```

## Usage Examples

### Body collection pattern

Start the [hello server](server.md#minimal-server-with-graceful-shutdown) on port 8080.
This GET collects up to 1 MiB. Returning a negative value from `on_data` ends
the transfer if the response exceeds the application's limit.

```c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <x/base/event.h>
#include <x/http/client.h>

struct Resp {
  long   status;
  char  *buf;
  size_t len;
};

static int on_data(const char *data, size_t len, void *arg) {
  struct Resp *r = arg;
  if (len > 1024 * 1024 - r->len) return -1;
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
  r->status      = ctx->status_code;
  if (ctx->curl_code != xHttpClientError_Ok)
    printf("Error: %s\n", ctx->curl_error ? ctx->curl_error : "?");
  else
    printf("HTTP %ld, %zu bytes\n", r->status, r->len);
  xEventLoopStop(xEventLoopCurrent());
}

int main(void) {
  xEventLoop loop = xEventLoopCreate();
  if (!loop) return 1;
  xEventLoopEnter(loop);

  xHttpClientConf options = {.proxy = "", .timeout_ms = 5000};
  xHttpClient     client  = xHttpClientCreate(&options);

  xHttpRequestConf conf = {0};
  conf.url              = "http://127.0.0.1:8080/hello";
  conf.on_data          = on_data;
  conf.on_done          = on_done;

  struct Resp r = {0};
  if (client && xHttpClientGet(client, &conf, &r) == xErrno_Ok) xEventLoopRun(loop, X_RUN_DEFAULT);

  xHttpClientDestroy(client);
  free(r.buf);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  return r.status == 200 ? 0 : 1;
}
```

### POST with a static body

This sends JSON to the [echo server](server.md#echo-server-with-streaming-upload) on port 9090.

```c
#include <stdio.h>

#include <x/base/event.h>
#include <x/http/client.h>

static void on_done(xHttpCtx *ctx, void *arg) {
  long *status = arg;
  *status      = ctx->status_code;
  if (ctx->curl_code == xHttpClientError_Ok)
    printf("POST → HTTP %ld\n", ctx->status_code);
  else
    fprintf(stderr, "Transfer failed (%d)\n", ctx->curl_code);
  xEventLoopStop(xEventLoopCurrent());
}

int main(void) {
  xEventLoop loop = xEventLoopCreate();
  if (!loop) return 1;
  xEventLoopEnter(loop);

  xHttpClientConf options = {.proxy = "", .timeout_ms = 5000};
  xHttpClient     client  = xHttpClientCreate(&options);

  const char body[] = "{\"key\": \"value\"}";
  long       status = 0;

  const char *headers[] = {
    "Content-Type: application/json",
    NULL,
  };

  xHttpRequestConf conf = {0};
  conf.url              = "http://127.0.0.1:9090/echo";
  conf.method           = xHttpMethod_POST;
  conf.headers          = headers;
  conf.on_done          = on_done;

  if (client && xHttpClientDoBytes(client, &conf, body, sizeof(body) - 1, &status) == xErrno_Ok)
    xEventLoopRun(loop, X_RUN_DEFAULT);
  xHttpClientDestroy(client);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  return status == 200 ? 0 : 1;
}
```

### Streaming upload

The producer owns the source bytes until `on_read` copies them. When a paused
source has data or reaches EOF, update its fields and call
`xHttpClientResumeUpload(client, source)` on the owning loop.

```c
#include <string.h>

#include <x/http/client.h>

struct Source {
  const char *data;
  size_t      remaining;
  int         finished;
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

xErrno upload(xHttpClient client, const char *url, struct Source *source, xHttpDoneFunc done) {
  xHttpRequestConf conf = {0};
  conf.url              = url;
  conf.on_read          = on_read_chunked;
  conf.on_done          = done;
  return xHttpClientPost(client, &conf, source);
}
```

### Streaming download

Check the status before writing any response bytes and again at completion for
bodyless responses. This example writes synchronously. For a slow sink, pause
and schedule a resume when the sink can accept the chunk.

```c
#include <stdio.h>

#include <x/http/client.h>

static int on_response(xHttpCtx *ctx, void *arg) {
  (void)arg;
  return ctx->status_code != 200;
}

static int on_data_to_file(const char *data, size_t len, void *arg) {
  FILE *f = arg;
  return fwrite(data, 1, len, f) == len ? 0 : -1;
}

static void close_file(xHttpCtx *ctx, void *arg) {
  if (fclose(arg) != 0 || ctx->curl_code != xHttpClientError_Ok || ctx->status_code != 200)
    fprintf(stderr, "Download failed\n");
}

xErrno download(xHttpClient client, const char *url) {
  FILE *f = fopen("out.bin", "wb");
  if (!f) return xErrno_SysError;
  xHttpRequestConf conf = {0};
  conf.url              = url;
  conf.on_response      = on_response;
  conf.on_data          = on_data_to_file;
  conf.on_done          = close_file;
  xErrno rc             = xHttpClientGet(client, &conf, f);
  if (rc != xErrno_Ok) fclose(f);
  return rc;
}
```
