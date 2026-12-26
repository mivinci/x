/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * trace_private.h - Internal sink vtable shared by xbase and xtrace.
 */

#ifndef XBASE_TRACE_PRIVATE_H
#define XBASE_TRACE_PRIVATE_H

#include <x/base/trace.h>

/*
 * A sink starts with one creation reference, owned by the component that
 * created it.  Copies of xTraceContext may retain additional references;
 * those copies must release them before their storage is discarded and keep
 * the sink allocation alive until the last release.  Stopping acceptance is
 * independent of reference count: retained sinks become inert after their
 * producer stops, then release their final storage when the last reference
 * is dropped.
 *
 * record is called from arbitrary threads, including under low-level locks,
 * and must not invoke user callbacks or allocate on the fast path.
 */
struct xTraceSink_ {
  void (*retain)(xTraceSink sink);
  void (*release)(xTraceSink sink);
  void (*record)(xTraceSink sink, const xTraceRecord *record);
};

#endif // XBASE_TRACE_PRIVATE_H
