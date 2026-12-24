/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * atomic.h - Atomic operations
 */

#ifndef XBASE_ATOMIC_H
#define XBASE_ATOMIC_H

/* ──────────── Memory order constants ──────────── */

#define xAtomicRelaxed 0
#define xAtomicConsume 1
#define xAtomicAcquire 2
#define xAtomicRelease 3
#define xAtomicAcqRel  4
#define xAtomicSeqCst  5

/* ──────────── GCC / Clang: use __atomic builtins ──────────── */

#if defined(__GNUC__) || defined(__clang__)

/* Remap order constants to GCC built-in constants at usage sites. */
#define _XAO(o)                               \
  ((o) == xAtomicRelaxed   ? __ATOMIC_RELAXED \
   : (o) == xAtomicConsume ? __ATOMIC_CONSUME \
   : (o) == xAtomicAcquire ? __ATOMIC_ACQUIRE \
   : (o) == xAtomicRelease ? __ATOMIC_RELEASE \
   : (o) == xAtomicAcqRel  ? __ATOMIC_ACQ_REL \
                           : __ATOMIC_SEQ_CST)

#define xAtomicLoad(p, o)            __atomic_load_n(p, _XAO(o))
#define xAtomicStore(p, v, o)        __atomic_store_n(p, v, _XAO(o))
#define xAtomicXchg(p, v, o)         __atomic_exchange_n(p, v, _XAO(o))
#define xAtomicCasWeak(p, e, d, o)   xAtomicCas(p, e, d, true, o)
#define xAtomicCasStrong(p, e, d, o) xAtomicCas(p, e, d, false, o)
#define xAtomicCas(p, e, d, w, o)    __atomic_compare_exchange_n(p, e, d, w, _XAO(o), __ATOMIC_RELAXED)

#define xAtomicAdd(p, v, o)      __atomic_add_fetch(p, v, _XAO(o))
#define xAtomicSub(p, v, o)      __atomic_sub_fetch(p, v, _XAO(o))
#define xAtomicAnd(p, v, o)      __atomic_and_fetch(p, v, _XAO(o))
#define xAtomicOr(p, v, o)       __atomic_or_fetch(p, v, _XAO(o))
#define xAtomicXor(p, v, o)      __atomic_xor_fetch(p, v, _XAO(o))
#define xAtomicNand(p, v, o)     __atomic_nand_fetch(p, v, _XAO(o))
#define xAtomicFetchAdd(p, v, o) __atomic_fetch_add(p, v, _XAO(o))
#define xAtomicFetchSub(p, v, o) __atomic_fetch_sub(p, v, _XAO(o))
#define xAtomicFetchAnd(p, v, o) __atomic_fetch_and(p, v, _XAO(o))
#define xAtomicFetchOr(p, v, o)  __atomic_fetch_or(p, v, _XAO(o))
#define xAtomicFetchXor(p, v, o) __atomic_fetch_xor(p, v, _XAO(o))

/* Pointer-sized variants (same as the non-Ptr versions on GCC/Clang). */
#define xAtomicXchgPtr(p, v, o)         xAtomicXchg(p, v, o)
#define xAtomicCasPtrWeak(p, e, d, o)   xAtomicCasWeak(p, e, d, o)
#define xAtomicCasPtrStrong(p, e, d, o) xAtomicCasStrong(p, e, d, o)

/* ──────────── MSVC: use Interlocked* + acquire loads ──────────── */

#elif defined(_MSC_VER)

#include <intrin.h>
#include <stdint.h>
#ifdef __cplusplus
#include <string.h>
#endif

/*
 * Stores and read-modify-write operations use fully fenced Interlocked
 * intrinsics. Load aligned words without writing back to a potentially
 * read-only page. Volatile forces a fresh read on each spin iteration;
 * the barrier also supplies acquire ordering with /volatile:iso.
 *
 * Pointers passed to these macros must point to naturally-aligned
 * LONG (32-bit) or __int64 (64-bit) values.
 */

static inline uint64_t _xAtomicLoadBits(const volatile void *p, size_t size) {
#if defined(_M_IX86) || defined(_M_ARM)
  if (size == 8) return (uint64_t)_InterlockedCompareExchange64((volatile __int64 *)p, 0, 0);
#endif
  uint64_t bits = size == 4 ? *(const volatile uint32_t *)p : *(const volatile uint64_t *)p;
#if defined(_M_ARM64) || defined(_M_ARM)
  __dmb(0xB); /* inner shareable */
#else
  _ReadWriteBarrier();
#endif
  return bits;
}

/* Reject unsupported widths at compile time instead of accessing adjacent fields. */
#define _X_ATOMIC_SIZE(p) \
  (sizeof(*(p)) + 0 * sizeof(char[(sizeof(*(p)) == 4 || sizeof(*(p)) == 8) ? 1 : -1]))

/* Preserve the type of integer flags, uintptr_t and MPSC links on both
 * Win32 and Win64. The controlling expression of _Generic is unevaluated. */
#ifdef __cplusplus
template <typename T> static inline T _xAtomicLoad(const volatile T *p) {
  uint64_t bits = _xAtomicLoadBits(p, _X_ATOMIC_SIZE(p));
  T        value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}
#define xAtomicLoad(p, o) _xAtomicLoad(p)
#else
#define _X_LOAD_BITS(p) _xAtomicLoadBits((p), _X_ATOMIC_SIZE(p))
#define xAtomicLoad(p, o)                          \
  _Generic(*(p),                                   \
    int: (int)_X_LOAD_BITS(p),                     \
    unsigned: (unsigned)_X_LOAD_BITS(p),           \
    long: (long)_X_LOAD_BITS(p),                   \
    unsigned long: (unsigned long)_X_LOAD_BITS(p), \
    __int64: (__int64)_X_LOAD_BITS(p),             \
    unsigned __int64: _X_LOAD_BITS(p),             \
    default: (void *)(uintptr_t)_X_LOAD_BITS(p))
#endif

static inline void _xInterlockedStore(volatile void *p, uint64_t bits, size_t size) {
  if (size == 4) {
    _InterlockedExchange((volatile long *)p, (long)bits);
    return;
  }
#ifdef _M_IX86
  volatile __int64 *dst      = (volatile __int64 *)p;
  __int64           expected = _InterlockedCompareExchange64(dst, 0, 0);
  for (;;) {
    __int64 old = _InterlockedCompareExchange64(dst, (__int64)bits, expected);
    if (old == expected) return;
    expected = old;
  }
#else
  _InterlockedExchange64((volatile __int64 *)p, (__int64)bits);
#endif
}
#define xAtomicStore(p, v, o)        _xInterlockedStore((p), (uint64_t)(v), _X_ATOMIC_SIZE(p))

static inline long _xInterlockedXchg(volatile long *p, long v) {
  return _InterlockedExchange(p, v);
}
#define xAtomicXchg(p, v, o)         _xInterlockedXchg((volatile long *)(p), (long)(v))

static inline long _xInterlockedCas(volatile long *p, long *e, long d) {
  long comparand = *e;
  long old       = _InterlockedCompareExchange(p, d, comparand);
  if (old != comparand) {
    *e = old;
    return 0;
  }
  return 1;
}
#define xAtomicCasWeak(p, e, d, o)   _xInterlockedCas((volatile long *)(p), (long *)(e), (long)(d))
#define xAtomicCasStrong(p, e, d, o) _xInterlockedCas((volatile long *)(p), (long *)(e), (long)(d))
#define xAtomicCas(p, e, d, w, o)    _xInterlockedCas((volatile long *)(p), (long *)(e), (long)(d))

static inline long _xInterlockedAdd(volatile long *p, long v) {
  return _InterlockedExchangeAdd(p, v) + v;
}
#define xAtomicAdd(p, v, o)          _xInterlockedAdd((volatile long *)(p), (long)(v))

static inline long _xInterlockedSub(volatile long *p, long v) {
  return _InterlockedExchangeAdd(p, -(long)(v)) - v;
}
#define xAtomicSub(p, v, o)          _xInterlockedSub((volatile long *)(p), (long)(v))

static inline long _xInterlockedAnd(volatile long *p, long v) {
  return _InterlockedAnd(p, v) & v;
}
#define xAtomicAnd(p, v, o)          _xInterlockedAnd((volatile long *)(p), (long)(v))

static inline long _xInterlockedOr(volatile long *p, long v) {
  return _InterlockedOr(p, v) | v;
}
#define xAtomicOr(p, v, o)           _xInterlockedOr((volatile long *)(p), (long)(v))

static inline long _xInterlockedXor(volatile long *p, long v) {
  return _InterlockedXor(p, v) ^ v;
}
#define xAtomicXor(p, v, o)          _xInterlockedXor((volatile long *)(p), (long)(v))

/* NAND: ~(old & v).  Interlocked NAND not available on Win7, compose it. */
static inline long _xInterlockedNand(volatile long *p, long v) {
  long old, next;
  do {
    old  = *p;
    next = ~(old & v);
  } while (_InterlockedCompareExchange(p, next, old) != old);
  return ~next;
}
#define xAtomicNand(p, v, o)         _xInterlockedNand((volatile long *)(p), (long)(v))

#define xAtomicFetchAdd(p, v, o) _InterlockedExchangeAdd((volatile long *)(p), (long)(v))
#define xAtomicFetchSub(p, v, o) _InterlockedExchangeAdd((volatile long *)(p), -(long)(v))
#define xAtomicFetchAnd(p, v, o) _InterlockedAnd((volatile long *)(p), (long)(v))
#define xAtomicFetchOr(p, v, o)  _InterlockedOr((volatile long *)(p), (long)(v))
#define xAtomicFetchXor(p, v, o) _InterlockedXor((volatile long *)(p), (long)(v))

/* ──────── Pointer-sized atomics (for void*, struct*, etc.) ──────── */

static inline void *_xInterlockedXchgPtr(void *volatile *p, void *v) {
  return _InterlockedExchangePointer(p, v);
}
#define xAtomicXchgPtr(p, v, o)  _xInterlockedXchgPtr((void *volatile *)(p), (void *)(v))

static inline int _xInterlockedCasPtr(void *volatile *p, void **e, void *d) {
  void *comparand = *e;
  void *old       = _InterlockedCompareExchangePointer(p, d, comparand);
  if (old != comparand) {
    *e = old;
    return 0;
  }
  return 1;
}
#define xAtomicCasPtrWeak(p, e, d, o) \
  _xInterlockedCasPtr((void *volatile *)(p), (void **)(e), (void *)(d))
#define xAtomicCasPtrStrong(p, e, d, o) \
  _xInterlockedCasPtr((void *volatile *)(p), (void **)(e), (void *)(d))

#else
#error "Unsupported compiler for xbase atomic operations"
#endif

#endif // XBASE_ATOMIC_H
