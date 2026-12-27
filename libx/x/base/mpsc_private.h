/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBASE_MPSC_PRIVATE_H
#define XBASE_MPSC_PRIVATE_H

#include <stddef.h>

#include <x/base/atomic.h>
#include <x/base/mpsc.h>

static inline bool mpsc_empty(xMpsc **head) {
  return xAtomicLoad(head, xAtomicAcquire) == NULL;
}

/* Publish a prelinked range in one tail exchange. Until the release store,
 * the producer owns the entire range. The consumer acquires it via head or
 * the previous tail's next link, including every interior link. */
static inline void mpsc_push_range(xMpsc **head, xMpsc **tail, xMpsc *first, xMpsc *last) {
  last->next      = NULL;
  xMpsc *previous = xAtomicXchgPtr(tail, last, xAtomicAcqRel);
  if (previous)
    xAtomicStore(&previous->next, first, xAtomicRelease);
  else
    xAtomicStore(head, first, xAtomicRelease);
}

#endif // XBASE_MPSC_PRIVATE_H
