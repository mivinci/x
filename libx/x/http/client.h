/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * client.h - Asynchronous HTTP and Server-Sent Events
 *
 * Each client owns a connection pool on one xEventLoop. Submit requests,
 * handle callbacks and destroy the client on that loop.
 */

#ifndef XHTTP_CLIENT_H
#define XHTTP_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>
#include <x/base/event.h>
#include <x/net/tls.h>

#if X_TRACING
#include <x/base/trace.h>
#endif

/**
 * @brief Opaque handle to an HTTP client bound to an xEventLoop.
 */
XDEF_HANDLE(xHttpClient);

/**
 * @brief Stable integer results for xHttpCtx.curl_code and xSseDoneFunc.
 *
 * Submission returns xErrno. Only accepted requests deliver a transfer
 * result. Ordinary HTTP responses, including 4xx and 5xx, can complete
 * with xHttpClientError_Ok. Check the HTTP status separately.
 */
XDEF_ENUM(xHttpClientError){
  /** Transfer complete. */
  xHttpClientError_Ok = 0,
  /** Incompatible protocol or route. */
  xHttpClientError_Unsupported = 1,
  /** Invalid redirect target. */
  xHttpClientError_Url = 3,
  /** Proxy lookup or negotiation failed. */
  xHttpClientError_Proxy = 5,
  /** Origin lookup failed. */
  xHttpClientError_Dns = 6,
  /** TCP connection failed. */
  xHttpClientError_Connect = 7,
  /** Invalid HTTP response. */
  xHttpClientError_Protocol = 8,
  /** HTTP/2 error. */
  xHttpClientError_H2 = 16,
  /** Incomplete response. */
  xHttpClientError_Truncated = 18,
  /** SSE endpoint returned 4xx or 5xx. */
  xHttpClientError_Status = 22,
  /** Response or event callback stopped delivery. */
  xHttpClientError_Write = 23,
  /** Upload source failed or ended early. */
  xHttpClientError_Read = 26,
  /** Resource allocation failed. */
  xHttpClientError_NoMemory = 27,
  /** Request, connection or read timer expired. */
  xHttpClientError_Timeout = 28,
  /** TLS setup, handshake or verification failed. */
  xHttpClientError_Tls = 35,
  /** Request cancelled or client destroyed. */
  xHttpClientError_Aborted = 42,
  /** Redirect limit reached. */
  xHttpClientError_Redirect = 47,
  /** Connection closed without a final response. */
  xHttpClientError_Empty = 52,
  /** Request transmission failed. */
  xHttpClientError_Send = 55,
  /** Receive failure or stream refusal that cannot be retried. */
  xHttpClientError_Receive = 56,
  /** Peer verification failed during QUIC setup. */
  xHttpClientError_Certificate = 60,
  /** Redirect requires replaying a single-pass upload. */
  xHttpClientError_Replay = 65,
  /** HTTP/3 error. */
  xHttpClientError_H3 = 95,
  /** QUIC transport error. */
  xHttpClientError_Quic = 96,
};

/**
 * @brief HTTP version preference for requests.
 *
 * A request inherits the client preference when set to Default. The
 * client default uses H1 for HTTP and offers h2 and http/1.1 over TLS.
 * H3 requires direct HTTPS. A forward HTTP proxy uses H1 for HTTP.
 * H3Only rejects an initial HTTP URL with xErrno_InvalidArg and an
 * unavailable H3 build or proxy route with xErrno_NotSupported.
 */
XDEF_ENUM(xHttpVersion){
  xHttpVersion_Default = 0, /**< Inherit the client preference. */
  xHttpVersion_H1      = 1, /**< Require HTTP/1.1. */
  xHttpVersion_H2      = 2, /**< Offer h2c Upgrade or TLS ALPN, allowing H1. */
  xHttpVersion_H2TLS   = 3, /**< H1 for HTTP, negotiate H2 or H1 for HTTPS. */
  xHttpVersion_H2C     = 4, /**< Require H2 via prior knowledge or TLS ALPN h2. */
  xHttpVersion_H3      = 5, /**< Prefer H3 on direct HTTPS, allow TCP fallback. */
  xHttpVersion_H3Only  = 6, /**< Require direct HTTPS and H3 on every hop. */
};

/** Return nonzero if the library was built with HTTP/3 support. */
XCAPI(int) xHttpClientSupportsHttp3(void);

/**
 * @brief Per-request context shared between the client and the user callbacks.
 *
 * The client lends the context and its strings to on_response and on_done
 * for the duration of each call. Copy any fields you need to retain.
 * Check curl_code in on_done even if response delivery already started.
 *
 * Only a successful client on_done (curl_code == 0) can borrow H2 trailers.
 * Each field is a "name: value\r\n" line in wire order, including duplicates,
 * without a status line or final blank line. Otherwise trailers is NULL and
 * trailers_len is zero, including during on_response.
 */
XDEF_STRUCT(xHttpCtx) {
  const char *method;        /**< Server request method, NULL on the client. */
  const char *url;           /**< Effective client URL after redirects or
                                  the request target on the server. */
  long         status_code;  /**< HTTP status, zero on client transfer failure. */
  int          curl_code;    /**< Stable xHttpClientError value (client only). */
  const char  *curl_error;   /**< Client diagnostic or NULL on success. */
  const char  *headers;      /**< Header text, including the status line on the client. */
  size_t       headers_len;  /**< Byte count excluding the terminating NUL. */
  void        *internal_;    /**< Server state, NULL on the client. */
  xHttpVersion http_version; /**< Actual H1, H2 or H3, Default if unknown. */
  const char  *trailers;     /**< NUL-terminated H2 trailer lines or NULL if absent. */
  size_t       trailers_len; /**< Byte count excluding the terminating NUL. */
  uint32_t     h2_reset_code; /**< Peer RST_STREAM error code when h2_reset is set. */
  int          h2_reset;      /**< A peer reset interrupted this HTTP/2 response. */
};

/**
 * @brief Called once before the first body chunk, even if on_data is NULL.
 *
 * If no body arrived, including on failure or cancellation, the client
 * calls on_response at completion just before on_done.
 *
 * @param ctx  Response context or the transfer error at completion.
 * @param arg  User-provided argument.
 * @return     Zero to continue, nonzero to abort with xHttpClientError_Write.
 *             The client ignores the return value at completion.
 */
typedef int (*xHttpInitFunc)(xHttpCtx *ctx, void *arg);

/**
 * @brief Called once after the client releases the request slot and timers.
 *
 * A completion callback may submit a new request using the same argument.
 *
 * @param ctx  Request context (valid only during the callback).
 * @param arg  User-provided argument.
 */
typedef void (*xHttpDoneFunc)(xHttpCtx *ctx, void *arg);

/**
 * @brief Callback invoked for each chunk of response body data.
 *
 * Called only when @ref xHttpRequestConf.on_data is set (streaming mode).
 * The @p data pointer is valid only during the callback — copy if needed.
 *
 * @param data  Body chunk (not NUL-terminated).
 * @param len   Length of @p data in bytes.
 * @param arg   User-provided argument.
 * @return      Zero to accept, negative to fail with xHttpClientError_Write,
 *              positive to pause. xHttpClientResume() presents the same
 *              chunk again. Even the final chunk must be accepted before
 *              successful completion.
 */
typedef int (*xHttpDataFunc)(const char *data, size_t len, void *arg);

/** Return from on_read while waiting for the next upload chunk. */
#define X_HTTP_READ_PAUSE SIZE_MAX
/** Return from on_read when the upload source fails. */
#define X_HTTP_READ_ABORT (SIZE_MAX - 1)

/**
 * @brief Supply request body bytes when the connection can send them.
 *
 * Early EOF on a known-length upload, X_HTTP_READ_ABORT or an oversized
 * byte count fails the request with xHttpClientError_Read.
 * A reader is single-pass, even when content_length is known. A redirect
 * requiring replay fails with xHttpClientError_Replay before the next request
 * unless the reader has already reported EOF without producing any bytes.
 *
 * @param buf      Destination buffer valid only during this call.
 * @param bufsize  Maximum bytes to write.
 * @param arg      User-provided argument.
 * @return         Bytes written, 0 for EOF, X_HTTP_READ_PAUSE to retry
 *                 after xHttpClientResumeUpload(), or X_HTTP_READ_ABORT.
 */
typedef size_t (*xHttpReadFunc)(char *buf, size_t bufsize, void *arg);

/**
 * @brief HTTP method constants.
 */
XDEF_ENUM(xHttpMethod){
  xHttpMethod_GET = 0,   xHttpMethod_POST = 1, xHttpMethod_PUT = 2,     xHttpMethod_DELETE = 3,
  xHttpMethod_PATCH = 4, xHttpMethod_HEAD = 5, xHttpMethod_OPTIONS = 6, xHttpMethod_TRACE = 7,
};

#if X_TRACING
/**
 * @brief Optional tracing state copied on ordinary request submission.
 *
 * The NUL-terminated traceparent and up to 512 bytes of tracestate replace
 * all supplied values. An empty traceparent suppresses both. A change of
 * origin suppresses both for the rest of the chain.
 *
 * On the owning loop, on_attempt_end receives the last complete response
 * status (zero if absent), the transfer error and the original request
 * argument. For a redirect or refused stream it may update context and
 * traceparent in the borrowed next attempt after detaching the old stream.
 * On terminal completion next is NULL and on_done follows. The client
 * retains each native context through its attempt. A NULL hook keeps one
 * native request lifetime across attempts.
 */
XDEF_STRUCT(xHttpClientTrace) {
  xTraceContext context;
  char          traceparent[56];
  const char   *tracestate;
  size_t        tracestate_len;
  void (*on_attempt_end)(xHttpClientTrace *next, long status, xHttpClientError error, void *arg);
};
#endif

/**
 * @brief Configuration for a custom HTTP request.
 *
 * Zero-initialize and set url for a GET with the client's timeouts
 * and protocol preference. Submission copies the URL and header strings.
 * Supply at most 1024 header lines totaling at most 64 KiB including NULs.
 * The client derives request framing from the body source.
 *
 * For xHttpClientDo(), supply request bytes via @c on_read and set
 * @c content_length to the known size (0 = unknown length). A POST with
 * no reader is empty. Use xHttpClientDoBytes() for a replayable buffer.
 * Set @c on_data to consume the response body or leave it NULL to discard it.
 */
XDEF_STRUCT(xHttpRequestConf) {
  const char  *url;            /**< Absolute HTTP or HTTPS URL without userinfo. */
  xHttpMethod  method;         /**< HTTP method (default GET). */
  size_t       content_length; /**< Upload size for on_read (0 for unknown). */
  const char **headers;        /**< NULL-terminated "Key: Value" strings. "Key:" suppresses
                                    a default and "Key;" sends an empty field. */
  long         timeout_ms;     /**< Positive values override the client total timeout
                                    for HTTP or the connection timeout for SSE. */
  xHttpVersion http_version;   /**< Protocol preference (0 inherits the client setting). */

  /* ── Streaming callbacks (all optional, NULL = not used) ── */

  xHttpInitFunc on_response; /**< Once before the first body chunk or at completion. */
  xHttpDataFunc on_data;     /**< Consume response chunks or leave NULL to discard. */
  xHttpReadFunc on_read;     /**< Single-pass upload source. */
  xHttpDoneFunc on_done;     /**< Final transfer result. */
#if X_TRACING
  const xHttpClientTrace *trace; /**< Optional per-request propagation state. Ignored for SSE. */
#endif
};

/**
 * @brief Backward-compatible alias for xTlsConf (defined in xnet/tls.h).
 */
typedef xTlsConf xHttpTlsClientConf;

/**
 * @brief Configuration for creating an HTTP client.
 *
 * Pass NULL to xHttpClientCreate() to follow up to ten redirects on
 * ordinary requests. A zero-initialized configuration disables redirects.
 * The client copies the proxy, user agent, TLS file paths and key password.
 * It selects ALPN from the HTTP version preference.
 *
 * The pool reuses compatible connections for the same origin and proxy.
 * H1 serves one request at a time. H2 and H3 also respect peer stream
 * limits. Accepted requests wait for capacity, sharing compatible H2/H3
 * handshakes. Idle connections may be evicted early to make room.
 *
 * With a NULL proxy, HTTP checks http_proxy (lowercase only) and HTTPS
 * checks https_proxy then HTTPS_PROXY. Both fall back to all_proxy then
 * ALL_PROXY. An HTTP proxy forwards absolute HTTP URLs and uses CONNECT
 * before origin TLS for HTTPS. socks5 resolves names locally and socks5h
 * delegates lookup to the proxy. URL credentials enable HTTP Basic or
 * SOCKS5 username/password negotiation. The default proxy port is 1080.
 */
XDEF_STRUCT(xHttpClientConf) {
  const xTlsConf *tls;          /**< NULL selects system trust and peer verification. */
  xHttpVersion    http_version; /**< Default protocol preference for HTTP and SSE. */

  /* ── Redirect policy ── */
  int  follow_location; /**< Follow 301, 302, 303, 307 and 308 on ordinary requests. */
  long max_redirects;   /**< Redirect limit when enabled (default 10 if nonpositive). */

  /* ── Timeouts ── */
  long timeout_ms;         /**< Ordinary request timeout in ms from submission, including
                            *   queueing, redirects, retries and pauses (0 disables). */
  long connect_timeout_ms; /**< Per new connection, including DNS, proxy and TLS
                            *   negotiation (default 300000 ms). */

  /* ── Read timeout ── */
  long read_timeout_ms; /**< Ordinary response idle limit in ms (0 disables).
                         *   Starts with the first body bytes and resets on
                         *   each incoming chunk. Pausing keeps the timer active. */

  /* ── Identity / proxy ── */
  const char *user_agent; /**< Optional User-Agent, overridden by a request header. */
  const char *proxy;      /**< HTTP (scheme optional), socks5 or socks5h URL.
                           *   NULL reads the environment, "" forces direct access. */
  const char *no_proxy;   /**< Comma-separated suffixes, IPs, CIDRs or * with optional
                           *   ports. NULL reads no_proxy or NO_PROXY, "" disables bypass. */

  /* Zero selects the default. Request limits include queued operations,
   * connection limits include outstanding handshakes. */
  size_t max_requests;               /**< HTTP and SSE requests (default 1024). */
  size_t max_connections;            /**< Across all routes (default 64). */
  size_t max_connections_per_origin; /**< Per origin and proxy route (default 8). */
  size_t max_concurrent_streams;     /**< Per H2/H3 session (default and maximum 64). */
  long   idle_timeout_ms;            /**< Idle connection lifetime (default 30000 ms). */
};

/* ── Lifecycle ─────────────────────────────────────────────────────────── */

/**
 * @brief Create an HTTP client bound to the current event loop.
 *
 * Enter the target loop with xEventLoopEnter() before creating the client.
 * Routing and TLS setup take place as requests use the pool.
 *
 * @param conf  Client configuration or NULL for the defaults in xHttpClientConf.
 * @return      A new client, or NULL if the loop is missing, the user agent
 *              is invalid or allocation fails.
 */
XCAPI(xHttpClient) xHttpClientCreate(const xHttpClientConf *conf);

/**
 * @brief Destroy an HTTP client and release all resources.
 *
 * Call on the owning loop before leaving it. Pending HTTP and SSE requests
 * complete with xHttpClientError_Aborted. Completion callbacks can run
 * during this call. Inside a callback, destruction waits for the current
 * dispatch to unwind.
 *
 * @param client  The client to destroy.
 */
XCAPI(void) xHttpClientDestroy(xHttpClient client);

/* ── Convenience request helpers ───────────────────────────────────────── */

/**
 * @brief Submit an asynchronous HTTP GET request.
 *
 * Forces @ref xHttpRequestConf.method to GET, then delegates to
 * xHttpClientDo().  The URL and all callbacks come from @p conf.
 *
 * @param client  The HTTP client.
 * @param conf    Request configuration (must not be NULL, conf->url required).
 * @param arg     User argument forwarded to all callbacks.
 * @return        xErrno_Ok on success, or an error code.
 */
XCAPI(xErrno) xHttpClientGet(xHttpClient client, const xHttpRequestConf *conf, void *arg);

/**
 * @brief Submit an asynchronous HTTP POST request.
 *
 * Forces @ref xHttpRequestConf.method to POST, then delegates to
 * xHttpClientDo().  Request body comes from @p conf->on_read (with
 * @p conf->content_length providing the size, 0 for unknown length).
 *
 * @param client  The HTTP client.
 * @param conf    Request configuration (must not be NULL, conf->url required).
 * @param arg     User argument forwarded to all callbacks.
 * @return        xErrno_Ok on success, or an error code.
 */
XCAPI(xErrno) xHttpClientPost(xHttpClient client, const xHttpRequestConf *conf, void *arg);

/* ── Generic request ───────────────────────────────────────────────────── */

/**
 * @brief Submit an asynchronous HTTP request on the client's event loop.
 *
 * Submission queues work on the owning loop. On success, keep @p arg
 * valid through completion. A synchronous error leaves ownership with
 * the caller and invokes no callbacks.
 *
 * Followed redirects preserve the method. A 303 drops the body. After a
 * change of scheme, host or port, the client strips Authorization, Cookie,
 * Cookie2 and explicit Host headers for the rest of the redirect chain.
 *
 * @param client  The HTTP client.
 * @param conf    Request configuration (must not be NULL, conf->url required).
 * @param arg     User argument forwarded to all callbacks.
 * @return        xErrno_Ok if queued, xErrno_Busy at max_requests,
 *                xErrno_InvalidContext on another loop, or another xErrno
 *                on rejection.
 */
XCAPI(xErrno) xHttpClientDo(xHttpClient client, const xHttpRequestConf *conf, void *arg);

/**
 * @brief Submit a request with a replayable, borrowed byte buffer.
 *
 * Keep @p data valid and immutable until on_done. If on_done is NULL,
 * retain it until the request ends or the client is destroyed. The client
 * borrows this buffer and can rewind it on redirects. Set on_read to
 * NULL and leave content_length zero or equal to @p len. For an empty
 * request body, @p data may be NULL and @p len must be zero.
 *
 * Conflicting sources or lengths return xErrno_InvalidArg synchronously.
 * The remaining request settings and callbacks follow xHttpClientDo().
 */
XCAPI(xErrno) xHttpClientDoBytes(xHttpClient client, const xHttpRequestConf *conf, const void *data,
                                 size_t len, void *arg);

/* ── Flow control ──────────────────────────────────────────────────────── */

/**
 * @brief Resume a transfer paused by an on_data return value > 0.
 *
 * Re-delivers the internally buffered chunk to the request's on_data
 * callback. Zero resumes response delivery while preserving any upload
 * pause. A positive result keeps the chunk buffered for another attempt.
 * A negative result terminates the request with a write error.
 *
 * Replay is synchronous and may complete the request before returning.
 * For both resume functions and cancellation, use a unique @p arg on
 * the owning loop. Calls from on_response, on_data, on_read or an SSE
 * event callback return xErrno_InvalidState.
 *
 * @param client  The HTTP client the request was submitted to.
 * @param arg     The request's user argument (as passed to xHttpClientDo).
 * @return        xErrno_Ok after replay, xErrno_Unknown if no paused request
 *                matches @p arg.
 */
XCAPI(xErrno) xHttpClientResume(xHttpClient client, void *arg);

/**
 * @brief Resume a paused request body without changing response delivery.
 *
 * After X_HTTP_READ_PAUSE, resume on the owning loop when data or EOF
 * is ready. This also applies to SSE. The next read gets a fresh buffer.
 * If the server already stopped the upload, a pending resume succeeds
 * while the response is still arriving.
 */
XCAPI(xErrno) xHttpClientResumeUpload(xHttpClient client, void *arg);

/**
 * @brief Cancel one queued or active ordinary request on its owning loop.
 *
 * Match by the original @p arg. Completion with xHttpClientError_Aborted
 * may run before this function returns. Returns xErrno_Unknown for a
 * finished request and xErrno_InvalidArg for an active SSE subscription.
 */
XCAPI(xErrno) xHttpClientCancel(xHttpClient client, void *arg);

/* ── SSE (Server-Sent Events) ──────────────────────────────────────────── */

/**
 * @brief SSE event delivered to the callback.
 *
 * All strings are NUL-terminated and valid only during the callback.
 * The caller must copy if needed.
 */
XDEF_STRUCT(xSseEvent) {
  const char *event; /**< Event type, "message" if omitted. */
  const char *data;  /**< Data lines joined with a newline. */
  const char *id;    /**< Last nonempty event ID, initially NULL. */
  int         retry; /**< Last retry delay in ms, initially -1. */
};

/**
 * @brief Callback invoked for each SSE event.
 *
 * @param ev   The SSE event (valid only during the callback).
 * @param arg  User-provided argument.
 * @return     Zero to continue, nonzero to end this stream with
 *             xHttpClientError_Write. The caller controls reconnection.
 */
typedef int (*xSseEventFunc)(const xSseEvent *ev, void *arg);

/**
 * @brief Callback invoked when the SSE stream ends.
 *
 * @param curl_code  Stable xHttpClientError value (zero for a clean end).
 * @param arg        User-provided argument.
 */
typedef void (*xSseDoneFunc)(int curl_code, void *arg);

/**
 * @brief Subscribe to an SSE endpoint.
 *
 * Equivalent to xHttpClientDoSse() with a zero-initialized GET configuration
 * and the supplied URL. A blank line dispatches an event with a data field.
 *
 * @param client    The HTTP client.
 * @param url       SSE endpoint URL.
 * @param on_event  Callback for each event (must not be NULL).
 * @param on_done   Callback when stream ends (may be NULL).
 * @param arg       User argument forwarded to callbacks.
 * @return          xErrno_Ok if queued. Rejection invokes no callbacks.
 */
XCAPI(xErrno) xHttpClientGetSse(xHttpClient client, const char *url, xSseEventFunc on_event,
                                xSseDoneFunc on_done, void *arg);

/**
 * @brief Submit a fully-configured SSE request.
 *
 * Uses the same pool, proxy, version preference and on_read upload contract
 * as ordinary requests. The SSE callbacks replace config->on_response,
 * config->on_data and config->on_done. Accept defaults to text/event-stream
 * and Cache-Control to no-cache. SSE skips redirects and rejects 4xx/5xx
 * with xHttpClientError_Status before parsing the body.
 *
 * A positive config->timeout_ms overrides the connection timeout. SSE has
 * no total deadline. A 30000 ms idle timer starts on stream assignment
 * and resets on each response body chunk, including comments.
 *
 * @param client    The HTTP client.
 * @param config    Request configuration (must not be NULL, config->url
 *                  must not be NULL).
 * @param on_event  Callback for each event (must not be NULL).
 * @param on_done   Callback when stream ends (may be NULL).
 * @param arg       User argument forwarded to callbacks.
 * @return          xErrno_Ok if queued. Rejection invokes no callbacks.
 */
XCAPI(xErrno) xHttpClientDoSse(xHttpClient client, const xHttpRequestConf *config,
                               xSseEventFunc on_event, xSseDoneFunc on_done, void *arg);

#endif /* XHTTP_CLIENT_H */
