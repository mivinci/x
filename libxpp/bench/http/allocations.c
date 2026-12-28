/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * Optional link-time counters for the Linux allocation runs. The normal
 * throughput binaries do not link this file. See README.md for --wrap.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static uint64_t allocations;
static uint64_t bytes;

static void count(size_t size) {
  __atomic_fetch_add(&allocations, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add(&bytes, size, __ATOMIC_RELAXED);
}

extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);
extern void *__real_aligned_alloc(size_t, size_t);
extern int   __real_posix_memalign(void **, size_t, size_t);

void *__wrap_malloc(size_t size) {
  void *p = __real_malloc(size);
  if (p) count(size);
  return p;
}

void *__wrap_calloc(size_t n, size_t size) {
  void *p = __real_calloc(n, size);
  if (p) count(n * size);
  return p;
}

void *__wrap_realloc(void *old, size_t size) {
  void *p = __real_realloc(old, size);
  if (p) count(size);
  return p;
}

void *__wrap_aligned_alloc(size_t alignment, size_t size) {
  void *p = __real_aligned_alloc(alignment, size);
  if (p) count(size);
  return p;
}

int __wrap_posix_memalign(void **ptr, size_t alignment, size_t size) {
  int rc = __real_posix_memalign(ptr, alignment, size);
  if (!rc) count(size);
  return rc;
}

__attribute__((destructor)) static void report(void) {
  const char *path = getenv("XPP_BENCH_ALLOC_LOG");
  if (!path) return;
  uint64_t calls = __atomic_load_n(&allocations, __ATOMIC_RELAXED);
  uint64_t total = __atomic_load_n(&bytes, __ATOMIC_RELAXED);
  FILE    *out   = fopen(path, "w");
  if (!out) return;
  fprintf(out, "%" PRIu64 " %" PRIu64 "\n", calls, total);
  fclose(out);
}
