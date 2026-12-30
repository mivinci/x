/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TREE_MAP_H
#define XPP_TREE_MAP_H

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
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
#include <xpp/tuple.h>

namespace xpp {
namespace _ {

// Assignment releases the old nodes with their original allocator. Use a
// nonthrowing copy to take over the new policies if moving them can throw.
template <class Policies>
using TreePolicySource =
  typename std::conditional<XPP_HAS_EXCEPTIONS &&
                              !std::is_nothrow_move_assignable<Policies>::value &&
                              std::is_nothrow_copy_assignable<Policies>::value,
                            const Policies &, Policies &&>::type;

template <class Element, class Compare, class Alloc> class RedBlackTree {
  // child[0] is left and child[1] is right. The same rotations and
  // recoloring rules apply on both sides of a parent.
  struct Node {
    Node   *parent;
    Node   *child[2];
    bool    red;
    Element item;

    template <class... Args>
    Node(Node *parent, Args &&...args)
        : parent(parent), child{nullptr, nullptr}, red(true), item(std::forward<Args>(args)...) {}
  };
  using Policies = Tuple<Compare, Alloc>;

public:
  using Item     = Element;
  using Position = Node *;

  RedBlackTree() = default;
  explicit RedBlackTree(Alloc alloc) : RedBlackTree(Compare{}, std::move(alloc)) {}
  explicit RedBlackTree(Compare compare, Alloc alloc = Alloc{})
      : m_policies(std::move(compare), std::move(alloc)) {}

  RedBlackTree(const RedBlackTree &other) : RedBlackTree(other.less(), other.allocator()) {
    Node *last = nullptr;
    for (auto node = other.begin_pos(); node; node = other.next(node)) {
      last = make_node(last, node->item);
      XPP_ASSERT(last, "tree copy: allocation failed");
      link(last, true);
    }
  }
  RedBlackTree(RedBlackTree &&other) noexcept(std::is_nothrow_move_constructible<Policies>::value)
      : m_policies(std::move(other.m_policies)), m_root(other.m_root), m_len(other.m_len) {
    other.m_root = nullptr;
    other.m_len  = 0;
  }
  RedBlackTree &operator=(const RedBlackTree &other) {
    if (this != &other) *this = RedBlackTree(other);
    return *this;
  }
  RedBlackTree &
  operator=(RedBlackTree &&other) noexcept(std::is_nothrow_move_assignable<Policies>::value) {
    if (this != &other) {
      clear();
      m_policies   = static_cast<TreePolicySource<Policies>>(other.m_policies);
      m_root       = other.m_root;
      m_len        = other.m_len;
      other.m_root = nullptr;
      other.m_len  = 0;
    }
    return *this;
  }
  ~RedBlackTree() {
    clear();
  }

  Alloc &allocator() noexcept {
    return xpp::get<1>(m_policies);
  }
  const Alloc &allocator() const noexcept {
    return xpp::get<1>(m_policies);
  }
  const Compare &less() const noexcept {
    return xpp::get<0>(m_policies);
  }
  size_t len() const noexcept {
    return m_len;
  }

  void clear() noexcept {
    Node *root = m_root;
    m_root     = nullptr;
    m_len      = 0;
    destroy_subtree(root);
  }

  Position begin_pos() const noexcept {
    return extreme(m_root, false);
  }
  Position end_pos() const noexcept {
    return nullptr;
  }
  Position last_pos() const noexcept {
    return extreme(m_root, true);
  }
  Position next(Node *node) const noexcept {
    if (node->child[1]) return extreme(node->child[1], false);
    while (node->parent && is_right(node))
      node = node->parent;
    return node->parent;
  }

  Item &item(Node *node) noexcept {
    return node->item;
  }
  const Item &item(Node *node) const noexcept {
    return node->item;
  }

  template <class Q> Position lower_pos(const Q &key) const {
    Node *bound = nullptr;
    for (Node *node = m_root; node;) {
      const bool right = less()(node->item.key, key);
      if (!right) bound = node;
      node = right ? node->child[1] : node->child[0];
    }
    return bound;
  }
  template <class Q> Position upper_pos(const Q &key) const {
    Node *bound = nullptr;
    for (Node *node = m_root; node;) {
      const bool left = less()(key, node->item.key);
      if (left) bound = node;
      node = left ? node->child[0] : node->child[1];
    }
    return bound;
  }
  template <class Q> Position locate(const Q &key) const {
    Node *node = lower_pos(key);
    return node && !less()(key, node->item.key) ? node : nullptr;
  }

  template <class K, class... Args> Pair<Item *, bool> place(K &&key, Args &&...args) {
    Node *parent = nullptr;
    bool  right  = false;
    for (Node *node = m_root; node; node = node->child[right]) {
      parent = node;
      right  = less()(node->item.key, key);
      if (!right && !less()(key, node->item.key)) return {&node->item, false};
    }
    auto *node = make_node(parent, std::forward<K>(key), std::forward<Args>(args)...);
    if (!node) return {nullptr, false};
    link(node, right);
    return {&node->item, true};
  }

  void erase(Node *node) noexcept {
    // Relink the successor instead of assigning its key and value. All
    // references except those to the erased node keep their addresses.
    Node *parent = node->parent;
    Node *child;
    bool  was_red = node->red;
    if (!node->child[0] || !node->child[1]) {
      child = node->child[node->child[0] == nullptr];
      replace(node, child);
    } else {
      Node *successor = extreme(node->child[1], false);
      child           = successor->child[1];
      was_red         = successor->red;
      if (successor->parent == node) {
        parent = successor;
      } else {
        parent = successor->parent;
        replace(successor, child);
        attach(successor, true, node->child[1]);
      }
      replace(node, successor);
      attach(successor, false, node->child[0]);
      successor->red = node->red;
    }
    if (!was_red) fix_erase(child, parent);
    --m_len;
    destroy_node(node);
  }

private:
  static bool is_right(Node *node) noexcept {
    return node == node->parent->child[1];
  }
  static bool red(Node *node) noexcept {
    return node && node->red;
  }

  static Node *extreme(Node *node, bool right) noexcept {
    while (node && node->child[right])
      node = node->child[right];
    return node;
  }

  template <class... Args> Node *make_node(Node *parent, Args &&...args) {
    const Layout layout = Layout::of<Node>();
    auto         block  = allocator().allocate(layout);
    if (!block) return nullptr;
    auto  storage = own_block(allocator(), block->data(), layout);
    auto *node    = ::new (storage.get()) Node(parent, std::forward<Args>(args)...);
    storage.release();
    return node;
  }

  void destroy_node(Node *node) noexcept {
    node->~Node();
    allocator().deallocate(node, Layout::of<Node>());
  }

  void destroy_subtree(Node *node) noexcept {
    if (!node) return;
    destroy_subtree(node->child[0]);
    destroy_subtree(node->child[1]);
    destroy_node(node);
  }

  static void attach(Node *parent, bool right, Node *child) noexcept {
    parent->child[right] = child;
    if (child) child->parent = parent;
  }

  void replace(Node *node, Node *child) noexcept {
    if (node->parent) {
      attach(node->parent, is_right(node), child);
    } else {
      m_root = child;
      if (child) child->parent = nullptr;
    }
  }

  // Promote the indicated child, preserving the in-order sequence.
  void rotate(Node *node, bool right) noexcept {
    Node *pivot = node->child[right];
    replace(node, pivot);
    attach(node, right, pivot->child[!right]);
    attach(pivot, !right, node);
  }

  void link(Node *node, bool right) noexcept {
    if (node->parent)
      attach(node->parent, right, node);
    else
      m_root = node;
    ++m_len;

    while (red(node->parent)) {
      Node      *parent = node->parent;
      Node      *grand  = parent->parent;
      const bool side   = is_right(parent);
      Node      *uncle  = grand->child[!side];
      if (red(uncle)) {
        parent->red = uncle->red = false;
        grand->red               = true;
        node                     = grand;
        continue;
      }
      if (side != is_right(node)) {
        rotate(parent, !side);
        parent = node;
      }
      parent->red = false;
      grand->red  = true;
      rotate(grand, side);
      break;
    }
    m_root->red = false;
  }

  void fix_erase(Node *node, Node *parent) noexcept {
    // The path through node is short one black node. A null leaf has no
    // parent link, so keep its parent explicitly while pushing the deficit up.
    while (node != m_root && !red(node)) {
      const bool side    = node == parent->child[1];
      Node      *sibling = parent->child[!side];
      if (red(sibling)) {
        sibling->red = false;
        parent->red  = true;
        rotate(parent, !side);
        sibling = parent->child[!side];
      }
      if (!red(sibling->child[0]) && !red(sibling->child[1])) {
        sibling->red = true;
        node         = parent;
        parent       = node->parent;
        continue;
      }
      if (!red(sibling->child[!side])) {
        sibling->child[side]->red = false;
        sibling->red              = true;
        rotate(sibling, side);
        sibling = parent->child[!side];
      }
      sibling->red               = parent->red;
      parent->red                = false;
      sibling->child[!side]->red = false;
      rotate(parent, !side);
      return;
    }
    if (node) node->red = false;
  }

  Policies m_policies;
  Node    *m_root = nullptr;
  size_t   m_len  = 0;
};

// Default integer order has a monotone unsigned representation. A compressed
// radix index skips common high digits, then points into a sorted list.
// Splitting or collapsing a run changes only the index, never a live item.
template <class Element, class Compare, class Alloc>
class IntegerTree : private Tuple<Compare, Alloc> {
  using Key      = typename Element::key_type;
  using Unsigned = typename std::make_unsigned<Key>::type;
  using Policies = Tuple<Compare, Alloc>;

  static constexpr unsigned kBits   = 4;
  static constexpr unsigned kDigits = 1u << kBits;
  static constexpr unsigned kLast   = kDigits + 1;
  static constexpr unsigned kFanout = kDigits + 2;
  // The two boundary runs collect keys outside the compressed prefix.
  // Keep them one slot shorter so widening the index never needs two splits.
  static constexpr unsigned kFirstRun = 7;
  static constexpr unsigned kMaxRun   = 18;
  static constexpr unsigned kCollapse = kMaxRun - 2;
  static constexpr unsigned kBranch   = kMaxRun + 1;

  // Pair small trivial items to share an allocation, with at most one
  // spare slot per live item. The spare list reuses the inactive payload.
  // Links carry the slot number and occupancy in the two alignment bits.
  struct Node {
    static constexpr uintptr_t kSecond = 1;
    static constexpr uintptr_t kSpare  = 2;
    static constexpr uintptr_t kTags   = kSecond | kSpare;
    uintptr_t                  link;
    union {
      Element item;
      Node   *free_prev;
    };

    Node() noexcept : link(0) {}
    ~Node() {}
    Node *next() const noexcept {
      return reinterpret_cast<Node *>(link & ~kTags);
    }
    void set_next(Node *node) noexcept {
      link = reinterpret_cast<uintptr_t>(node) | (link & kTags);
    }
  };

  static_assert(alignof(Node) >= 4, "tree node links need two alignment bits");
  static constexpr unsigned kSlots =
    sizeof(Element) <= 2 * sizeof(void *) && std::is_trivially_copyable<Element>::value ? 2 : 1;

  static Layout node_layout() noexcept {
    return Layout::array(kSlots * sizeof(Node), alignof(Node));
  }

  void add_spare(Node *node) noexcept {
    node->link = reinterpret_cast<uintptr_t>(m_free) | (node->link & Node::kSecond) | Node::kSpare;
    node->free_prev = nullptr;
    if (m_free) m_free->free_prev = node;
    m_free = node;
  }

  template <class... Args> Node *make_node(Args &&...args) {
    if (kSlots == 2 && m_free) {
      auto *node = m_free;
      ::new (std::addressof(node->item)) Element(std::forward<Args>(args)...);
      m_free = node->next();
      if (m_free) m_free->free_prev = nullptr;
      node->link &= Node::kSecond;
      return node;
    }
    const auto layout = node_layout();
    auto       block  = allocator().allocate(layout);
    if (!block) return nullptr;
    auto  owner = own_block(allocator(), block->data(), layout);
    auto *slots = ::new (owner.get()) Node[kSlots];
    ::new (std::addressof(slots->item)) Element(std::forward<Args>(args)...);
    owner.release();
    if (kSlots == 2) {
      slots[1].link = Node::kSecond;
      add_spare(slots + 1);
    }
    return slots;
  }

  void release_node(Node *node) noexcept {
    node->item.~Element();
    if (kSlots == 2) {
      const auto index = node->link & Node::kSecond;
      auto      *slots = node - index;
      auto      *other = slots + (1 - index);
      if (!(other->link & Node::kSpare)) {
        add_spare(node);
        return;
      }
      if (other->free_prev)
        other->free_prev->set_next(other->next());
      else
        m_free = other->next();
      if (other->next()) other->next()->free_prev = other->free_prev;
      node = slots;
    }
    for (unsigned i = 0; i < kSlots; ++i)
      node[i].~Node();
    allocator().deallocate(node, node_layout());
  }

  struct Branch;
  union Link {
    Node   *head;
    Branch *child;
    Link() : head(nullptr) {}
  };

  // Toggling the sign bit makes unsigned radix order match signed order.
  static uint64_t rank(Key key) noexcept {
    constexpr auto bias =
      std::is_signed<Key>::value ? uint64_t(1) << (std::numeric_limits<Unsigned>::digits - 1) : 0;
    return static_cast<Unsigned>(key) ^ bias;
  }

  static unsigned split_shift(uint64_t difference) noexcept {
    XPP_DEBUG_ASSERT(difference, "distinct keys must differ in at least one bit");
#if defined(__clang__) || defined(__GNUC__)
    const unsigned top =
      std::numeric_limits<unsigned long long>::digits - 1 - __builtin_clzll(difference);
    return top / kBits * kBits;
#else
    unsigned shift = 0;
    while (difference >>= kBits)
      shift += kBits;
    return shift;
#endif
  }

  static unsigned first_digit(unsigned mask) noexcept {
    XPP_DEBUG_ASSERT(mask, "expected at least one populated digit");
#if defined(__clang__) || defined(__GNUC__)
    return __builtin_ctz(mask);
#else
    unsigned digit = 0;
    while (!(mask & (1u << digit)))
      ++digit;
    return digit;
#endif
  }

  static unsigned last_digit(unsigned mask) noexcept {
    XPP_DEBUG_ASSERT(mask, "expected at least one populated digit");
#if defined(__clang__) || defined(__GNUC__)
    return std::numeric_limits<unsigned>::digits - 1 - __builtin_clz(mask);
#else
    unsigned digit = 0;
    while (mask >>= 1)
      ++digit;
    return digit;
#endif
  }

  static Node *advance(Node *node, unsigned count) noexcept {
    for (unsigned i = 0; i < count; ++i)
      node = node->next();
    return node;
  }

  struct Branch {
    Branch  *parent;
    uint64_t prefix;
    unsigned shift;
    unsigned mask = 0;
    // Weight is the sum of sizes. A child branch contributes kBranch
    // regardless of its population, so most edits touch only one level.
    uint16_t weight         = 0;
    uint8_t  sizes[kFanout] = {};
    Link     links[kFanout];

    Branch(uint64_t sample, uint64_t difference) noexcept
        : parent(nullptr), shift(split_shift(difference)) {
      prefix = (sample >> shift) & ~uint64_t(kDigits - 1);
    }
    uint64_t base() const noexcept {
      return prefix << shift;
    }

    // Slots 1 through 16 index one nibble. Slots 0 and 17 hold the
    // outliers on either side and never own a child branch.
    unsigned digit(uint64_t code) const noexcept {
      const uint64_t pos = (code >> shift) - prefix;
      if (XPP_UNLIKELY(pos >= kDigits)) return (code >> shift) < prefix ? 0 : kLast;
      return static_cast<unsigned>(pos) + 1;
    }
    Node *extreme(unsigned occupied, bool right) const noexcept {
      auto *branch = this;
      for (;;) {
        const unsigned i = right ? last_digit(occupied) : first_digit(occupied);
        if (branch->sizes[i] != kBranch) {
          auto *head = branch->links[i].head;
          return right ? advance(head, branch->sizes[i] - 1) : head;
        }
        branch   = branch->links[i].child;
        occupied = branch->mask;
      }
    }

    Node *first() const noexcept {
      return extreme(mask, false);
    }

    unsigned siblings(unsigned i, bool right) const noexcept {
      return mask & (right ? (~1u << i) : ((1u << i) - 1));
    }

    // Stay within this branch for gaps between runs. Only an empty
    // prefix or suffix requires looking up an ancestor's sibling.
    Node *neighbor(unsigned i, bool right) const noexcept {
      const auto rest = siblings(i, right);
      if (rest) return extreme(rest, !right);
      return across_parent(right);
    }
    Node *across_parent(bool right) const noexcept {
      const auto *child = this;
      while (auto *up = child->parent) {
        const unsigned i    = up->digit(child->base());
        const auto     rest = up->siblings(i, right);
        if (rest) return up->extreme(rest, !right);
        child = up;
      }
      return nullptr;
    }
    void add(unsigned i, Node *node, bool first) noexcept {
      if (first) links[i].head = node;
      ++sizes[i];
      ++weight;
      mask |= 1u << i;
    }
    void index(Node *node) noexcept {
      const auto i = digit(rank(node->item.key));
      add(i, node, !sizes[i] || node->item.key < links[i].head->item.key);
    }
  };

  // A null branch represents the single unindexed run.
  struct Run {
    Branch  *branch;
    unsigned digit;

    bool at_edge() const noexcept {
      return branch && (digit == 0 || digit == kLast);
    }
    Node *predecessor(Node *local) const noexcept {
      if (local || !branch) return local;
      return branch->neighbor(digit, false);
    }
  };

  // Erasure needs the run and its incoming link. Iterators retain only
  // the node address, which survives a change to the index.
  struct Search {
    Run   run;
    Node *prev;
    Node *node;
    operator Node *() const noexcept {
      return node;
    }
  };

  Search search(Key key) const noexcept {
    Branch  *branch = nullptr;
    unsigned digit  = 0;
    Node    *node;
    if (m_size.indexed) {
      const auto code = rank(key);
      branch          = m_root.child;
      for (;;) {
        digit = branch->digit(code);
        if (branch->sizes[digit] != kBranch) {
          node = branch->links[digit].head;
          break;
        }
        branch = branch->links[digit].child;
      }
    } else {
      node = m_root.head;
    }
    Node *prev = nullptr;
    while (node && node->item.key < key) {
      prev = node;
      node = node->next();
    }
    return {{branch, digit}, prev, node};
  }

public:
  using Item     = Element;
  using Position = Node *;

  IntegerTree() = default;
  explicit IntegerTree(Alloc alloc) : IntegerTree(Compare{}, std::move(alloc)) {}
  explicit IntegerTree(Compare compare, Alloc alloc = Alloc{})
      : Policies(std::move(compare), std::move(alloc)) {}
  IntegerTree(const IntegerTree &other) : IntegerTree(other.less(), other.allocator()) {
    for (auto *n = other.begin_pos(); n; n = n->next()) {
      const auto &source = n->item;
      auto        result = insert_item(source.key, source);
      XPP_ASSERT(result.first, "tree copy: allocation failed");
    }
  }
  IntegerTree(IntegerTree &&other) noexcept(std::is_nothrow_move_constructible<Policies>::value)
      : Policies(std::move(other.policies())), m_root(other.m_root), m_free(other.m_free),
        m_size(other.m_size) {
    other.reset();
  }
  IntegerTree &operator=(const IntegerTree &other) {
    if (this != &other) *this = IntegerTree(other);
    return *this;
  }
  IntegerTree &
  operator=(IntegerTree &&other) noexcept(std::is_nothrow_move_assignable<Policies>::value) {
    if (this != &other) {
      clear();
      policies() = static_cast<TreePolicySource<Policies>>(other.policies());
      m_root     = other.m_root;
      m_free     = other.m_free;
      m_size     = other.m_size;
      other.reset();
    }
    return *this;
  }
  ~IntegerTree() {
    clear();
  }

  Alloc &allocator() noexcept {
    return xpp::get<1>(policies());
  }
  const Alloc &allocator() const noexcept {
    return xpp::get<1>(policies());
  }
  const Compare &less() const noexcept {
    return xpp::get<0>(policies());
  }
  size_t len() const noexcept {
    return m_size.len;
  }
  Position begin_pos() const noexcept {
    return m_size.indexed ? m_root.child->first() : m_root.head;
  }
  Position last_pos() const noexcept {
    if (m_size.indexed) return m_root.child->extreme(m_root.child->mask, true);
    return m_root.head ? advance(m_root.head, m_size.len - 1) : nullptr;
  }
  Position end_pos() const noexcept {
    return nullptr;
  }
  Position next(Node *node) const noexcept {
    return node->next();
  }
  Item &item(Node *node) noexcept {
    return node->item;
  }
  const Item &item(Node *node) const noexcept {
    return node->item;
  }

  void clear() noexcept {
    Node *node = begin_pos();
    if (m_size.indexed) clear_index(m_root.child);
    m_root.head = nullptr;
    m_size      = {};
    while (node) {
      Node *next = node->next();
      release_node(node);
      node = next;
    }
    XPP_DEBUG_ASSERT(!m_free, "all tree slots must have been released");
  }

  Search locate(Key key) const noexcept {
    auto pos = search(key);
    if (pos.node && pos.node->item.key != key) pos.node = nullptr;
    return pos;
  }

  XPP_FORCE_INLINE Position lower_pos(Key key) const noexcept {
    const auto pos = search(key);
    if (pos.node || pos.prev || !pos.run.branch) return pos.node;
    return pos.run.branch->neighbor(pos.run.digit, true);
  }
  Position upper_pos(Key key) const noexcept {
    auto *node = lower_pos(key);
    return node && node->item.key == key ? node->next() : node;
  }

  template <class... Args> Pair<Item *, bool> place(Key key, Args &&...args) {
    return insert_item(key, std::move(key), std::forward<Args>(args)...);
  }

  XPP_FORCE_INLINE void erase(Search pos) noexcept {
    auto *node     = pos.node;
    auto *previous = pos.run.predecessor(pos.prev);
    if (pos.run.branch) unindex(pos.run.branch, pos.run.digit, node);
    if (previous)
      previous->set_next(node->next());
    else if (!m_size.indexed)
      m_root.head = node->next();
    if (!--m_size.len) m_size.shrunk = false;
    release_node(node);
  }

private:
  Policies &policies() noexcept {
    return *this;
  }
  const Policies &policies() const noexcept {
    return *this;
  }

  void reset() noexcept {
    m_root.head = nullptr;
    m_free      = nullptr;
    m_size      = {};
  }

  void clear_index(Branch *branch) noexcept {
    for (unsigned i = 0; i < kFanout; ++i)
      if (branch->sizes[i] == kBranch) clear_index(branch->links[i].child);
    destroy(branch);
  }

  template <class... Args> Pair<Item *, bool> insert_item(Key key, Args &&...args) {
    const auto pos = search(key);
    if (pos.node && XPP_LIKELY(pos.node->item.key == key)) return {&pos.node->item, false};
    return insert_missing(pos.run, pos.prev, std::forward<Args>(args)...);
  }

  // Keep the allocation and index updates out of the duplicate-key path.
  template <class... Args>
  XPP_NOINLINE Pair<Item *, bool> insert_missing(Run run, Node *local_prev, Args &&...args) {
    const auto root_limit = m_size.shrunk ? kMaxRun : kFirstRun;
    const auto run_limit  = run.at_edge() ? kMaxRun - 1 : kMaxRun;
    const bool full = run.branch ? run.branch->sizes[run.digit] == run_limit : len() == root_limit;
    auto      *prev = run.predecessor(local_prev);
    auto      *next = prev ? prev->next() : begin_pos();
    if (XPP_UNLIKELY(full)) return split(run, prev, next, std::forward<Args>(args)...);
    auto *node = make_node(std::forward<Args>(args)...);
    if (!node) return {nullptr, false};
    if (run.branch) run.branch->add(run.digit, node, !local_prev);
    return publish(node, prev, next);
  }

  Pair<Item *, bool> publish(Node *node, Node *prev, Node *next) noexcept {
    node->set_next(next);
    if (prev)
      prev->set_next(node);
    else if (!m_size.indexed)
      m_root.head = node;
    ++m_size.len;
    return {&node->item, true};
  }

  void attach(Branch *parent, unsigned i, Branch *child) noexcept {
    child->parent = parent;
    if (!parent) {
      m_root.child   = child;
      m_size.indexed = true;
      return;
    }
    parent->weight += kBranch - parent->sizes[i];
    parent->sizes[i]       = kBranch;
    parent->links[i].child = child;
    parent->mask |= 1u << i;
  }

  template <class... Args>
  XPP_NOINLINE Pair<Item *, bool> split(Run run, Node *prev, Node *next, Args &&...args) {
    const auto layout = Layout::of<Branch>();
    auto       block  = allocator().allocate(layout);
    if (!block) return {nullptr, false};
    // Reserve the new index before consuming the entry. No live link
    // changes until both allocations and the item constructor succeed.
    auto  storage = own_block(allocator(), block->data(), layout);
    auto *entry   = make_node(std::forward<Args>(args)...);
    if (!entry) return {nullptr, false};
    auto          *branch = run.branch;
    const unsigned i      = run.digit;
    if (run.at_edge()) {
      // An outer run is full. Widen the prefix by at least one digit and
      // redistribute only the two outer runs. All inner links remain valid.
      auto      *head   = branch->links[i].head;
      auto      *last   = advance(head, kMaxRun - 2);
      const auto sample = branch->base();
      const auto diff   = (sample ^ rank(head->item.key)) | (sample ^ rank(last->item.key)) |
                        (sample ^ rank(entry->item.key));
      auto *parent = branch->parent;
      auto *part   = ::new (storage.release()) Branch(sample, diff);
      expand(branch, part, entry);
      attach(parent, parent ? parent->digit(sample) : 0, part);
    } else {
      // Choose the varying digit from the middle third. Extreme keys stay
      // in the boundary runs instead of forcing a string of sparse branches.
      auto          *head   = branch ? branch->links[i].head : m_root.head;
      const unsigned count  = branch ? kMaxRun : static_cast<unsigned>(m_size.len);
      const auto    *low    = advance(head, count / 3);
      const auto    *high   = advance(head, count - 1 - count / 3);
      const auto     sample = rank(low->item.key);
      auto          *part = ::new (storage.release()) Branch(sample, sample ^ rank(high->item.key));
      // The first encounter of each digit is its smallest existing key.
      for (unsigned j = 0; j < count; ++j) {
        const auto digit = part->digit(rank(head->item.key));
        part->add(digit, head, !part->sizes[digit]);
        head = head->next();
      }
      part->index(entry);
      attach(branch, i, part);
    }
    return publish(entry, prev, next);
  }

  void expand(Branch *inner, Branch *outer, Node *entry) noexcept {
    const auto center       = outer->digit(inner->base());
    auto       redistribute = [&](Node *node) {
      if (outer->digit(rank(node->item.key)) == center)
        inner->index(node);
      else
        outer->index(node);
    };
    for (unsigned edge : {0u, kLast}) {
      auto      *head  = inner->links[edge].head;
      const auto count = inner->sizes[edge];
      inner->weight -= count;
      inner->sizes[edge]      = 0;
      inner->links[edge].head = nullptr;
      inner->mask &= ~(1u << edge);
      for (unsigned j = 0; j < count; ++j) {
        redistribute(head);
        head = head->next();
      }
    }
    redistribute(entry);
    if (inner->weight > kCollapse) {
      attach(outer, center, inner);
      return;
    }
    if (inner->weight) {
      outer->weight += inner->weight;
      outer->mask |= 1u << center;
      outer->sizes[center]      = static_cast<uint8_t>(inner->weight);
      outer->links[center].head = inner->first();
    }
    destroy(inner);
  }

  void unindex(Branch *branch, unsigned i, Node *node) noexcept {
    --branch->weight;
    if (!--branch->sizes[i]) {
      branch->mask &= ~(1u << i);
      branch->links[i].head = nullptr;
    } else if (branch->links[i].head == node) {
      branch->links[i].head = node->next();
    }
    if (XPP_UNLIKELY(branch->weight <= kBranch)) compact(branch);
  }

  // All keys in this branch select the same digit at every ancestor.
  // Its prefix suffices to reconnect the surviving runs after erasure.
  XPP_NOINLINE void compact(Branch *branch) noexcept {
    const auto code = branch->base();
    // A single remaining child can inherit this branch's position.
    if (branch->weight == kBranch && (branch->mask & (branch->mask - 1)) == 0) {
      const unsigned only = first_digit(branch->mask);
      Branch        *up   = branch->parent;
      attach(up, up ? up->digit(code) : 0, branch->links[only].child);
      destroy(branch);
      return;
    }
    while (branch && branch->weight <= kCollapse) {
      auto *up = branch->parent;
      if (up) {
        const auto slot = up->digit(code);
        up->sizes[slot] = static_cast<uint8_t>(branch->weight);
        up->weight -= kBranch - branch->weight;
        up->links[slot].head = branch->first();
      } else {
        m_root.head    = branch->first();
        m_size.indexed = false;
        m_size.shrunk  = true;
      }
      destroy(branch);
      branch = up;
    }
  }

  void destroy(Branch *ptr) noexcept {
    ptr->~Branch();
    allocator().deallocate(ptr, Layout::of<Branch>());
  }

  // Start indexing early for small lookups. After a collapse, allow a
  // full run before splitting again to avoid thrashing on insert/erase.
  // Each node occupies at least four bytes, leaving two bits in the count.
  struct Size {
    size_t len : std::numeric_limits<size_t>::digits - 2;
    size_t indexed : 1;
    size_t shrunk : 1;
  };
  Link  m_root;
  Node *m_free = nullptr;
  Size  m_size = {};
};

template <class K, class Compare, bool = std::is_integral<K>::value>
struct UseIntegerTree : std::false_type {};

template <class K>
struct UseIntegerTree<K, Less<K>, true>
    : std::integral_constant<bool, sizeof(K) <= sizeof(uint64_t) &&
                                     !std::is_same<typename std::remove_cv<K>::type, bool>::value> {
};

template <class Item, class Compare, class Alloc>
using TreeStorage =
  typename std::conditional<UseIntegerTree<typename Item::key_type, Compare>::value,
                            IntegerTree<Item, Compare, Alloc>,
                            RedBlackTree<Item, Compare, Alloc>>::type;

} // namespace _

/// Owning map ordered by a strict weak ordering. Insertions preserve
/// references and iterators. Erasure invalidates only the removed entry.
template <class K, class V, class Compare = Less<K>, class Alloc = GlobalAllocator>
class TreeMap : public _::Ordered<_::MapBase<_::TreeStorage<_::MapItem<K, V>, Compare, Alloc>>> {
  using Base = _::Ordered<_::MapBase<_::TreeStorage<_::MapItem<K, V>, Compare, Alloc>>>;

public:
  using Base::Base;
};

} // namespace xpp

#endif // XPP_TREE_MAP_H
