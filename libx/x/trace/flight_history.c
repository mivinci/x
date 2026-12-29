/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "flight_history_private.h"

#if X_TRACING

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <x/base/heap.h>
#include <x/base/list.h>
#include <x/base/spinlock_private.h>
#include <x/base/time.h>

/* The low 32 bits hold the time since the start of this block, in ns. The
 * high 32 bits contain the kind, presence bits and operation byte count.
 * The operation follows the optional numeric words, rounded up to whole words. */
enum {
  KIND_MASK        = 0xff,
  SAME_TASK        = 1 << 8,
  HAS_TASK         = 1 << 9,
  HAS_VALUE        = 1 << 10,
  HAS_TRACE        = 1 << 11,
  HAS_SPAN         = 1 << 12,
  OPERATION_SHIFT  = 16,
  OPERATION_LIMIT  = 256,
  MAX_BASE_WORDS   = 6,
  PRODUCER_BUCKETS = 16,
  // Six 64-bit values, two 32-bit counters and two intrusive links.
  BLOCK_WORDS = (4096 - 2 * sizeof(xList)) / sizeof(uint64_t) - 7
};

struct Block {
  xList    link, producer;
  uint64_t begin, end, thread, trace, span, epoch;
  uint32_t used, records;
  uint64_t words[BLOCK_WORDS];
};

struct Shard {
  /* Keep the preceding shard's writes (or the shared history header) off
   * this gate's cache line even with an unaligned base and 128-byte lines. */
  unsigned char separation[128];
  xSpinLock     gate;
  struct Block *blocks;
  size_t        capacity, limit, count;
  xList         history, spare;
  const xList  *sealed;
  uint64_t      recorded, overwritten, dropped;
  bool          pinned;
  bool          stopped;
  size_t        frozen;
  uint64_t      epoch;
  xList         producers[PRODUCER_BUCKETS];
};

struct History {
  struct Block *storage;
  size_t        count;
  struct Shard  shards[];
};

struct Cursor {
  const struct Block *block;
  uint32_t            pos;
  uint16_t            operation_pos, operation_size;
  xTraceRecord        event;
};

struct Snapshot {
  xFlightSnapshotInfo info;
  const char         *service;
  xHeap               ready;
  struct Cursor       cursors[];
};

int xFlightHistoryOpen(size_t bytes, size_t shards, xFlightHistory *out) {
  *out          = NULL;
  size_t blocks = bytes / sizeof(struct Block);
  if (!shards || shards > blocks / 4) return EINVAL;
  if (shards > (SIZE_MAX - sizeof(struct History)) / sizeof(struct Shard)) return EOVERFLOW;
  struct History *h = calloc(1, sizeof(*h) + shards * sizeof(struct Shard));
  if (!h) return ENOMEM;
  h->storage = calloc(blocks, sizeof(struct Block));
  if (!h->storage) {
    free(h);
    return ENOMEM;
  }
  h->count      = shards;
  size_t offset = 0;
  for (size_t i = 0; i < shards; ++i) {
    struct Shard *s = &h->shards[i];
    xListInit(&s->history);
    xListInit(&s->spare);
    for (size_t j = 0; j < PRODUCER_BUCKETS; ++j)
      xListInit(&s->producers[j]);
    s->blocks   = h->storage + offset;
    s->capacity = blocks / shards + (i < blocks % shards);
    /* Spare blocks are part of the budget. Writers can use them during
     * a snapshot without invalidating any previously published record. */
    s->limit = s->capacity - (s->capacity + 3) / 4;
    offset += s->capacity;
  }
  *out = h;
  return 0;
}

void xFlightHistoryDestroy(xFlightHistory handle) {
  struct History *h = handle;
  if (!h) return;
  free(h->storage);
  free(h);
}

static void evict(struct Shard *s) {
  struct Block *oldest = xContainerOf(s->history.next, struct Block, link);
  s->overwritten += oldest->records;
  xListDel(&oldest->link);
  xListDel(&oldest->producer);
  xListAddHead(&s->spare, &oldest->link);
  --s->count;
}

/* Index just the last block of each producer. Both links live in the
 * block budget. Sharing a shard never makes a writer search old history
 * or open a fresh block merely because another producer ran. */
static struct Block *writable(struct Shard *s, xList *bucket, const xTraceRecord *r,
                              uint32_t required_words) {
  xList *entry;
  xListForEach(entry, bucket) {
    struct Block *b = xContainerOf(entry, struct Block, producer);
    if (b->thread != r->thread_id) continue;
    if ((s->frozen && b->epoch != s->epoch) || b->used > BLOCK_WORDS - required_words ||
        r->timestamp_ns < b->end || r->timestamp_ns - b->begin > UINT32_MAX) {
      if (s->pinned && s->count == s->capacity) return NULL;
      // An older block remains on the history list until eviction.
      xListDel(entry);
      xListInit(entry);
      break;
    }
    if (s->history.prev != &b->link) {
      xListDel(&b->link);
      xListAddTail(&s->history, &b->link);
    }
    return b;
  }

  if (s->pinned) {
    if (s->count == s->capacity) return NULL;
  } else if (s->count == s->limit) {
    evict(s);
  }
  // First touch unused blocks lazily. After thaw, recycle spares first.
  struct Block *b;
  if (xListEmpty(&s->spare)) {
    b = &s->blocks[s->count];
  } else {
    b = xContainerOf(s->spare.next, struct Block, link);
    xListDel(&b->link);
  }
  ++s->count;
  xListAddTail(&s->history, &b->link);
  xListAddHead(bucket, &b->producer);
  b->epoch  = s->epoch;
  b->begin  = r->timestamp_ns;
  b->thread = r->thread_id;
  b->used = b->records = 0;
  b->trace = b->span = 0;
  return b;
}

static uint32_t operation_words(size_t size) {
  return (uint32_t)((size + sizeof(uint64_t) - 1) / sizeof(uint64_t));
}

bool xFlightHistoryWrite(xFlightHistory handle, const xTraceRecord *r) {
  return xFlightHistoryWriteOperation(handle, r, NULL, 0);
}

bool xFlightHistoryWriteOperation(xFlightHistory handle, const xTraceRecord *r,
                                  const char *operation, size_t size) {
  if (!operation || r->kind != xTraceKind_SpanBegin) size = 0;
  if (size > OPERATION_LIMIT) size = OPERATION_LIMIT;
  uint32_t        extra_words = operation_words(size);
  struct History *h           = handle;
  struct Shard   *s           = &h->shards[(r->thread_id - 1) % h->count];
  xSpinLockAcquire(&s->gate);
  if (s->stopped) {
    xSpinLockRelease(&s->gate);
    return false;
  }
  // Consecutive thread IDs spread across shards first, then buckets.
  size_t        bucket = ((r->thread_id - 1) / h->count) % PRODUCER_BUCKETS;
  struct Block *b      = writable(s, &s->producers[bucket], r, MAX_BASE_WORDS + extra_words);
  if (!b) {
    ++s->dropped;
    xSpinLockRelease(&s->gate);
    return false;
  }

  uint32_t  tag   = (uint32_t)r->kind;
  uint64_t *start = b->words + b->used;
  uint64_t *p     = start + 1;
  *p++            = r->subject;
  if (r->value) {
    tag |= HAS_VALUE;
    *p++ = r->value;
  }
  if (r->task_id == r->subject) {
    tag |= SAME_TASK;
  } else if (r->task_id) {
    tag |= HAS_TASK;
    *p++ = r->task_id;
  }
  if (r->trace_id != b->trace) {
    tag |= HAS_TRACE;
    *p++ = b->trace = r->trace_id;
  }
  if (r->span_id != b->span) {
    tag |= HAS_SPAN;
    *p++ = b->span = r->span_id;
  }
  if (size) {
    tag |= (uint32_t)size << OPERATION_SHIFT;
    memcpy(p, operation, size);
    p += extra_words;
  }
  *start = ((uint64_t)tag << 32) | (r->timestamp_ns - b->begin);
  b->used += (uint32_t)(p - start);
  b->end = r->timestamp_ns;
  ++b->records;
  ++s->recorded;
  xSpinLockRelease(&s->gate);
  return true;
}

void xFlightHistoryStop(xFlightHistory handle) {
  struct History *h = handle;
  /* A producer may already have observed the recording mode. Synchronize
   * with each shard before reporting that the final counts are stable. */
  for (size_t i = 0; i < h->count; ++i) {
    struct Shard *s = &h->shards[i];
    xSpinLockAcquire(&s->gate);
    s->stopped = true;
    xSpinLockRelease(&s->gate);
  }
}

void xFlightHistoryStats(xFlightHistory handle, xFlightStats *stats) {
  struct History *h = handle;
  for (size_t i = 0; i < h->count; ++i) {
    struct Shard *s = &h->shards[i];
    xSpinLockAcquire(&s->gate);
    stats->recorded += s->recorded;
    stats->overwritten += s->overwritten;
    stats->dropped += s->dropped;
    xSpinLockRelease(&s->gate);
  }
}

void xFlightHistoryPin(xFlightHistory handle) {
  struct History *h = handle;
  for (size_t i = 0; i < h->count; ++i) {
    struct Shard *s = &h->shards[i];
    xSpinLockAcquire(&s->gate);
    s->pinned = true;
    xSpinLockRelease(&s->gate);
  }
}

void xFlightHistoryFreeze(xFlightHistory handle, xFlightSnapshotInfo *info) {
  struct History *h = handle;
  /* One simultaneous cut. A producer owns at most one gate and releases
   * it before requesting a trigger. No allocation or I/O inside this cut. */
  for (size_t i = 0; i < h->count; ++i)
    xSpinLockAcquire(&h->shards[i].gate);
  uint64_t now = xMonoNs();
  if (!info->end_ns || info->end_ns > now) info->end_ns = now;
  if (info->trigger == xFlightTrigger_Manual) info->trigger_ns = now;
  for (size_t i = 0; i < h->count; ++i) {
    struct Shard *s = &h->shards[i];
    s->pinned       = true;
    s->frozen       = s->count;
    s->sealed       = s->history.prev;
    ++s->epoch;
    info->overwritten += s->overwritten;
    info->dropped += s->dropped;
    xSpinLockRelease(&s->gate);
  }
}

static bool decode(struct Cursor *c) {
  const struct Block *b = c->block;
  if (c->pos >= b->used) return false;
  const uint64_t *p      = b->words + c->pos;
  uint64_t        header = *p++;
  uint32_t        tag    = (uint32_t)(header >> 32);
  xTraceRecord   *r      = &c->event;
  r->kind                = (xTraceKind)(tag & KIND_MASK);
  r->timestamp_ns        = b->begin + (uint32_t)header;
  r->subject             = *p++;
  r->value               = tag & HAS_VALUE ? *p++ : 0;
  r->task_id             = tag & SAME_TASK ? r->subject : (tag & HAS_TASK ? *p++ : 0);
  if (tag & HAS_TRACE) r->trace_id = *p++;
  if (tag & HAS_SPAN) r->span_id = *p++;
  r->thread_id      = b->thread;
  c->operation_pos  = (uint16_t)(p - b->words);
  c->operation_size = (uint16_t)(tag >> OPERATION_SHIFT);
  c->pos            = c->operation_pos + operation_words(c->operation_size);
  return true;
}

static int earlier(const void *left, const void *right) {
  const struct Cursor *a = left, *b = right;
  if (a->event.timestamp_ns != b->event.timestamp_ns)
    return a->event.timestamp_ns < b->event.timestamp_ns ? -1 : 1;
  /* Cursor order follows shard order and then publication order within a shard. */
  return (a > b) - (a < b);
}

static void ignore_index(void *cursor, size_t index) {
  (void)cursor;
  (void)index;
}

static int include_block(struct Snapshot *snap, struct Cursor *c, const struct Block *b,
                         uint64_t since) {
  xFlightSnapshotInfo *info = &snap->info;
  if (b->end < since || b->begin > info->end_ns) return 0;
  c->block         = b;
  uint32_t skipped = 0, start = 0;
  do {
    start = c->pos;
    if (!decode(c)) return 0;
    if (c->event.timestamp_ns >= since) break;
    ++skipped;
  } while (true);
  if (c->event.timestamp_ns > info->end_ns) return 0;

  /* Only a block straddling the end of a delayed capture needs a second scan. */
  uint32_t count = b->records - skipped, end = b->used;
  if (b->end > info->end_ns) {
    struct Cursor tail = *c;
    count              = 1;
    end                = c->pos;
    while (decode(&tail) && tail.event.timestamp_ns <= info->end_ns) {
      ++count;
      end = tail.pos;
    }
  }
  info->records += count;
  info->bytes += (end - start) * sizeof(uint64_t);
  if (c->event.timestamp_ns < info->begin_ns) info->begin_ns = c->event.timestamp_ns;
  return xHeapPush(snap->ready, c) == xErrno_Ok ? 0 : ENOMEM;
}

int xFlightHistoryRead(xFlightHistory handle, uint64_t history_ns, xFlightSnapshotInfo *info,
                       const char *service, xFlightSnapshot *out) {
  struct History *h = handle;
  *out              = NULL;
  size_t total      = 0;
  for (size_t i = 0; i < h->count; ++i)
    total += h->shards[i].frozen;
  if (total > (SIZE_MAX - sizeof(struct Snapshot)) / sizeof(struct Cursor)) return EOVERFLOW;
  struct Snapshot *snap = calloc(1, sizeof(*snap) + total * sizeof(struct Cursor));
  if (!snap) return ENOMEM;
  *out        = snap;
  snap->service = service;
  snap->ready = xHeapCreate(earlier, ignore_index, total);
  if (!snap->ready) return ENOMEM;

  snap->info          = *info;
  snap->info.begin_ns = info->end_ns;
  uint64_t since = history_ns && info->trigger_ns > history_ns ? info->trigger_ns - history_ns : 0;
  size_t   index = 0;
  for (size_t i = 0; i < h->count; ++i) {
    const struct Shard *s = &h->shards[i];
    // A writer can change the last sealed block's next link by appending
    // to the list. Only traverse immutable prev links, in reverse order.
    const xList *link = s->sealed;
    for (size_t j = s->frozen; j; --j, link = link->prev) {
      const struct Block *block = xContainerOf(link, const struct Block, link);
      int                 error = include_block(snap, &snap->cursors[index + j - 1], block, since);
      if (error) return error;
    }
    index += s->frozen;
  }
  *info = snap->info;
  return 0;
}

bool xFlightSnapshotNext(xFlightSnapshot handle, xTraceRecord *record, const char **operation,
                         size_t *size) {
  struct Snapshot *snap = handle;
  if (!snap || !record) return false;
  struct Cursor *c = xHeapPeek(snap->ready);
  if (!c) return false;
  *record = c->event;
  if (operation)
    *operation = c->operation_size ? (const char *)&c->block->words[c->operation_pos] : NULL;
  if (size) *size = c->operation_size;
  if (decode(c) && c->event.timestamp_ns <= snap->info.end_ns)
    xHeapUpdate(snap->ready, 0);
  else
    xHeapPop(snap->ready);
  return true;
}

size_t xFlightSnapshotRead(xFlightSnapshot handle, xTraceRecord *records, size_t capacity) {
  if (!records) return 0;
  size_t n = 0;
  while (n < capacity && xFlightSnapshotNext(handle, &records[n], NULL, NULL))
    ++n;
  return n;
}

xFlightSnapshotInfo xFlightSnapshotGetInfo(xFlightSnapshot handle) {
  struct Snapshot *snap = handle;
  return snap ? snap->info : (xFlightSnapshotInfo){0};
}

const char *xFlightSnapshotService(xFlightSnapshot handle) {
  struct Snapshot *snap = handle;
  return snap ? snap->service : NULL;
}

void xFlightHistoryThaw(xFlightHistory handle, xFlightSnapshot captured) {
  struct Snapshot *snapshot = captured;
  struct History  *h        = handle;
  if (snapshot) {
    xHeapDestroy(snapshot->ready);
    free(snapshot);
  }
  for (size_t i = 0; i < h->count; ++i) {
    struct Shard *s = &h->shards[i];
    xSpinLockAcquire(&s->gate);
    s->pinned = false;
    s->frozen = 0;
    while (s->count > s->limit)
      evict(s);
    xSpinLockRelease(&s->gate);
  }
}

#endif // X_TRACING
