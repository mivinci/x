/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * server.h - Asynchronous HTTP/1.1, HTTP/2 and HTTP/3 server
 *
 * Integrates llhttp, nghttp2 and optional nghttp3 with xEventLoop to provide a
 * single-threaded, non-blocking HTTP server. All callbacks are dispatched
 * on the event loop thread.
 */

#ifndef XHTTP_SERVER_H
#define XHTTP_SERVER_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>
#include <x/base/event.h>
#if X_TRACING
#include <x/base/trace.h>
#endif
#include <x/http/client.h> /* xHttpCtx, xHttpInitFunc, xHttpDataFunc, xHttpDoneFunc */
#include <x/net/tcp.h>
#include <x/net/tls.h>
#ifdef X_HAS_HTTP3
#include <x/quic/quic.h>
#endif

/* ── Types ─────────────────────────────────────────────────────────────── */

/**
 * @brief Opaque handle to an HTTP server bound to an xEventLoop.
 */
XDEF_HANDLE(xHttpServer);

/**
 * @brief Opaque handle to a built-in HTTP multiplexer (router).
 */
XDEF_HANDLE(xHttpMux);

/**
 * @brief Callback invoked before a request stream is destroyed or reused.
 *
 * Unlike @ref xHttpDoneFunc, this fires on *every* path that ends the
 * request's lifetime, including an abrupt close that never reaches
 * @ref xHttpDoneFunc. The @p ctx is still valid during the callback but
 * must not be used after it returns.
 *
 * @param ctx  Request context (valid only during the callback).
 * @param arg  User-provided argument (the route's @p arg, NOT the
 *             per-request user data, which may already be freed).
 */
typedef void (*xHttpCloseFunc)(xHttpCtx *ctx, void *arg);

/**
 * @brief Route information returned by the resolver.
 *
 * Returned by @ref xHttpResolveFunc after the request headers are parsed.
 * The library calls @p on_request (if non-NULL) right after resolution,
 * streams the body via @p on_data (if non-NULL), and finally invokes
 * @p on_done when the request is fully received. @p on_close (if non-NULL)
 * ends the request lifetime, including HTTP/1 keep-alive reuse.
 *
 * @p on_data and @p on_done receive per-request data when set with
 * xHttpCtxSetUser(). @p on_request and @p on_close receive the route argument.
 */
XDEF_STRUCT(xHttpRouteInfo) {
  xHttpInitFunc  on_request; /**< Called once after headers (may be NULL) */
  xHttpDataFunc  on_data;    /**< Per body chunk callback (may be NULL)    */
  xHttpDoneFunc  on_done;    /**< Called when request is complete           */
  xHttpCloseFunc on_close;   /**< Called before the stream is destroyed     */
  void          *arg;        /**< User argument forwarded to callbacks      */
};

/**
 * @brief Resolver callback: maps a request to a route.
 *
 * Called after the request headers are fully parsed. The @p ctx has
 * @p method, @p url, and @p headers populated. The resolver may also
 * set route parameters on @p ctx via @ref xHttpCtxParam (internally
 * stored on the stream).
 *
 * @param router  Opaque router context from @ref xHttpServerConf.
 * @param ctx     Request context with headers populated.
 * @return        Pointer to a @ref xHttpRouteInfo (must remain valid
 *                for the duration of the request), or NULL if no route
 *                matches (the server will send 404).
 */
typedef const xHttpRouteInfo *(*xHttpResolveFunc)(void *router, xHttpCtx *ctx);

/**
 * @brief Configuration for creating an HTTP server.
 *
 * Zero-initialize for defaults (no resolver → all requests get 404,
 * default idle timeout and header size).
 */
XDEF_STRUCT(xHttpServerConf) {
  xHttpResolveFunc resolve;         /**< Resolver callback (may be NULL)   */
  void            *router;          /**< Opaque router passed to @p resolve */
  int              idle_timeout_ms; /**< 0 = default (60000 ms)             */
  size_t           max_header_size; /**< 0 = default (8192 bytes)           */
#if X_TRACING
  /** Let the resolver or on_request supply the per-stream parent after
   * extracting propagation fields, instead of inheriting the I/O thread. */
  int manual_response_trace;
#endif
};

/**
 * @brief Configuration for registering a route with @ref xHttpMux.
 */
XDEF_STRUCT(xHttpRouteConf) {
  const char    *pattern;    /**< "METHOD /path" or "/path" (any method)   */
  xHttpInitFunc  on_request; /**< Called after headers (may be NULL)       */
  xHttpDataFunc  on_data;    /**< Per body chunk callback (may be NULL)    */
  xHttpDoneFunc  on_done;    /**< Called at request completion (may be NULL) */
  xHttpCloseFunc on_close;   /**< Called before the stream is destroyed (may be NULL) */
  void          *arg;        /**< User argument forwarded to callbacks      */
};

/* ── Lifecycle ─────────────────────────────────────────────────────────── */

/**
 * @brief Create an HTTP server bound to the current event loop.
 *
 * @param conf  Server configuration, or NULL for defaults.
 * @return      A new server handle, or NULL on failure.
 */
XCAPI(xHttpServer) xHttpServerCreate(const xHttpServerConf *conf);

/**
 * @brief Start listening for HTTP connections on the server's event loop.
 * A second HTTP listener on this server returns xErrno_InvalidState.
 */
XCAPI(xErrno) xHttpServerListen(xHttpServer server, const char *host, uint16_t port);

/**
 * @brief Serve an already bound TCP listener on the server's event loop.
 *
 * On success the server owns the listener, including pending accepts, and
 * replaces its callback. On failure the caller retains ownership.
 */
XCAPI(xErrno) xHttpServerListenOn(xHttpServer server, xTcpListener listener);

/**
 * @brief Accept a connected, unregistered TCP descriptor on the server loop.
 *
 * Transfers ownership of fd even on failure. The receiving loop creates the
 * socket, starts any configured TLS handshake and owns the connection through
 * shutdown. Call xHttpServerSetTls first for HTTPS.
 */
XCAPI(xErrno) xHttpServerAcceptFd(xHttpServer server, int fd);

/** @brief Called once on the server loop when the requested drain completes. */
typedef void (*xHttpDrainedFunc)(void *arg);

/**
 * @brief Stop accepting and let admitted requests finish writing.
 *
 * Call once on the server loop. Closes idle connections, disables HTTP/1
 * reuse and sends HTTP/2 and HTTP/3 GOAWAY. The optional callback may run before this
 * function returns. Destroying the server first cancels the callback and
 * closes active connections. Upgraded WebSockets live until destruction.
 */
XCAPI(xErrno) xHttpServerShutdown(xHttpServer server, xHttpDrainedFunc on_drained, void *arg);

/** As xHttpServerShutdown, also send Going Away to upgraded WebSockets.
 * The notification waits for their close handshakes or close deadlines.
 * During this drain the server rejects new upgrades with HTTP 503. */
XCAPI(xErrno) xHttpServerShutdownAll(xHttpServer server, xHttpDrainedFunc on_drained, void *arg);

/**
 * @brief The bound primary port, or the TLS port on a TLS-only server.
 * @return The port in host byte order, or 0 if not listening.
 */
XCAPI(uint16_t) xHttpServerPort(xHttpServer server);

/**
 * @brief Destroy an HTTP server and release all resources. Safe to call NULL.
 */
XCAPI(void) xHttpServerDestroy(xHttpServer server);

/* ── Configuration ─────────────────────────────────────────────────────── */

/**
 * @brief Set the maximum allowed size for request headers.
 * Must be called before xHttpServerListen().
 */
XCAPI(xErrno) xHttpServerSetMaxHeaderSize(xHttpServer server, size_t max_size);

/* ── Mux (built-in router) ─────────────────────────────────────────────── */

/**
 * @brief Create a new HTTP multiplexer.
 */
XCAPI(xHttpMux) xHttpMuxCreate(void);

/**
 * @brief Destroy a multiplexer and free all registered routes.
 */
XCAPI(void) xHttpMuxDestroy(xHttpMux mux);

/**
 * @brief Register a route with the multiplexer.
 *
 * @p pattern follows the Go http.HandleFunc convention:
 *   - "GET /users/:id" — matches only GET to /users/:id
 *   - "/users/:id"     — matches all methods to /users/:id
 *
 * Routes are matched in registration order (first match wins).
 */
XCAPI(xErrno) xHttpMuxHandle(xHttpMux mux, const xHttpRouteConf *conf);

/**
 * @brief Resolver function compatible with @ref xHttpServerConf.resolve.
 *
 * Pass this as @c resolve and the mux as @c router in @ref xHttpServerConf.
 */
XCAPI(const xHttpRouteInfo *) xHttpMuxResolve(void *router, xHttpCtx *ctx);

/**
 * @brief Accept the current body chunk and defer further delivery.
 *
 * Call inside a server on_data callback and return zero. A nonzero
 * callback return still rejects the upload with 413. HTTP/1 stops reading
 * the connection. HTTP/2 and HTTP/3 withhold flow-control credit for this stream
 * while continuing to process other streams. Bytes already in flight
 * may be combined into a single chunk on resume.
 */
XCAPI(xErrno) xHttpCtxPauseBody(xHttpCtx *ctx);

/**
 * @brief Continue a paused upload from the server's event loop.
 *
 * Call outside request callbacks, while the context is live. This can
 * synchronously invoke on_data, on_done and on_close. Stop using the
 * context when on_close runs. A new pause requires another resume.
 */
XCAPI(xErrno) xHttpCtxResumeBody(xHttpCtx *ctx);

/* ── Response (xHttpCtx write functions) ──────────────────────────────── */

/**
 * @brief Set the HTTP response status code (default 200).
 */
XCAPI(void) xHttpCtxSetStatus(xHttpCtx *ctx, int code);

/**
 * @brief Add a response header. Must be called before xHttpCtxSend().
 */
XCAPI(xErrno) xHttpCtxSetHeader(xHttpCtx *ctx, const char *key, const char *value);

/**
 * @brief Append a field to the final HTTP/2 response HEADERS on the server loop.
 *
 * Call before xHttpCtxSend() or any time before xHttpCtxEndStream(), including
 * after writes. The stream copies both strings and preserves duplicate fields
 * in order. Names are sent in lowercase. A reset discards pending trailers.
 *
 * Returns xErrno_NotSupported for other protocols, xErrno_InvalidState after
 * finalization, or xErrno_InvalidArg for malformed fields, pseudo-headers,
 * framing, routing or connection-specific fields. Values may be empty but
 * must have no leading or trailing space or tab.
 */
XCAPI(xErrno) xHttpCtxSetTrailer(xHttpCtx *ctx, const char *key, const char *value);

/**
 * @brief Send a complete HTTP response (status + headers + body).
 *
 * Mutually exclusive with xHttpCtxWrite(). May only be called once.
 */
XCAPI(xErrno) xHttpCtxSend(xHttpCtx *ctx, const char *body, size_t body_len);

/**
 * @brief Write streaming response data (no Content-Length).
 *
 * On the first call, flushes status line + headers. Subsequent calls
 * append data. Mutually exclusive with xHttpCtxSend(). The stream is
 * auto-ended when xHttpCtxEndStream is called.
 */
XCAPI(xErrno) xHttpCtxWrite(xHttpCtx *ctx, const char *data, size_t len);

/**
 * @brief Write one streaming response chunk when both queues have capacity.
 *
 * On the server loop, xErrno_Ok accepts the entire chunk. At 64 KiB
 * queued on the connection or stream, xErrno_Again consumes no bytes
 * and arms @p ready once. Retry the same chunk when the callback runs
 * with @p ctx and @p arg. Closing the stream disarms the callback.
 * Another write or end while waiting returns xErrno_Busy.
 *
 * HTTP/1.1 uses chunked framing and permits connection reuse. HTTP/1.0
 * closes after the response. HTTP/2 and HTTP/3 use DATA frames.
 * Use it for every chunk of a response. Finish with xHttpCtxEndStream.
 */
XCAPI(xErrno) xHttpCtxTryWrite(xHttpCtx *ctx, const char *data, size_t len, xHttpDoneFunc ready,
                               void *arg);

/**
 * @brief Terminate a failed streaming response without a successful EOF.
 *
 * Closes the HTTP/1 connection or resets only this HTTP/2 or HTTP/3 stream. This
 * can invoke on_close synchronously. Stop using the context on success.
 */
XCAPI(xErrno) xHttpCtxAbortStream(xHttpCtx *ctx);

/**
 * @brief End a streaming response and finalize the connection.
 *
 * Must be called after xHttpCtxWrite() or xHttpCtxTryWrite() to signal that the response
 * is complete. With queued trailers and no writes, sends an empty response
 * followed by the trailers. For xHttpCtxSend(), finalization is implicit.
 * If a handler returns without calling send/write/endstream, the
 * connection stays open until idle timeout or explicit close.
 */
XCAPI(xErrno) xHttpCtxEndStream(xHttpCtx *ctx);

/**
 * @brief Look up a path parameter by name.
 *
 * For a route "/users/:id", xHttpCtxParam(ctx, "id", &len) returns
 * the matched segment value (NOT NUL-terminated).
 *
 * @return Pointer to the value, or NULL if not found.
 */
XCAPI(const char *) xHttpCtxParam(xHttpCtx *ctx, const char *name, size_t *len);

/**
 * @brief Attach per-request user data to a request context.
 *
 * Set from on_request (or the resolver). When set, the value is
 * delivered as the @p arg to the route's on_data and on_done callbacks
 * (instead of the route-level @p arg), letting handlers distinguish
 * concurrent requests on the same route.
 */
XCAPI(xErrno) xHttpCtxSetUser(xHttpCtx *ctx, void *user);

/** @brief The per-request user data set by xHttpCtxSetUser, or NULL. */
XCAPI(void *) xHttpCtxUser(xHttpCtx *ctx);

#if X_TRACING
/** The same status as HttpResponseEnd, or zero for an interrupted response. */
typedef void (*xHttpResponseTraceFunc)(void *arg, uint64_t status);

/** Begin one response trace on the owning loop during resolution or on_request.
 * On success the stream retains the sink and calls the optional completion
 * exactly once, even if a synchronous write runs on_close before returning.
 * The callback owns its argument independently of the request context.
 * A NULL sink suppresses native records while still permitting completion. */
XCAPI(xErrno)
xHttpCtxBeginTrace(xHttpCtx *ctx, xTraceContext context, xHttpResponseTraceFunc end, void *arg);
#endif

/** Number of request streams currently held by this connection, including
 * the caller. Read on the serving loop while the request is live. */
XCAPI(size_t) xHttpCtxActiveRequests(const xHttpCtx *ctx);

/* ── TLS ───────────────────────────────────────────────────────────────── */

typedef xTlsConf xHttpTlsServerConf;

/**
 * @brief Configure HTTPS for xHttpServerAcceptFd without binding a port.
 *
 * Call once on the server loop before handing off TLS connections. The server
 * owns its TLS context. As with ListenTls, the default ALPN is h2 and http/1.1.
 */
XCAPI(xErrno) xHttpServerSetTls(xHttpServer server, const xTlsConf *config);

/**
 * @brief Start listening for HTTPS connections with TLS.
 *
 * ALPN negotiation selects HTTP/1.1 or HTTP/2. The server's event loop
 * supports one TLS listener alongside its plain HTTP listener.
 */
XCAPI(xErrno) xHttpServerListenTls(xHttpServer server, const char *host, uint16_t port,
                                   const xTlsConf *config);

/** Whether this build includes the HTTP/3 server backend. */
XCAPI(int) xHttpServerSupportsHttp3(void);

/**
 * Start HTTPS over TCP (HTTP/2 and HTTP/1.1) and QUIC (HTTP/3) together.
 * Both listeners use the same IPv4 address, port and certificate. With port
 * zero, TCP selects the port first. If either bind fails, both are rolled
 * back. The HTTPS listener advertises HTTP/3 via Alt-Svc until shutdown.
 * The server selects h2/http/1.1 on TCP and h3 on QUIC. Supplying a CA
 * with skip_verify clear requires client certificates on both transports.
 * The server may also have a separate plain HTTP listener. Requires X_HTTP3
 * and X_QUIC at build time, otherwise returns xErrno_NotSupported.
 */
XCAPI(xErrno) xHttpServerListenHttp3(xHttpServer server, const char *host, uint16_t port,
                                     const xTlsConf *config);

#ifdef X_HAS_HTTP3
/** Configure a worker for HTTPS handoff and join a shared HTTP/3 port.
 * Call on the server loop before starting the dispatcher or accepting TCP
 * descriptors. The server owns its worker endpoint. The caller owns the dispatcher. */
XCAPI(xErrno) xHttpServerJoinHttp3(xHttpServer server, xQuicDispatcher dispatcher, size_t worker,
                                   const xTlsConf *config);
#endif

#endif /* XHTTP_SERVER_H */
