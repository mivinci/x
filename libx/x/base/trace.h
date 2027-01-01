/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * trace.h - Low-level native tracing records and thread bindings.
 */

#ifndef XBASE_TRACE_H
#define XBASE_TRACE_H

#include <stdbool.h>
#include <stdint.h>

#include <x/base/base.h>

#ifndef X_TRACING
#define X_TRACING 0
#endif

typedef struct xTraceSink_ *xTraceSink;
/* Subscribers can hold these opaque handles even in a tracing-disabled runtime. */
typedef struct xTracer_ *xTracer;
XDEF_HANDLE(xFlightRecorder);

typedef struct xTraceContext {
  xTraceSink sink;
  uint64_t   trace_id;
  uint64_t   span_id;
  uint64_t   task_id;
} xTraceContext;

XDEF_ENUM(xTraceKind){
  xTraceKind_TaskSubmit        = 0, /**< value: submitting task ID or zero. */
  xTraceKind_TaskEnqueue       = 1,
  xTraceKind_TaskPollBegin     = 2,
  xTraceKind_TaskPollEnd       = 3,
  xTraceKind_TaskWake          = 4,
  xTraceKind_TaskYield         = 5,
  xTraceKind_TaskSteal         = 6,
  xTraceKind_TaskCancel        = 7,
  xTraceKind_TaskFinish        = 8,
  xTraceKind_TaskPublish       = 9,
  xTraceKind_WorkSubmit        = 10,
  xTraceKind_WorkBegin         = 11,
  xTraceKind_WorkEnd           = 12,
  xTraceKind_WorkPublish       = 13,
  xTraceKind_SyncWait          = 14,
  xTraceKind_SyncWake          = 15,
  xTraceKind_SyncCancel        = 16,
  xTraceKind_TcpConnect        = 17,
  xTraceKind_TcpAccept         = 18,
  xTraceKind_TcpRead           = 19,
  xTraceKind_TcpWrite          = 20,
  xTraceKind_TcpClose          = 21,
  xTraceKind_TlsHandshakeBegin = 22,
  xTraceKind_TlsHandshakeEnd   = 23,
  xTraceKind_HttpRequestBegin  = 24,
  xTraceKind_HttpRequestEnd    = 25,
  xTraceKind_HttpResponseBegin = 26,
  xTraceKind_HttpResponseEnd   = 27,

  /* Flight recorder detail events. Worker subject is the worker thread
   * except for a steal, which names its source. Timer lateness is in ns. */
  xTraceKind_WorkerPark          = 28,
  xTraceKind_WorkerUnpark        = 29,
  xTraceKind_WorkerSpinBegin     = 30,
  xTraceKind_WorkerSpinEnd       = 31,
  xTraceKind_WorkerSteal         = 32,
  xTraceKind_WorkerQueue         = 33,
  xTraceKind_TaskBudgetExhausted = 34,
  xTraceKind_TimerFire           = 35,
  xTraceKind_IoPollBegin         = 36,
  xTraceKind_IoPollEnd           = 37,

  /* Service call events share one nonzero unique subject id per call. They are
   * ordinary events delivered to every sink without detail opt-in. begin.value
   * is the timeout in ms, or UINT64_MAX when no timeout is set; queue/admit
   * value is the 1-based attempt number; retry.value is the backoff in ms.
   * end.value is 0 success, 1 application error, 2 overload, 3 timeout,
   * 4 rate limited, 5 circuit open, 6 cancelled or dropped, 7 runtime failure. */
  xTraceKind_ServiceBegin = 38,
  xTraceKind_ServiceQueue = 39,
  xTraceKind_ServiceAdmit = 40,
  xTraceKind_ServiceRetry = 41,
  xTraceKind_ServiceEnd   = 42,
#if X_SIMULATION
  /* Subject is the one-based simulation step, value is its zero-based
   * decision index. Network delivery and worker execution have separate tracks. */
  xTraceKind_SimStep   = 43,
  xTraceKind_SimPacket = 44,
#endif
  /* Keep the full network identity at span boundaries. Ordinary task and
   * I/O events only need the existing compact trace_id and span_id. */
  xTraceKind_TraceBind, /**< subject/value: high/low halves of the W3C trace ID. */
  xTraceKind_SpanBegin, /**< subject: parent span ID, value: span role. */
  xTraceKind_SpanEnd,   /**< value: HTTP or RPC status, zero for an internal span. */
  /* RTC events share one subject per driver. Only logical IDs, counters
   * and protocol status codes are recorded. */
  xTraceKind_RtcGather,       /**< value: ICE generation. */
  xTraceKind_RtcRestart,      /**< value: new ICE generation. */
  xTraceKind_RtcCheck,        /**< value: checks sent this generation. */
  xTraceKind_RtcSelected,     /**< value: nominated path generation. */
  xTraceKind_RtcConsentLost,  /**< value: generation losing consent. */
  xTraceKind_RtcTurnRefresh,  /**< value: successful renewals this generation. */
  xTraceKind_RtcDtls,         /**< value: authenticated association number. */
  xTraceKind_RtcSctp,         /**< value: connected association number. */
  xTraceKind_RtcChannelOpen,  /**< value: logical channel ID. */
  xTraceKind_RtcChannelClose, /**< value: logical channel ID. */
  xTraceKind_RtcClose,        /**< value: final xErrno. */
  xTraceKind_Count,
};

typedef struct xTraceRecord {
  uint64_t   timestamp_ns;
  uint64_t   thread_id;
  uint64_t   trace_id;
  uint64_t   span_id;
  uint64_t   task_id;
  uint64_t   subject;
  uint64_t   value;
  xTraceKind kind;
} xTraceRecord;

#if X_TRACING

/*
 * Optional per-thread event-loop scope boundary.  It is a borrowed value:
 * active=false is the ordinary C default, while active=true temporarily
 * installs a context containing only sink and zero IDs inside a Run/Destroy
 * depth and restores the full previous context when that depth leaves.
 */
typedef struct xTraceLoopScope {
  xTraceSink sink;
  bool       active;
} xTraceLoopScope;

/**
 * @brief Return the stable lower-dotted name for a trace kind.
 *
 * Returns "unknown" for negative values, xTraceKind_Count, and any value
 * outside the valid range.
 */
XCAPI(const char *) xTraceKindName(xTraceKind kind);

/**
 * @brief Allocate a process-wide unique nonzero 64-bit identifier.
 *
 * The counter is shared by native tracing and C++ spans.  It never returns
 * zero, including across counter wrap.
 */
XCAPI(uint64_t) xTraceNextId(void);

/**
 * @brief Generate a random span ID for propagation between processes.
 *
 * Pass NULL for an existing trace. For a new root pass two words to receive
 * its random 128-bit trace ID, high word first. Zero indicates failure.
 */
XCAPI(uint64_t) xTraceNewSpanId(uint64_t trace_id[2]);

/**
 * @brief Return a stable nonzero identifier for the calling thread.
 *
 * The identifier is cached in thread-local storage and shared with every
 * trace record produced by the thread.
 */
XCAPI(uint64_t) xTraceThreadId(void);

/**
 * @brief Return the calling thread's current borrowed trace context.
 *
 * The default context is zero-initialized.  A non-NULL sink in the returned
 * context is borrowed: the caller must not release it unless it explicitly
 * retained a copy first.
 */
XCAPI(xTraceContext) xTraceCurrent(void);

/**
 * @brief Replace the calling thread's current context and return the previous
 *        borrowed context.
 *
 * This is a plain stack binding operation.  Ownership of any sink in @p next
 * is not transferred and no retain or release is performed.  The returned
 * context is borrowed exactly like xTraceCurrent().
 */
XCAPI(xTraceContext) xTraceSwap(xTraceContext next);

/**
 * @brief Install the calling thread's optional event-loop scope boundary.
 *
 * The scope is a borrowed value; installing or restoring it performs no
 * retain or release.  With active == false, event-loop boundaries leave the
 * ordinary xTraceSwap binding untouched.  With active == true, entering an
 * event-loop run or destroy depth temporarily installs a context containing
 * only @p next.sink with all IDs zero, and leaving that depth restores the
 * complete previous native context.  A NULL sink with active == true clears
 * the native context inside the boundary.
 *
 * @p next.sink must remain alive until the scope is replaced or the owning
 * activation ends.  Returns the previously installed borrowed scope.
 */
XCAPI(xTraceLoopScope) xTraceSwapLoopScope(xTraceLoopScope next);

/**
 * @brief Acquire a retained reference for a copied context.
 *
 * Retain once for every context copy that outlives the borrowed binding, and
 * release that copy exactly once.  A NULL sink is a no-op.
 */
XCAPI(void) xTraceRetain(xTraceContext context);

/**
 * @brief Release a retained reference acquired by xTraceRetain().
 *
 * A NULL sink is a no-op.  Never call this for a context that was only
 * borrowed from xTraceCurrent(), xTraceSwap(), or another borrowed copy.
 */
XCAPI(void) xTraceRelease(xTraceContext context);

/**
 * @brief Record one native trace event at a borrowed context.
 *
 * The record timestamp is monotonic time in nanoseconds, the thread id is
 * supplied by xTraceThreadId(), and IDs are copied from @p context.  Invalid
 * kinds are ignored and never reach the sink.  The call preserves errno and
 * never invokes user callbacks.
 */
XCAPI(void) xTraceRecordAt(xTraceContext context, xTraceKind kind, uint64_t subject,
                           uint64_t value);

/** Start a span with a transient operation label. The recorder copies the
 * label synchronously. Ordinary native consumers see just the numeric IDs. */
XCAPI(void) xTraceSpanBegin(xTraceContext context, uint64_t parent, uint64_t role,
                            const char *label, size_t size);

/**
 * @brief Make a deterministic sampling decision for an operation id.
 *
 * Uses a fixed uniform 64-bit hash so the same id and rate always agree.
 * Rates at or below zero and NaN return false; rates at or above one return
 * true.  Values in (0, 1) return true when the hash fraction is below the
 * rate.
 */
XCAPI(bool) xTraceSample(uint64_t id, double rate);

/* Evaluates kind/subject/value only when a current sink is present. */
#define X_TRACE(kind, subject, value)                                                            \
  do {                                                                                           \
    xTraceContext _xTraceContext = xTraceCurrent();                                              \
    if (_xTraceContext.sink != NULL) xTraceRecordAt(_xTraceContext, (kind), (subject), (value)); \
  } while (0)

/* Evaluates ctx exactly once; kind/subject/value only when its sink exists. */
#define X_TRACE_AT(ctx, kind, subject, value)                                                    \
  do {                                                                                           \
    xTraceContext _xTraceContext = (ctx);                                                        \
    if (_xTraceContext.sink != NULL) xTraceRecordAt(_xTraceContext, (kind), (subject), (value)); \
  } while (0)

#else

/* Disabled macros evaluate none of their arguments. */
#define X_TRACE(kind, subject, value)         ((void)0)
#define X_TRACE_AT(ctx, kind, subject, value) ((void)0)

#endif

#endif // XBASE_TRACE_H
