/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * trace_private.h - Per-stream HTTP response trace lifecycle.
 */

#ifndef XHTTP_TRACE_PRIVATE_H
#define XHTTP_TRACE_PRIVATE_H

#ifndef X_TRACING
#define X_TRACING 0
#endif

#if X_TRACING

#include <errno.h>
#include <string.h>

#include <x/base/trace.h>

typedef struct xHttpTraceState {
  xTraceContext context;
  uint64_t      subject;
  int           begun;
} xHttpTraceState;

static inline void xHttpTraceBegin(xHttpTraceState *state) {
  if (!state || state->begun) return;
  int           saved_errno = errno;
  xTraceContext context     = xTraceCurrent();
  if (context.sink) {
    state->context = context;
    state->subject = xTraceNextId();
    state->begun   = 1;
    xTraceRetain(context);
    X_TRACE_AT(context, xTraceKind_HttpResponseBegin, state->subject, 0);
  }
  errno = saved_errno;
}

static inline void xHttpTraceEnd(xHttpTraceState *state, uint64_t value) {
  if (!state || !state->begun) return;
  int             saved_errno = errno;
  xHttpTraceState local       = *state;
  memset(state, 0, sizeof(*state));
  X_TRACE_AT(local.context, xTraceKind_HttpResponseEnd, local.subject, value);
  xTraceRelease(local.context);
  errno = saved_errno;
}

static inline xHttpTraceState xHttpTraceTake(xHttpTraceState *state) {
  xHttpTraceState result = *state;
  memset(state, 0, sizeof(*state));
  return result;
}

#endif // X_TRACING

#endif // XHTTP_TRACE_PRIVATE_H
