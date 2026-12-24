/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBASE_SPINLOCK_PRIVATE_H
#define XBASE_SPINLOCK_PRIVATE_H

#include <stdbool.h>

#include <x/base/atomic.h>

/* Zero-initialized lock for short, non-reentrant freelist operations. */
typedef struct {
  int held;
} xSpinLock;

static inline void xSpinLockAcquire(xSpinLock *lock) {
  for (;;) {
    int expected = 0;
    if (xAtomicCasWeak(&lock->held, &expected, 1, xAtomicAcquire)) return;
    /* Wait for a release before competing for the cache line again. */
    while (xAtomicLoad(&lock->held, xAtomicRelaxed)) {}
  }
}

static inline void xSpinLockRelease(xSpinLock *lock) {
  xAtomicStore(&lock->held, 0, xAtomicRelease);
}

#endif // XBASE_SPINLOCK_PRIVATE_H
