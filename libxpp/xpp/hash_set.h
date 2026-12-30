/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_HASH_SET_H
#define XPP_HASH_SET_H

#include <xpp/allocator.h>
#include <xpp/hash.h>
#include <xpp/hash_map.h>
#include <xpp/map_base.h>

namespace xpp {

/// Unique keys stored inline in the same open-addressed table as HashMap.
/// Iterators lend immutable keys and are invalidated by rehashing.
template <class K, class Hash = DefaultHash<K>, class Eq = Equal<K>, class Alloc = GlobalAllocator>
class HashSet : public _::SetBase<_::HashTable<_::SetItem<K>, Hash, Eq, Alloc>> {
  using Base = _::SetBase<_::HashTable<_::SetItem<K>, Hash, Eq, Alloc>>;

public:
  using Base::Base;
  using Base::capacity;
  using Base::reserve;
  using Base::try_reserve;
};

} // namespace xpp

#endif // XPP_HASH_SET_H
