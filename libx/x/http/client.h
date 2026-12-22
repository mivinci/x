/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * client.h - Asynchronous HTTP client powered by libcurl + xEventLoop
 *
 * Integrates libcurl's multi-socket API with xEventLoop to provide
 * a single-threaded, non-blocking HTTP client. All callbacks are
 * dispatched on the event loop thread.
 */

#ifndef XHTTP_CLIENT_H
#define XHTTP_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>
#include <x/base/event.h>
#include <x/net/tls.h>

/**
 * @brief Opaque handle to an HTTP client bound to an xEventLoop.
 */
XDEF_HANDLE(xHttpClient);

/**
 * @brief HTTP version preference for requests.
 *
 * Controls which HTTP protocol version libcurl will use.
 * Zero-initialized structs default to xHttpVersion_Default.
 */
XDEF_ENUM(xHttpVersion){
  xHttpVersion_Default = 0, /**< Inherit the client or libcurl default        */
  xHttpVersion_H1      = 1, /**< Force HTTP/1.1                              */
  xHttpVersion_H2      = 2, /**< Request HTTP/2 with fallback to HTTP/1.1     */
  xHttpVersion_H2TLS   = 3, /**< Try HTTP/2 over TLS, use HTTP/1.1 for HTTP  */
  xHttpVersion_H2C     = 4, /**< HTTP/2 cleartext (Prior Knowledge)           */
  xHttpVersion_H3      = 5, /**< Prefer HTTP/3 on HTTPS, allow fallback. */
  xHttpVersion_H3Only  = 6, /**< Require HTTPS and HTTP/3 on every hop. */
};

/** Whether the compiled headers and runtime libcurl support strict HTTP/3. */
XCAPI(int) xHttpClientSupportsHttp3(void);

/**
 * @brief Per-request context shared between the client and the user callbacks.
 *
 * Built by the library and passed to @ref xHttpInitFunc (after response headers
 * are received) and @ref xHttpDoneFunc (after the transfer completes). All
 * pointers are valid only for the duration of the callback; the caller must
 * NOT free any of the fields.
 *
 * Note: there is no @c body field — response body data is delivered via
 * @ref xHttpDataFunc, or discarded if @ref xHttpRequestConf.on_data is NULL.
 */
XDEF_STRUCT(xHttpCtx) {
  const char *method;        /**< Request method (client: NULL)                */
  const char *url;           /**< Effective URL after redirects (client side);
                                  NULL if not yet known. server: matched route */
  long         status_code;  /**< HTTP status code (e.g. 200), 0 on failure    */
  int          curl_code;    /**< CURLcode (0 = CURLE_OK on success)           */
  const char  *curl_error;   /**< Human-readable curl error, or NULL           */
  const char  *headers;      /**< Raw response headers (NUL-terminated)        */
  size_t       headers_len;  /**< Length of @p headers in bytes                */
  void        *internal_;    /**< Internal use (server-side; client: NULL)     */
  xHttpVersion http_version; /**< Actual H1, H2 or H3, Default if unknown. */
};

/**
 * @brief Client callback invoked before the first body chunk or at
 *        completion for a bodyless response.
 *
 * @param ctx  Request context with @p status_code and @p headers populated.
 * @param arg  User-provided argument.
 * @return     0 to continue, non-zero to abort. At completion the
 *             transfer has ended and the return value is ignored.
 */
typedef int (*xHttpInitFunc)(xHttpCtx *ctx, void *arg);

/**
 * @brief Callback invoked when an HTTP request completes.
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
 * @return      0 to continue the transfer;
 *              < 0 to abort the transfer;
 *              > 0 to pause. xHttpClientResume() presents the same chunk
 *              again before any later bytes. If the transfer completes
 *              while the final chunk is paused, accept its last delivery
 *              immediately before on_done.
 */
typedef int (*xHttpDataFunc)(const char *data, size_t len, void *arg);

/** Return from on_read while waiting for the next upload chunk. */
#define X_HTTP_READ_PAUSE SIZE_MAX
/** Return from on_read when the upload source fails. */
#define X_HTTP_READ_ABORT (SIZE_MAX - 1)

/**
 * @brief Callback invoked by libcurl to pull request body data for upload.
 *
 * Called only when @ref xHttpRequestConf.on_read is set.  Fill @p buf with
 * up to @p bufsize bytes and return the number of bytes written.  Return 0
 * to signal end of body (EOF). The destination is valid only for this call.
 *
 * @param buf      Destination buffer (owned by libcurl).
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

/**
 * @brief Configuration for a custom HTTP request.
 *
 * Used with xHttpClientDo() for full control over the request.
 * Zero-initialize for defaults (GET, no headers, no timeout).
 *
 * Supply request bytes via @c on_read and set @c content_length to the
 * known body size (0 = unknown length). A POST with no reader is empty.
 * Set @c on_data to consume the response body or leave it NULL to discard it.
 */
XDEF_STRUCT(xHttpRequestConf) {
  const char  *url;            /**< Request URL (must not be NULL)             */
  xHttpMethod  method;         /**< HTTP method (default: GET)                 */
  size_t       content_length; /**< Request size for on_read (0 = unknown)     */
  const char **headers;        /**< NULL-terminated array of "Key: Value"      */
  long         timeout_ms;     /**< Per-request timeout in ms (0 = no limit).
                                    For regular HTTP: total transfer timeout.
                                    For SSE: connection-phase timeout only;
                                    stalled streams are detected via
                                    low-speed-time instead.                  */
  xHttpVersion http_version;   /**< HTTP version (0 = use client default)      */

  /* ── Streaming callbacks (all optional, NULL = not used) ── */

  xHttpInitFunc on_response; /**< Called once after headers (NULL = skip)     */
  xHttpDataFunc on_data;     /**< Per body chunk callback (NULL = discard)    */
  xHttpReadFunc on_read;     /**< Request body provider (NULL = no body)      */
  xHttpDoneFunc on_done;     /**< Completion callback (NULL = fire-forget)    */
};

/**
 * @brief Backward-compatible alias for xTlsConf (defined in xnet/tls.h).
 */
typedef xTlsConf xHttpTlsClientConf;

/**
 * @brief Configuration for creating an HTTP client.
 *
 * Pass NULL to xHttpClientCreate() to follow up to ten redirects.
 * A zero-initialized configuration disables redirects. The client copies
 * all strings during creation, including the TLS configuration strings.
 */
XDEF_STRUCT(xHttpClientConf) {
  const xTlsConf *tls;          /**< TLS config, or NULL                        */
  xHttpVersion    http_version; /**< Default HTTP version (0 = curl default)    */

  /* ── Redirect policy ── */
  int  follow_location; /**< Follow redirects on regular requests when nonzero. */
  long max_redirects;   /**< Redirect limit when enabled (0 = 10). */

  /* ── Timeouts ── */
  long timeout_ms;         /**< Total transfer timeout per request in ms
                            *    (0 = no limit).  Applies to the whole
                            *    transfer including connect + headers +
                            *    body.  Equivalent to CURLOPT_TIMEOUT_MS. */
  long connect_timeout_ms; /**< Connect-phase-only timeout in ms
                            *    (0 = use default, ~300s on most
                            *    systems).  Equivalent to
                            *    CURLOPT_CONNECTTIMEOUT_MS.             */

  /* ── Read timeout ── */
  long read_timeout_ms; /**< Abort if no response body bytes arrive for
                         *    this long (idle detection, ms precision).
                         *    Implemented with an event-loop timer reset
                         *    on each body chunk — curl's
                         *    CURLOPT_LOW_SPEED_TIME is unreliable for
                         *    mid-transfer stalls on some platforms.
                         *    0 = disabled.                         */

  /* ── Identity / proxy ── */
  const char *user_agent; /**< Default User-Agent header, or NULL (libcurl
                           *    default applies).  Overridden by an
                           *    explicit User-Agent in xHttpRequestConf. */
  const char *proxy;      /**< Proxy URL (e.g. "http://host:port",
                           *    "socks5://host:port"), or NULL.         */
  const char *no_proxy;   /**< Comma-separated host patterns that bypass
                           *    @ref proxy (e.g. "localhost,127.0.0.1"),
                           *    or NULL.                                */
};

/* ── Lifecycle ─────────────────────────────────────────────────────────── */

/**
 * @brief Create an HTTP client bound to the current event loop.
 *
 * Initialises a curl multi handle and registers socket/timer callbacks with
 * xEventLoopCurrent() — the caller must have entered the target loop via
 * xEventLoopEnter() before calling this. If @p conf is not NULL, the client
 * is configured with the given TLS, redirect, timeout, and proxy settings;
 * string fields (user_agent/proxy/no_proxy) are copied internally.
 *
 * @param conf  Client configuration, or NULL to use libcurl's default
 *              protocol and follow up to 10 redirects on regular requests.
 * @return      A new client handle, or NULL on failure (no current event
 *              loop, curl_multi_init failure, or out-of-memory).
 */
XCAPI(xHttpClient) xHttpClientCreate(const xHttpClientConf *conf);

/**
 * @brief Destroy an HTTP client and release all resources.
 *
 * Call on the owning loop. Pending xHttpClientDo requests receive an
 * error via on_done. Destruction requested during a transfer callback
 * takes effect after the current dispatch returns.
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
 * All callbacks (on_response, on_data, on_read, on_done) are read from
 * @p conf.  Zero-initialized conf fields mean: no init callback, discarded
 * response body, no upload streaming, fire-and-forget (no completion).
 *
 * @param client  The HTTP client.
 * @param conf    Request configuration (must not be NULL, conf->url required).
 * @param arg     User argument forwarded to all callbacks.
 * @return        xErrno_Ok on success, xErrno_InvalidContext on a different
 *                loop, or another error code on failure.
 */
XCAPI(xErrno) xHttpClientDo(xHttpClient client, const xHttpRequestConf *conf, void *arg);

/* ── Flow control ──────────────────────────────────────────────────────── */

/**
 * @brief Resume a transfer paused by an on_data return value > 0.
 *
 * Re-delivers the internally buffered chunk to the request's on_data
 * callback. Zero resumes response delivery while preserving any upload
 * pause. A positive result keeps the chunk buffered for another attempt.
 * A negative result terminates the request with a write error.
 *
 * Use the original, unique @p arg on the client's loop outside libcurl
 * data callbacks.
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
 * Use a unique callback argument for each active request. Call on the
 * client's loop outside libcurl callbacks, after on_read returned
 * X_HTTP_READ_PAUSE. The next read gets a new destination buffer.
 */
XCAPI(xErrno) xHttpClientResumeUpload(xHttpClient client, void *arg);

/**
 * @brief Abort one xHttpClientDo request and run its completion callback.
 *
 * Identify the request by its unique callback argument. Call on the
 * client's loop outside libcurl callbacks. Returns xErrno_Unknown if
 * the request has already completed.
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
  const char *event; /**< event type, "message" if omitted     */
  const char *data;  /**< event data (may be multiline)        */
  const char *id;    /**< last event ID, or NULL               */
  int         retry; /**< retry delay in ms, or -1 if omitted  */
};

/**
 * @brief Callback invoked for each SSE event.
 *
 * @param ev   The SSE event (valid only during the callback).
 * @param arg  User-provided argument.
 * @return     0 to continue, non-zero to close the connection.
 */
typedef int (*xSseEventFunc)(const xSseEvent *ev, void *arg);

/**
 * @brief Callback invoked when the SSE stream ends.
 *
 * @param curl_code  CURLcode (0 = clean close, non-zero = error).
 * @param arg        User-provided argument.
 */
typedef void (*xSseDoneFunc)(int curl_code, void *arg);

/**
 * @brief Subscribe to an SSE endpoint.
 *
 * Sets Accept: text/event-stream and parses the stream according to
 * the W3C SSE specification.
 *
 * @param client    The HTTP client.
 * @param url       SSE endpoint URL.
 * @param on_event  Callback for each event (must not be NULL).
 * @param on_done   Callback when stream ends (may be NULL).
 * @param arg       User argument forwarded to callbacks.
 * @return          xErrno_Ok on success.
 */
XCAPI(xErrno) xHttpClientGetSse(xHttpClient client, const char *url, xSseEventFunc on_event,
                                xSseDoneFunc on_done, void *arg);

/**
 * @brief Submit a fully-configured SSE request.
 *
 * Like xHttpClientGetSse(), but uses xHttpRequestConf for full control
 * over the HTTP method, headers, and body. This is useful for LLM APIs
 * that require POST with a JSON body and custom Authorization headers.
 *
 * The Accept: text/event-stream header is added automatically.
 *
 * @param client    The HTTP client.
 * @param config    Request configuration (must not be NULL, config->url
 *                  must not be NULL).
 * @param on_event  Callback for each event (must not be NULL).
 * @param on_done   Callback when stream ends (may be NULL).
 * @param arg       User argument forwarded to callbacks.
 * @return          xErrno_Ok on success.
 */
XCAPI(xErrno) xHttpClientDoSse(xHttpClient client, const xHttpRequestConf *config,
                               xSseEventFunc on_event, xSseDoneFunc on_done, void *arg);

#endif /* XHTTP_CLIENT_H */
