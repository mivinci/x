/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * transport_private.h - Private transport initialization functions
 *
 * This header is intended for cross-module use within the libx project
 * (e.g. xhttp consuming xnet). It is NOT part of the public API and
 * should not be included by external users.
 *
 * NOTE: These functions are declared with XCAPI (not XCAPI_LOCAL) because
 * they are called across module boundaries — e.g. xhttp calls
 * xTransportPlainInit from server.c. Under -fvisibility=hidden,
 * XCAPI_LOCAL would hide them inside libxnet.dylib and break cross-module
 * linking. "Private but cross-module" symbols must be exported from their
 * owning module's shared library so consumers can link against them.
 * Privacy is enforced by convention (don't include this header from
 * external code), not by visibility.
 */

#ifndef XNET_TRANSPORT_PRIVATE_H
#define XNET_TRANSPORT_PRIVATE_H

#include "transport.h"

#ifndef X_TRACING
#define X_TRACING 0
#endif

#if X_TRACING

#include <errno.h>
#include <string.h>

#include <x/base/error.h>
#include <x/base/trace.h>

/**
 * @brief Per-connection TLS handshake trace lifecycle.
 *
 * context holds one retained sink reference while non-NULL. The handshake
 * emits Begin on its first attempt and End exactly once on completion,
 * failure, or cancellation.
 */
typedef struct xTransportTlsTrace_ {
  xTraceContext context;
  uint64_t      subject;
  int           begun;
  int           ended;
} xTransportTlsTrace_;

static inline void xTransportTlsTraceCapture_(xTransportTlsTrace_ *trace) {
  if (!trace) return;
  int saved_errno = errno;
  memset(trace, 0, sizeof(*trace));
  xTraceContext context = xTraceCurrent();
  if (context.sink) {
    trace->context = context;
    trace->subject = xTraceNextId();
    xTraceRetain(context);
  }
  errno = saved_errno;
}

static inline void xTransportTlsTraceRelease_(xTransportTlsTrace_ *trace) {
  if (!trace) return;
  int saved_errno = errno;
  if (trace->context.sink) xTraceRelease(trace->context);
  memset(trace, 0, sizeof(*trace));
  errno = saved_errno;
}

static inline void xTransportTlsTraceAdopt_(xTransportTlsTrace_ *trace, xTraceContext context,
                                            uint64_t subject) {
  if (!trace) return;
  int saved_errno = errno;
  if (!context.sink || subject == 0 || trace->begun || trace->ended) {
    errno = saved_errno;
    return;
  }
  if (trace->context.sink) xTraceRelease(trace->context);
  memset(trace, 0, sizeof(*trace));
  trace->context = context;
  trace->subject = subject;
  xTraceRetain(context);
  errno = saved_errno;
}

static inline void xTransportTlsTraceBegin_(xTransportTlsTrace_ *trace) {
  if (!trace || trace->begun || trace->ended || !trace->context.sink) return;
  int saved_errno = errno;
  trace->begun    = 1;
  X_TRACE_AT(trace->context, xTraceKind_TlsHandshakeBegin, trace->subject, 0);
  errno = saved_errno;
}

static inline void xTransportTlsTraceEnd_(xTransportTlsTrace_ *trace, uint64_t value) {
  if (!trace || trace->ended) return;
  int saved_errno = errno;
  if (trace->context.sink) {
    if (!trace->begun) {
      trace->begun = 1;
      X_TRACE_AT(trace->context, xTraceKind_TlsHandshakeBegin, trace->subject, 0);
    }
    X_TRACE_AT(trace->context, xTraceKind_TlsHandshakeEnd, trace->subject, value);
    xTransportTlsTraceRelease_(trace);
  }
  trace->ended = 1;
  errno        = saved_errno;
}

#endif /* X_TRACING */

/* ───────────────────── Transport initialization ───────────────────── */

/**
 * Initialize a Plain TCP transport for the given file descriptor.
 * The transport's read/writev map directly to read(2)/writev(2).
 * handshake and alpn are set to NULL.
 *
 * @param transport  Transport to initialize (must not be NULL).
 * @param fd         File descriptor for the connection.
 */
XCAPI(void) xTransportPlainInit(xTransport *transport, int fd);

/**
 * Initialize a TLS server transport for the given file descriptor.
 * Creates an SSL object in accept mode using the shared server TLS context.
 *
 * @param transport  Transport to initialize (must not be NULL).
 * @param tls_ctx    Server TLS context from xTlsCtxCreate() (must not be NULL).
 * @param fd         File descriptor for the accepted connection.
 */
XCAPI(void) xTransportTlsServerInit(xTransport *transport, xTlsCtx tls_ctx, int fd);

/**
 * Initialize a TLS client transport for the given file descriptor.
 * Uses the shared TLS context to create a per-connection SSL object
 * in connect mode.
 *
 * @param transport  Transport to initialize (must not be NULL).
 * @param tls_ctx    Client TLS context from xTlsCtxCreate() (must not be NULL).
 * @param hostname   Server hostname for SNI and verification.
 * @param fd         File descriptor for the TCP connection.
 * @return           0 on success, -1 on error.
 */
XCAPI(int) xTransportTlsClientInit(xTransport *transport, xTlsCtx tls_ctx, const char *hostname,
                                   int fd);

#if X_TRACING && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))

/**
 * @brief Adopt a retained connection trace after successful TLS init.
 *
 * The direct server transport path captures the ambient context in
 * xTransportTlsServerInit(). TCP client and accepted connections replace
 * that capture with their own retained context and connection subject.
 */
XCAPI_LOCAL(void)
xTransportTlsTraceAttach(xTransport *transport, xTraceContext context, uint64_t subject);

#endif /* X_TRACING && TLS backend */

#endif /* XNET_TRANSPORT_PRIVATE_H */
