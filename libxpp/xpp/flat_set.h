/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_FLAT_SET_H
#define XPP_FLAT_SET_H

#include <xpp/allocator.h>
#include <xpp/flat_map.h>
#include <xpp/hash.h>
#include <xpp/map_base.h>

namespace xpp {

/// Sorted unique keys in a single Vec. Insertion and erasure move the suffix.
template <class K, class Compare = Less<K>, class Alloc = GlobalAllocator>
class FlatSet : public _::Ordered<_::SetBase<_::SortedTable<_::SetItem<K>, Compare, Alloc>>> {
  using Base = _::Ordered<_::SetBase<_::SortedTable<_::SetItem<K>, Compare, Alloc>>>;

public:
  using Base::Base;
  using Base::capacity;
  using Base::reserve;
  using Base::try_reserve;
};

} // namespace xpp

#endif // XPP_FLAT_SET_H
