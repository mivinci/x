/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * scheduler_queue.h - Single-owner FIFO with bounded batch transfers.
 */

#ifndef XBASE_SCHEDULER_QUEUE_H
#define XBASE_SCHEDULER_QUEUE_H

#include <x/base/atomic.h>
#include <x/base/scheduler.h>

/* One CAS arbitrates the last item between the owner and a thief. The
 * low byte is the head, the next nine bits count published entries, and
 * the transfer bit protects the reserved slots until the copy finishes. */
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

enum QueueTransfer {
  Steal,
  StealFromProducer,
  SpillNewest
};

static inline unsigned queue_snapshot(struct SchedulerQueue *queue) {
#if defined(_MSC_VER) && !defined(__clang__)
  return xAtomicFetchAdd(&queue->state, 0, xAtomicAcquire);
#else
  return xAtomicLoad(&queue->state, xAtomicSeqCst);
#endif
}

static inline unsigned queue_count(unsigned state) {
  return (state & (QUEUE_TRANSFERRING - 1)) / QUEUE_UNIT;
}

static inline unsigned queue_tail(unsigned state) {
  return ((state & QUEUE_MASK) + queue_count(state)) & QUEUE_MASK;
}

/* A thief can reserve the last item. Until it releases the slots the
 * owner cannot put a prefetched item here without risking a FIFO reorder. */
static inline bool queue_idle(struct SchedulerQueue *queue) {
  return (queue_snapshot(queue) & ~(unsigned)QUEUE_MASK) == 0;
}

static inline bool queue_stealable(struct SchedulerQueue *queue) {
  unsigned state = queue_snapshot(queue);
  return !(state & QUEUE_TRANSFERRING) && queue_count(state) != 0;
}

/* Only the owner appends. Reserve space outside every published entry
 * before copying, so a concurrent steal cannot touch the new slots. */
static inline bool queue_push(struct SchedulerQueue *queue, xRunnable const *items, unsigned n) {
  unsigned state = queue_snapshot(queue);
  if ((state & QUEUE_TRANSFERRING) || queue_count(state) + n > QUEUE_CAPACITY) return false;
  unsigned tail = queue_tail(state);
  for (unsigned i = 0; i < n; ++i)
    queue->slots[(tail + i) & QUEUE_MASK] = items[i];
  /* A front steal preserves the tail, even while the thief copies. Each
   * steal shrinks the queue, bounding retries. A tail steal leaves a gap,
   * so publish those entries globally instead. Pair publication with the
   * final queue check when a worker parks. */
  do {
    unsigned next = state + n * QUEUE_UNIT;
    if (xAtomicCasStrong(&queue->state, &state, next, xAtomicSeqCst)) return true;
  } while (queue_tail(state) == tail);
  return false;
}

static inline unsigned queue_drop_front(unsigned state, unsigned count) {
  return ((state - count * QUEUE_UNIT) & ~(unsigned)QUEUE_MASK) | ((state + count) & QUEUE_MASK);
}

static inline xRunnable queue_pop(struct SchedulerQueue *queue) {
  for (;;) {
    unsigned state = queue_snapshot(queue);
    if (!queue_count(state)) return NULL;
    unsigned next = queue_drop_front(state, 1);
    if (xAtomicCasStrong(&queue->state, &state, next, xAtomicAcqRel))
      return queue->slots[state & QUEUE_MASK];
  }
}

/* A thief takes up to one batch. An owner spilling a full queue takes
 * exactly half. The owner can still pop entries outside the reserved
 * range. No push may wrap into the reserved slots before the release. */
static inline unsigned queue_transfer(struct SchedulerQueue *queue, xRunnable *out,
                                      enum QueueTransfer mode) {
  unsigned state = queue_snapshot(queue);
  unsigned count = queue_count(state);
  bool     spill = mode == SpillNewest;
  if (!count || (state & QUEUE_TRANSFERRING) || (spill && count != QUEUE_CAPACITY)) return 0;
  unsigned take = (count + 1) / 2;
  if (!spill && take > STEAL_BATCH) take = STEAL_BATCH;
  /* A producer often waits for its oldest child. Keep that child moving
   * even when a small batch changes hands again. On a long backlog, leave
   * the owner's next FIFO turn in place. Spills always move the tail. */
  bool     front = !spill && (mode == StealFromProducer || count <= STEAL_BATCH);
  unsigned next  = front ? queue_drop_front(state, take) : state - take * QUEUE_UNIT;
  if (!xAtomicCasStrong(&queue->state, &state, next | QUEUE_TRANSFERRING, xAtomicAcqRel)) return 0;
  unsigned first = (state & QUEUE_MASK) + (front ? 0 : count - take);
  for (unsigned i = 0; i < take; ++i)
    out[i] = queue->slots[(first + i) & QUEUE_MASK];
  xAtomicAnd(&queue->state, ~(unsigned)QUEUE_TRANSFERRING, xAtomicSeqCst);
  return take;
}

#endif // XBASE_SCHEDULER_QUEUE_H
