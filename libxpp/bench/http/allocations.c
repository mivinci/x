/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * Optional counters for separate allocation runs. Linux uses --wrap (see README.md).
 * On macOS build with cc -std=c99 -O2 -dynamiclib allocations.c -o allocations.dylib
 * and pass the dylib to tracing.py --alloc-dylib.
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

#ifdef __APPLE__
// dyld leaves calls from the interposing image bound to the original functions.
#define __real_malloc         malloc
#define __real_calloc         calloc
#define __real_realloc        realloc
#define __real_aligned_alloc  aligned_alloc
#define __real_posix_memalign posix_memalign
#else
extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);
extern void *__real_aligned_alloc(size_t, size_t);
extern int   __real_posix_memalign(void **, size_t, size_t);
#endif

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

#ifdef __APPLE__
__attribute__((used, section("__DATA,__interpose"))) static const struct {
  const void *replacement;
  const void *original;
} interpose[] = {
  {__wrap_malloc, malloc},
  {__wrap_calloc, calloc},
  {__wrap_realloc, realloc},
  {__wrap_aligned_alloc, aligned_alloc},
  {__wrap_posix_memalign, posix_memalign},
};
#endif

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
