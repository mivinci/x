/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_HASH_MAP_H
#define XPP_HASH_MAP_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/compiler.h>
#include <xpp/hash.h>
#include <xpp/map_base.h>
#include <xpp/own.h>
#include <xpp/pair.h>
#include <xpp/panic.h>
#include <xpp/result.h>
#include <xpp/tuple.h>

namespace xpp {
namespace _ {

template <class Element, class Hash, class Eq, class Alloc> class HashTable {
public:
  using Item     = Element;
  using Position = size_t;

  HashTable() = default;
  explicit HashTable(Alloc alloc) : HashTable(Hash{}, Eq{}, std::move(alloc)) {}
  explicit HashTable(Hash hash, Eq eq = Eq{}, Alloc alloc = Alloc{})
      : m_policies(std::move(hash), std::move(eq), std::move(alloc)) {}
  explicit HashTable(size_t capacity, Alloc alloc = Alloc{}) : HashTable(std::move(alloc)) {
    auto result = try_reserve(capacity);
    XPP_ASSERT(result.is_ok(), "hash table: allocation failed");
  }

  HashTable(const HashTable &other) : HashTable(other.hash(), other.equal(), other.allocator()) {
    auto result = try_reserve(other.len());
    XPP_ASSERT(result.is_ok(), "hash table copy: allocation failed");
    for (auto pos = other.begin_pos(); pos != other.end_pos(); pos = other.next(pos)) {
      const auto &item = other.item(pos);
      m_slots.add(hash()(item.key), item);
    }
  }

  HashTable(HashTable &&other) noexcept(std::is_nothrow_move_constructible<Policies>::value)
      : m_policies(std::move(other.m_policies)), m_slots(other.m_slots) {
    other.m_slots = {};
  }
  HashTable &operator=(const HashTable &other) {
    if (this != &other) *this = HashTable(other);
    return *this;
  }
  HashTable &
  operator=(HashTable &&other) noexcept(std::is_nothrow_move_assignable<Policies>::value) {
    if (this != &other) {
      m_slots.release(allocator());
      m_policies    = std::move(other.m_policies);
      m_slots       = other.m_slots;
      other.m_slots = {};
    }
    return *this;
  }
  ~HashTable() {
    m_slots.release(allocator());
  }

  Alloc &allocator() noexcept {
    return xpp::get<2>(m_policies);
  }
  const Alloc &allocator() const noexcept {
    return xpp::get<2>(m_policies);
  }
  size_t len() const noexcept {
    return m_slots.used;
  }
  size_t capacity() const noexcept {
    return limit(m_slots.count);
  }

  void clear() noexcept {
    if (!m_slots.count) return;
    m_slots.destroy_items();
    std::memset(m_slots.control(), kEmpty, m_slots.count);
    m_slots.used    = 0;
    m_slots.deleted = 0;
  }

  Position begin_pos() const noexcept {
    return occupied_from(0);
  }
  Position end_pos() const noexcept {
    return m_slots.count;
  }
  Position next(Position pos) const noexcept {
    return occupied_from(pos + 1);
  }
  Item &item(Position pos) {
    return m_slots.items[pos];
  }
  const Item &item(Position pos) const {
    return m_slots.items[pos];
  }

  template <class Q> Position locate(const Q &key) const {
    if (!len()) return end_pos();
    return probe<false>(key, hash()(key));
  }

  /// Reserve space for additional distinct keys. A rebuild also removes
  /// deleted slots, so at least one empty slot always terminates a probe.
  Result<void, AllocError> try_reserve(size_t additional) {
    if (additional <= capacity() - len() - m_slots.deleted) return ok;
    if (additional > SIZE_MAX - len()) return err(AllocError{});
    const size_t needed = len() + additional;
    size_t       count  = m_slots.count ? m_slots.count : 8;
    // At high occupancy, grow rather than cleaning a handful of deleted
    // slots on every other insertion.
    if (m_slots.deleted && needed > count / 2) count *= 2;
    while (limit(count) < needed) {
      if (count > SIZE_MAX / 2) return err(AllocError{});
      count *= 2;
    }
    if (count > SIZE_MAX / (sizeof(Item) + 1)) return err(AllocError{});
    auto block = allocator().allocate(layout(count));
    if (!block) return err(AllocError{});

    // The replacement owns only fully constructed entries. Keep the old
    // table intact until all allocations and potentially throwing copies finish.
    struct Pending {
      Alloc &alloc;
      Slots  slots;
      ~Pending() {
        slots.release(alloc);
      }
    } pending{allocator(), {}};
    Slots &fresh = pending.slots;
    fresh.items  = reinterpret_cast<Item *>(block->data());
    fresh.count  = count;
    std::memset(fresh.control(), kEmpty, count);
#if XPP_HAS_EXCEPTIONS
    static_assert(std::is_nothrow_move_constructible<Item>::value ||
                    std::is_copy_constructible<Item>::value,
                  "rehash requires a nonthrowing move or a copyable entry");
    // Moving even one key changes the original table. Finish custom hashes
    // that can throw before transferring any ownership to the new slots.
    using Key = typename Item::key_type;
    if (len() && !noexcept(hash()(std::declval<const Key &>()))) {
      if (len() > SIZE_MAX / sizeof(uint64_t)) return err(AllocError{});
      const Layout scratch = Layout::array(len() * sizeof(uint64_t), alignof(uint64_t));
      auto         codes   = allocator().allocate(scratch);
      if (!codes) return err(AllocError{});
      auto   storage = own_block(allocator(), codes->data(), scratch);
      auto  *data    = static_cast<uint64_t *>(storage.get());
      size_t index   = 0;
      for (auto pos = begin_pos(); pos != end_pos(); pos = next(pos))
        ::new (data + index++) uint64_t(hash()(item(pos).key));
      relocate(fresh, data);
    } else
#endif
    {
      relocate(fresh, nullptr);
    }
    std::swap(m_slots, fresh);
    return ok;
  }

  template <class K, class... Args> Pair<Item *, bool> place(K &&key, Args &&...args) {
    const uint64_t code = hash()(key);
    size_t         pos  = m_slots.count ? probe<true>(key, code) : end_pos();
    if (pos != end_pos() && m_slots.control()[pos] < kEmpty) return {&item(pos), false};
    if (!m_slots.count ||
        (m_slots.control()[pos] == kEmpty && len() + m_slots.deleted == capacity())) {
      if (!try_reserve(1)) return {nullptr, false};
      pos = m_slots.vacant(code);
    }
    Item *placed =
      ::new (m_slots.items + pos) Item(std::forward<K>(key), std::forward<Args>(args)...);
    if (m_slots.control()[pos] == kDeleted) --m_slots.deleted;
    m_slots.control()[pos] = fingerprint(code);
    ++m_slots.used;
    return {placed, true};
  }

  void erase(Position pos) noexcept {
    // A probe can only cross this slot when it is followed by a nonempty
    // slot. Trim trailing tombstones without relocating any surviving key.
    const size_t mask    = m_slots.count - 1;
    auto        *control = m_slots.control();
    if (control[(pos + 1) & mask] == kEmpty) {
      control[pos]    = kEmpty;
      size_t previous = (pos - 1) & mask;
      while (control[previous] == kDeleted) {
        control[previous] = kEmpty;
        --m_slots.deleted;
        previous = (previous - 1) & mask;
      }
    } else {
      control[pos] = kDeleted;
      ++m_slots.deleted;
    }
    --m_slots.used;
    item(pos).~Item();
  }

private:
  using Policies                    = Tuple<Hash, Eq, Alloc>;
  static constexpr uint8_t kEmpty   = 0x80;
  static constexpr uint8_t kDeleted = 0xff;

  static uint8_t fingerprint(uint64_t code) noexcept {
    return static_cast<uint8_t>(code >> 57);
  }
  static size_t limit(size_t count) noexcept {
    return count - count / 4;
  }
  static Layout layout(size_t count) noexcept {
    return Layout::array(count * (sizeof(Item) + 1), alignof(Item));
  }

  // A deleted slot can be reused only after ruling out a duplicate later
  // in the same probe chain. Read-only lookups need no insertion position.
  template <bool Insert, class Q> size_t probe(const Q &key, uint64_t code) const {
    const size_t  mask    = m_slots.count - 1;
    const uint8_t tag     = fingerprint(code);
    size_t        deleted = end_pos();
    for (size_t pos = code & mask;; pos = (pos + 1) & mask) {
      const uint8_t ctrl = m_slots.control()[pos];
      if (ctrl == kEmpty) {
        if (!Insert) return end_pos();
        return deleted == end_pos() ? pos : deleted;
      }
      if (ctrl == tag && equal()(item(pos).key, key)) return pos;
      if (Insert && ctrl == kDeleted && deleted == end_pos()) deleted = pos;
    }
  }

  // One allocation: naturally aligned raw item slots followed by one
  // control byte per slot. Only occupied slots contain live C++ objects.
  struct Slots {
    Item  *items   = nullptr;
    size_t count   = 0;
    size_t used    = 0;
    size_t deleted = 0;

    uint8_t *control() const noexcept {
      return reinterpret_cast<uint8_t *>(items + count);
    }

    size_t vacant(uint64_t code) const noexcept {
      size_t pos = code & (count - 1);
      while (control()[pos] != kEmpty)
        pos = (pos + 1) & (count - 1);
      return pos;
    }

    template <class T> void add(uint64_t code, T &&item) {
      const size_t pos = vacant(code);
      ::new (items + pos) Item(std::forward<T>(item));
      control()[pos] = fingerprint(code);
      ++used;
    }

    void destroy_items() noexcept {
      if (!used || std::is_trivially_destructible<Item>::value) return;
      for (size_t i = 0; i < count; ++i)
        if (control()[i] < kEmpty) items[i].~Item();
    }

    void release(Alloc &alloc) noexcept {
      if (!items) return;
      destroy_items();
      alloc.deallocate(items, layout(count));
      *this = {};
    }
  };

  void relocate(Slots &fresh, const uint64_t *codes) {
    for (auto pos = begin_pos(); pos != end_pos(); pos = next(pos)) {
      Item          &entry = item(pos);
      const auto    &key   = entry.key;
      const uint64_t code  = codes ? *codes++ : hash()(key);
      fresh.add(code, std::move_if_noexcept(entry));
    }
  }

  const Hash &hash() const noexcept {
    return xpp::get<0>(m_policies);
  }
  const Eq &equal() const noexcept {
    return xpp::get<1>(m_policies);
  }
  Position occupied_from(size_t pos) const noexcept {
    while (pos < m_slots.count && m_slots.control()[pos] >= kEmpty)
      ++pos;
    return pos;
  }

  Policies m_policies;
  Slots    m_slots;
};

} // namespace _

/// Owning open-addressed map. Iteration order is unspecified. Rehashing
/// invalidates iterators and references. Erasure invalidates the removed item.
template <class K, class V, class Hash = DefaultHash<K>, class Eq = Equal<K>,
          class Alloc = GlobalAllocator>
class HashMap : public _::MapBase<_::HashTable<_::MapItem<K, V>, Hash, Eq, Alloc>> {
  using Base = _::MapBase<_::HashTable<_::MapItem<K, V>, Hash, Eq, Alloc>>;

public:
  using Base::Base;
  using Base::capacity;
  using Base::reserve;
  using Base::try_reserve;
};

} // namespace xpp

#endif // XPP_HASH_MAP_H
