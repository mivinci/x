/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TREE_SET_H
#define XPP_TREE_SET_H

#include <xpp/allocator.h>
#include <xpp/hash.h>
#include <xpp/map_base.h>
#include <xpp/tree_map.h>

namespace xpp {

/// Ordered unique keys with stable references to surviving nodes.
template <class K, class Compare = Less<K>, class Alloc = GlobalAllocator>
class TreeSet : public _::Ordered<_::SetBase<_::TreeStorage<_::SetItem<K>, Compare, Alloc>>> {
  using Base = _::Ordered<_::SetBase<_::TreeStorage<_::SetItem<K>, Compare, Alloc>>>;

public:
  using Base::Base;
};

} // namespace xpp

#endif // XPP_TREE_SET_H
