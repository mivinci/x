/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * scheduler_queue.h - Single-owner FIFO with a stealable tail.
 */

#ifndef XBASE_SCHEDULER_QUEUE_H
#define XBASE_SCHEDULER_QUEUE_H

#include <x/base/atomic.h>
#include <x/base/scheduler.h>

/* One CAS arbitrates the last item between the owner and a thief. The
 * low byte is the head, the next nine bits count published entries, and
 * the transfer bit protects the reserved tail until the copy finishes. */
enum {
  QUEUE_CAPACITY     = 256,
  QUEUE_MASK         = QUEUE_CAPACITY - 1,
  QUEUE_UNIT         = QUEUE_CAPACITY,
  QUEUE_TRANSFERRING = 1 << 17,
  STEAL_BATCH        = 16
};

struct SchedulerQueue {
  unsigned  state;
  xRunnable slots[QUEUE_CAPACITY];
};

static inline unsigned queue_snapshot(struct SchedulerQueue *queue) {
#if defined(_MSC_VER) && !defined(__clang__)
  return xAtomicFetchAdd(&queue->state, 0, xAtomicAcquire);
#else
  return xAtomicLoad(&queue->state, xAtomicAcquire);
#endif
}

static inline unsigned queue_count(unsigned state) {
  return (state & (QUEUE_TRANSFERRING - 1)) / QUEUE_UNIT;
}

static inline bool queue_stealable(struct SchedulerQueue *queue) {
  unsigned state = queue_snapshot(queue);
  return !(state & QUEUE_TRANSFERRING) && queue_count(state) != 0;
}

/* Only the owner appends. If a thief changes the tail, publication
 * fails and the caller moves its unpublished entries to the global FIFO. */
static inline bool queue_push(struct SchedulerQueue *queue, xRunnable const *items, unsigned n) {
  unsigned state = queue_snapshot(queue);
  unsigned count = queue_count(state);
  if ((state & QUEUE_TRANSFERRING) || count + n > QUEUE_CAPACITY) return false;
  unsigned tail = (state & QUEUE_MASK) + count;
  for (unsigned i = 0; i < n; ++i)
    queue->slots[(tail + i) & QUEUE_MASK] = items[i];
  unsigned next = state + n * QUEUE_UNIT;
  return xAtomicCasStrong(&queue->state, &state, next, xAtomicAcqRel);
}

static inline xRunnable queue_pop(struct SchedulerQueue *queue) {
  for (;;) {
    unsigned state = queue_snapshot(queue);
    if (!queue_count(state)) return NULL;
    unsigned head = state & QUEUE_MASK;
    unsigned next = ((state - QUEUE_UNIT) & ~(unsigned)QUEUE_MASK) | ((head + 1) & QUEUE_MASK);
    if (xAtomicCasStrong(&queue->state, &state, next, xAtomicAcqRel)) return queue->slots[head];
  }
}

/* A thief takes up to one batch. An owner spilling a full queue takes
 * exactly half. The owner can still pop entries outside the reserved
 * range. No one may reuse the tail before the release below. */
static inline unsigned queue_transfer(struct SchedulerQueue *queue, xRunnable *out, bool spill) {
  unsigned state = queue_snapshot(queue);
  unsigned count = queue_count(state);
  if (!count || (state & QUEUE_TRANSFERRING) || (spill && count != QUEUE_CAPACITY)) return 0;
  unsigned take = (count + 1) / 2;
  if (!spill && take > STEAL_BATCH) take = STEAL_BATCH;
  unsigned next = (state - take * QUEUE_UNIT) | QUEUE_TRANSFERRING;
  if (!xAtomicCasStrong(&queue->state, &state, next, xAtomicAcqRel)) return 0;
  unsigned first = (state & QUEUE_MASK) + count - take;
  for (unsigned i = 0; i < take; ++i)
    out[i] = queue->slots[(first + i) & QUEUE_MASK];
  xAtomicAnd(&queue->state, ~(unsigned)QUEUE_TRANSFERRING, xAtomicRelease);
  return take;
}

#endif // XBASE_SCHEDULER_QUEUE_H
