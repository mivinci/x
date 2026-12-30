/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tracing.h - Structured logging, tracing spans, and tracing outputs.
 */

#ifndef XPP_TRACING_H
#define XPP_TRACING_H

// IWYU pragma: begin_exports
#include <xpp/tracing/context.h>
#include <xpp/tracing/dispatch.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/field.h>
#include <xpp/tracing/flight_recorder.h>
#include <xpp/tracing/format.h>
#include <xpp/tracing/instrument.h>
#include <xpp/tracing/layer.h>
#include <xpp/tracing/metrics.h>
#if defined(XPP_HAS_OTLP) || !defined(XPP_TRACING_ONLY)
#include <xpp/tracing/otlp.h>
#endif
#include <xpp/tracing/output.h>
#include <xpp/tracing/perfetto.h>
#include <xpp/tracing/span.h>
#include <xpp/tracing/subscriber.h>
#include <xpp/tracing/trace_context.h>
#include <xpp/tracing/writer.h>
// IWYU pragma: end_exports

#endif // XPP_TRACING_H
