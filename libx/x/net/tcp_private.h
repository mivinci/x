/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tcp_private.h - Internal TCP types and helpers
 */

#ifndef XNET_TCP_PRIVATE_H
#define XNET_TCP_PRIVATE_H

#include "tcp.h"

#ifndef X_TRACING
#define X_TRACING 0
#endif

#if X_TRACING

#include <errno.h>
#include <string.h>

#include <x/base/trace.h>

/**
 * @brief Retained trace context and stable connection subject.
 *
 * The context owns one sink reference whenever context.sink is non-NULL.
 */
typedef struct xTcpTrace_ {
  xTraceContext context;
  uint64_t      subject;
} xTcpTrace_;

static inline void xTcpTraceRelease_(xTcpTrace_ *trace) {
  if (!trace) return;
  int           saved_errno = errno;
  xTraceContext context     = trace->context;
  xTraceRelease(context);
  memset(trace, 0, sizeof(*trace));
  errno = saved_errno;
}

static inline xTcpTrace_ xTcpTraceTake_(xTcpTrace_ *trace) {
  xTcpTrace_ result = {0};
  if (!trace) return result;
  result = *trace;
  memset(trace, 0, sizeof(*trace));
  return result;
}

static inline void xTcpTraceAdopt_(xTcpTrace_ *destination, xTcpTrace_ *source) {
  if (!destination || !source) return;
  int saved_errno = errno;
  xTcpTraceRelease_(destination);
  *destination = *source;
  memset(source, 0, sizeof(*source));
  errno = saved_errno;
}

static inline void xTcpTraceInitFromContext_(xTcpTrace_ *trace, xTraceContext parent) {
  if (!trace) return;
  int saved_errno = errno;
  memset(trace, 0, sizeof(*trace));
  if (parent.sink) {
    trace->context = parent;
    trace->subject = xTraceNextId();
    xTraceRetain(parent);
  }
  errno = saved_errno;
}

static inline void xTcpTraceInitCurrent_(xTcpTrace_ *trace) {
  if (!trace) return;
  int           saved_errno = errno;
  xTraceContext context     = xTraceCurrent();
  xTcpTraceInitFromContext_(trace, context);
  errno = saved_errno;
}

static inline void xTcpTraceInitContext_(xTraceContext *context) {
  if (!context) return;
  int           saved_errno = errno;
  xTraceContext current     = xTraceCurrent();
  memset(context, 0, sizeof(*context));
  if (current.sink) {
    *context = current;
    xTraceRetain(current);
  }
  errno = saved_errno;
}

static inline void xTcpTraceReleaseContext_(xTraceContext *context) {
  if (!context) return;
  int saved_errno = errno;
  xTraceRelease(*context);
  memset(context, 0, sizeof(*context));
  errno = saved_errno;
}

static inline void xTcpTraceRecord_(const xTcpTrace_ *trace, xTraceKind kind, uint64_t value) {
  if (!trace || !trace->context.sink) return;
  int saved_errno = errno;
  xTraceRecordAt(trace->context, kind, trace->subject, value);
  errno = saved_errno;
}

#endif /* X_TRACING */

/**
 * @brief Internal representation of xTcpConn.
 */
XDEF_STRUCT(xTcpConn_) {
  xSocket    sock;
  xTransport transport;
#if X_TRACING
  xTcpTrace_ trace;
#endif
};

/**
 * @brief Create an xTcpConn from a socket and transport.
 *
 * Used internally by xTcpConnect and xTcpListener after connection
 * establishment is complete.
 *
 * @param sock       The socket (ownership transferred to conn).
 * @param transport  The transport (ownership transferred to conn).
 * @return           A new xTcpConn, or NULL on allocation failure.
 */
XCAPI(xTcpConn) xTcpConnCreate_(xSocket sock, xTransport transport);

#if X_TRACING

/**
 * @brief Transfer a retained trace snapshot into a connection shell.
 */
static inline void xTcpConnAdoptTrace_(xTcpConn conn, xTcpTrace_ *trace) {
  if (!conn || !trace) return;
  xTcpConn_ *c           = (xTcpConn_ *)conn;
  int        saved_errno = errno;
  xTcpTraceAdopt_(&c->trace, trace);
  errno = saved_errno;
}

#endif /* X_TRACING */

#endif /* XNET_TCP_PRIVATE_H */
