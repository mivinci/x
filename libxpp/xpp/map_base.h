/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_MAP_BASE_H
#define XPP_MAP_BASE_H

#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/compiler.h>
#include <xpp/option.h>
#include <xpp/pair.h>
#include <xpp/panic.h>
#include <xpp/result.h>

namespace xpp {
namespace _ {

// Store mutable keys for relocation, but only lend const keys to callers.
template <class K, class V> struct MapItem {
  using key_type    = K;
  using mapped_type = V;

  K key;
  V value;

  MapItem(K &&k, V &&v) noexcept(std::is_nothrow_move_constructible<K>::value &&
                                 std::is_nothrow_move_constructible<V>::value)
      : key(std::move(k)), value(std::move(v)) {}

  Pair<const K &, V &> view() noexcept {
    return {key, value};
  }
  Pair<const K &, const V &> view() const noexcept {
    return {key, value};
  }
};

template <class K> struct SetItem {
  using key_type = K;
  K key;

  explicit SetItem(K &&k) noexcept(std::is_nothrow_move_constructible<K>::value)
      : key(std::move(k)) {}

  const K &view() const noexcept {
    return key;
  }
};

// Replacing a moved-out value and shifting a sorted suffix both overwrite
// live objects. A type with immutable members may support construction only.
template <class T> struct MapTransfer {
  using Source =
    typename std::conditional<XPP_HAS_EXCEPTIONS && !std::is_nothrow_move_constructible<T>::value,
                              const T &, T &&>::type;
  using CanAssign =
    typename std::conditional<XPP_HAS_EXCEPTIONS, std::is_nothrow_move_assignable<T>,
                              std::is_move_assignable<T>>::type;

  static void replace(T &dest, T &source) noexcept {
    replace(dest, source, CanAssign{});
  }

private:
  static void replace(T &dest, T &source, std::true_type) noexcept {
    dest = std::move(source);
  }

  static void replace(T &dest, T &source, std::false_type) noexcept {
    static_assert(!XPP_HAS_EXCEPTIONS || std::is_nothrow_constructible<T, Source>::value,
                  "replacement requires nonthrowing assignment or construction");
    dest.~T();
    ::new (std::addressof(dest)) T(static_cast<Source>(source));
  }
};

// A map iterator returns a pair of references. Keep that pair alive through
// the full expression for it->first and it->second.
template <class Ref> struct MapArrow {
  Ref                                              ref;
  const typename std::remove_reference<Ref>::type *operator->() const {
    return std::addressof(ref);
  }
};

template <class Table> class MapIterator {
  using Position = typename Table::Position;
  Table   *m_table;
  Position m_pos;

public:
  using reference = decltype(std::declval<Table &>().item(std::declval<Position>()).view());

  MapIterator(Table &table, Position pos) : m_table(&table), m_pos(pos) {}

  reference operator*() const {
    return m_table->item(m_pos).view();
  }
  MapArrow<reference> operator->() const {
    return {**this};
  }

  MapIterator &operator++() {
    m_pos = m_table->next(m_pos);
    return *this;
  }
  MapIterator operator++(int) {
    auto old = *this;
    ++*this;
    return old;
  }
  bool operator==(const MapIterator &other) const {
    return m_table == other.m_table && m_pos == other.m_pos;
  }
  bool operator!=(const MapIterator &other) const {
    return !(*this == other);
  }
};

template <class Table> class Keyed : protected Table {
public:
  using Table::allocator;
  using Table::clear;
  using Table::len;
  using Table::Table;
  using key_type       = typename Table::Item::key_type;
  using iterator       = MapIterator<Table>;
  using const_iterator = MapIterator<const Table>;

  size_t size() const noexcept {
    return len();
  }
  bool empty() const noexcept {
    return len() == 0;
  }

  template <class Q> bool contains(const Q &key) const {
    return this->locate(key) != this->end_pos();
  }
  template <class Q> iterator find(const Q &key) {
    return {*this, this->locate(key)};
  }
  template <class Q> const_iterator find(const Q &key) const {
    return {*this, this->locate(key)};
  }

  iterator begin() noexcept {
    return {*this, this->begin_pos()};
  }
  iterator end() noexcept {
    return {*this, this->end_pos()};
  }
  const_iterator begin() const noexcept {
    return {*this, this->begin_pos()};
  }
  const_iterator end() const noexcept {
    return {*this, this->end_pos()};
  }

protected:
  void reserve(size_t additional) {
    auto result = this->try_reserve(additional);
    XPP_ASSERT(result.is_ok(), "reserve: allocation failed");
  }
};

// place() searches first, then takes ownership of its arguments only on
// insertion. A null pointer signals allocation failure, false a duplicate.
template <class Table> class MapBase : public Keyed<Table> {
  using K = typename Table::Item::key_type;
  using V = typename Table::Item::mapped_type;

public:
  using Keyed<Table>::Keyed;
  using mapped_type = V;

  template <class Q> Option<V &> get(const Q &key) & {
    const auto pos = this->locate(key);
    if (pos == this->end_pos()) return none;
    return this->item(pos).value;
  }
  template <class Q> Option<const V &> get(const Q &key) const & {
    const auto pos = this->locate(key);
    if (pos == this->end_pos()) return none;
    return this->item(pos).value;
  }
  template <class Q> Option<const V &> get(const Q &key) const && = delete;

  /// Insert or replace the value. An equivalent key keeps its original identity.
  Result<Option<V>, AllocError> try_insert(K key, V value) {
    auto result = this->place(std::move(key), std::move(value));
    if (!result.first) return err(AllocError{});
    if (result.second) return ok(Option<V>{});
    auto     &current = result.first->value;
    Option<V> old(std::move_if_noexcept(current));
    MapTransfer<V>::replace(current, value);
    return ok(std::move(old));
  }

  Option<V> insert(K key, V value) {
    auto result = try_insert(std::move(key), std::move(value));
    XPP_ASSERT(result.is_ok(), "insert: allocation failed");
    return std::move(*result);
  }

  template <class Q> Option<V> remove(const Q &key) {
    const auto pos = this->locate(key);
    if (pos == this->end_pos()) return none;
    Option<V> old(std::move_if_noexcept(this->item(pos).value));
    this->erase(pos);
    return old;
  }

  struct Insertion {
    V   &value;
    bool inserted;
  };

  /// The entry borrows this map. Defer the search until or_insert so it
  /// never retains a slot across a change in capacity.
  class Entry {
    MapBase &m_map;
    K        m_key;

  public:
    Entry(MapBase &map, K &&key) : m_map(map), m_key(std::move(key)) {}
    /// Return the stored value and whether this call inserted it. A
    /// duplicate leaves the original key and value in place.
    Result<Insertion, AllocError> try_or_insert(V value) && {
      auto result = m_map.place(std::move(m_key), std::move(value));
      if (!result.first) return err(AllocError{});
      return ok(Insertion{result.first->value, result.second});
    }
    V &or_insert(V value) && {
      auto result = std::move(*this).try_or_insert(std::move(value));
      XPP_ASSERT(result.is_ok(), "or_insert: allocation failed");
      return result->value;
    }
  };

  Entry entry(K key) & {
    return Entry(*this, std::move(key));
  }
};

template <class Table> class SetBase : public Keyed<Table> {
  using K = typename Table::Item::key_type;

public:
  using Keyed<Table>::Keyed;

  /// Return true only for a new key. A duplicate requires no allocation.
  Result<bool, AllocError> try_insert(K key) {
    auto result = this->place(std::move(key));
    if (!result.first) return err(AllocError{});
    return ok(result.second);
  }
  bool insert(K key) {
    auto result = try_insert(std::move(key));
    XPP_ASSERT(result.is_ok(), "insert: allocation failed");
    return *result;
  }
  template <class Q> bool remove(const Q &key) {
    const auto pos = this->locate(key);
    if (pos == this->end_pos()) return false;
    this->erase(pos);
    return true;
  }
};

template <class Iter> struct MapRange {
  Iter start;
  Iter stop;
  Iter begin() const {
    return start;
  }
  Iter end() const {
    return stop;
  }
};

template <class Base> class Ordered : public Base {
  using Iter       = typename Base::iterator;
  using ConstIter  = typename Base::const_iterator;
  using First      = Option<typename Iter::reference>;
  using ConstFirst = Option<typename ConstIter::reference>;

public:
  using Base::Base;

  First first() & {
    if (this->empty()) return none;
    return *this->begin();
  }
  ConstFirst first() const & {
    if (this->empty()) return none;
    return *this->begin();
  }
  First last() & {
    if (this->empty()) return none;
    return this->item(this->last_pos()).view();
  }
  ConstFirst last() const & {
    if (this->empty()) return none;
    return this->item(this->last_pos()).view();
  }
  ConstFirst first() const && = delete;
  ConstFirst last() const  && = delete;

  template <class Q> Iter lower_bound(const Q &key) {
    return {*this, this->lower_pos(key)};
  }
  template <class Q> ConstIter lower_bound(const Q &key) const {
    return {*this, this->lower_pos(key)};
  }
  template <class Q> Iter upper_bound(const Q &key) {
    return {*this, this->upper_pos(key)};
  }
  template <class Q> ConstIter upper_bound(const Q &key) const {
    return {*this, this->upper_pos(key)};
  }

  /// Borrow entries in [start, stop), in comparator order. Reversed bounds
  /// yield an empty range.
  template <class A, class B> MapRange<Iter> range(const A &start, const B &stop) & {
    auto first = lower_bound(start);
    return {first, this->less()(start, stop) ? lower_bound(stop) : first};
  }
  template <class A, class B> MapRange<ConstIter> range(const A &start, const B &stop) const & {
    auto first = lower_bound(start);
    return {first, this->less()(start, stop) ? lower_bound(stop) : first};
  }
  template <class A, class B> MapRange<ConstIter> range(const A &, const B &) const && = delete;
};

} // namespace _
} // namespace xpp

#endif // XPP_MAP_BASE_H
