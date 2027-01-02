/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RANDOM_INDEX_H
#define XPP_RANDOM_INDEX_H

#include <cstddef>
#include <cstdint>

namespace xpp {
namespace _ {

// SplitMix64 for reproducible permutations. Discard the short initial range so that
// every index has exactly the same number of possible draws.
inline size_t select_index(uint64_t &seed, size_t count) {
  const uint64_t threshold = (uint64_t{0} - count) % count;
  uint64_t       draw;
  do {
    seed += UINT64_C(0x9e3779b97f4a7c15);
    draw = seed;
    draw = (draw ^ (draw >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    draw = (draw ^ (draw >> 27)) * UINT64_C(0x94d049bb133111eb);
    draw ^= draw >> 31;
  } while (draw < threshold);
  return static_cast<size_t>(draw % count);
}

} // namespace _
} // namespace xpp

#endif // XPP_RANDOM_INDEX_H
