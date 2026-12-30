/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_FLAT_MAP_H
#define XPP_FLAT_MAP_H

#include <cstddef>
#include <cstring>
#include <type_traits>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/compressed_pair.h>
#include <xpp/hash.h>
#include <xpp/map_base.h>
#include <xpp/pair.h>
#include <xpp/result.h>
#include <xpp/vec.h>

namespace xpp {
namespace _ {

template <class Element, class Compare, class Alloc> class SortedTable {
public:
  using Item     = Element;
  using Position = size_t;

  SortedTable() = default;
  explicit SortedTable(Alloc alloc) : SortedTable(Compare{}, std::move(alloc)) {}
  explicit SortedTable(Compare compare, Alloc alloc = Alloc{})
      : m_data(Vec<Item, Alloc>(std::move(alloc)), std::move(compare)) {}
  explicit SortedTable(size_t capacity, Alloc alloc = Alloc{})
      : m_data(Vec<Item, Alloc>(capacity, std::move(alloc)), Compare{}) {}

  const Compare &less() const noexcept {
    return m_data.second();
  }
  Alloc &allocator() noexcept {
    return entries().allocator();
  }
  const Alloc &allocator() const noexcept {
    return entries().allocator();
  }

  size_t len() const noexcept {
    return entries().len();
  }
  size_t capacity() const noexcept {
    return entries().capacity();
  }
  void clear() noexcept {
    entries().clear();
  }
  Result<void, AllocError> try_reserve(size_t additional) {
    return entries().try_reserve(additional);
  }

  Position begin_pos() const noexcept {
    return 0;
  }
  Position end_pos() const noexcept {
    return len();
  }
  Position last_pos() const noexcept {
    return len() - 1;
  }
  Position next(Position pos) const noexcept {
    return pos + 1;
  }
  Item &item(Position pos) noexcept {
    return entries()[pos];
  }
  const Item &item(Position pos) const noexcept {
    return entries()[pos];
  }

  template <class Q> Position lower_pos(const Q &key) const {
    return partition([&](const Item &item) { return less()(item.key, key); });
  }
  template <class Q> Position upper_pos(const Q &key) const {
    return partition([&](const Item &item) { return !less()(key, item.key); });
  }
  template <class Q> Position locate(const Q &key) const {
    const auto pos = lower_pos(key);
    return pos != len() && !less()(key, item(pos).key) ? pos : end_pos();
  }

  template <class K, class... Args> Pair<Item *, bool> place(K &&key, Args &&...args) {
    const auto pos = lower_pos(key);
    if (pos != len() && !less()(key, item(pos).key)) return {&item(pos), false};

    // Finish all fallible construction before shifting the suffix. Vec
    // rebinds a borrowed tail across growth and publishes it only on success.
    const size_t old_len = len();
    Item         incoming(std::forward<K>(key), std::forward<Args>(args)...);
    if (pos == old_len) {
      if (!entries().try_push(std::move(incoming))) return {nullptr, false};
    } else {
      if (!entries().try_push(static_cast<typename Transfer::Source>(item(old_len - 1))))
        return {nullptr, false};
      auto *data = entries().data();
      shift(data + pos + 1, data + pos, old_len - 1 - pos);
      Transfer::replace(data[pos], incoming);
    }
    return {&item(pos), true};
  }

  void erase(Position pos) noexcept {
    auto      *data = entries().data();
    const auto last = last_pos();
    shift(data + pos, data + pos + 1, last - pos);
    entries().truncate(last);
  }

private:
  using Transfer = MapTransfer<Item>;
  static_assert(std::is_constructible<Item, typename Transfer::Source>::value,
                "FlatMap and FlatSet require a copyable or nothrow movable entry with exceptions");

  // Adjacent runs overlap. Owners must move in the direction that preserves
  // every unread source, while plain entries can move in a single block.
  static void shift(Item *dest, Item *source, size_t count) noexcept {
    if (!count) return;
    if (std::is_trivially_copyable<Item>::value && std::is_trivially_move_assignable<Item>::value) {
      std::memmove(static_cast<void *>(dest), source, count * sizeof(Item));
    } else if (dest < source) {
      for (size_t i = 0; i < count; ++i)
        Transfer::replace(dest[i], source[i]);
    } else {
      while (count) {
        --count;
        Transfer::replace(dest[count], source[count]);
      }
    }
  }

  template <class Before> Position partition(Before before) const {
    size_t first = 0;
    size_t last  = len();
    while (first < last) {
      const size_t middle = first + (last - first) / 2;
      if (before(item(middle)))
        first = middle + 1;
      else
        last = middle;
    }
    return first;
  }

  Vec<Item, Alloc> &entries() noexcept {
    return m_data.first();
  }
  const Vec<Item, Alloc> &entries() const noexcept {
    return m_data.first();
  }
  CompressedPair<Vec<Item, Alloc>, Compare> m_data;
};

} // namespace _

/// Contiguous unique entries sorted by key. Binary search is logarithmic,
/// insertion and removal move the suffix. Growth invalidates all references.
/// With exceptions enabled, FlatMap and FlatSet entries need a nonthrowing
/// move or copy constructor, or a copy constructor and nonthrowing move assignment.
template <class K, class V, class Compare = Less<K>, class Alloc = GlobalAllocator>
class FlatMap : public _::Ordered<_::MapBase<_::SortedTable<_::MapItem<K, V>, Compare, Alloc>>> {
  using Base = _::Ordered<_::MapBase<_::SortedTable<_::MapItem<K, V>, Compare, Alloc>>>;

public:
  using Base::Base;
  using Base::capacity;
  using Base::reserve;
  using Base::try_reserve;
};

} // namespace xpp

#endif // XPP_FLAT_MAP_H
