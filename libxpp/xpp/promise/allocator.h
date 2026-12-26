/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/allocator.h — Internal: arena-aware allocation for PromiseNode.
 *
 * KJ-style: arena ownership lives in the node (via header), not in
 * Promise<T>. No thread-local, no guard. All PromiseNode allocations
 * use _::promise::allocate(), _::promise::append() or an embedded slot.
 *
 * A header immediately precedes each node. It identifies the heap block,
 * chain arena or enclosing slot. Only the tail owns a chain's arena.
 *
 * Promise<T> has no m_arena — sizeof(Promise<T>) == sizeof(ptr) == 8.
 *
 * C++11-compatible. Header-only. Internal — not part of public API.
 */

#ifndef XPP_PROMISE_ALLOC_H
#define XPP_PROMISE_ALLOC_H

#include <cstddef>
#include <cstdlib>
#include <memory>
#include <new>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/arena.h>
#include <xpp/compiler.h>

namespace xpp {
namespace _ {

/* ── PromiseArena: the arena size used for PromiseNode chains ─────── */
using PromiseArena = Arena<256>;

/* ── Header layout ────────────────────────────────────────────────── */
struct alignas(std::max_align_t) PromiseNodeHeader {
  // A shared slot returns its storage after the node's destructor runs.
  struct SharedStorage {
    void (*release)(SharedStorage *);
  };

  void *storage;
  enum Kind {
    Heap,
    Embedded,
    ArenaOwner,
    Shared
  } kind;
};

inline PromiseNodeHeader *node_header(void *ptr) {
  return reinterpret_cast<PromiseNodeHeader *>(static_cast<char *>(ptr) -
                                               sizeof(PromiseNodeHeader));
}

/* ── PromiseNodeAllocator: custom Allocator with header-based routing ─ */
class PromiseNodeAllocator {
public:
  Result<Span<uint8_t>, AllocError> allocate(Layout layout) const {
    // Never called through Own — nodes are created via _::promise::allocate().
    return GlobalAllocator{}.allocate(layout);
  }

  void deallocate(void *ptr, Layout) const {
    if (!ptr) return;
    auto *hdr = node_header(ptr);
    if (hdr->kind == PromiseNodeHeader::Heap)
      std::free(hdr->storage);
    else if (hdr->kind == PromiseNodeHeader::ArenaOwner)
      delete static_cast<PromiseArena *>(hdr->storage);
    else if (hdr->kind == PromiseNodeHeader::Shared) {
      auto *owner = static_cast<PromiseNodeHeader::SharedStorage *>(hdr->storage);
      owner->release(owner);
    }
  }
};

namespace promise {

// Place a node in its owner's storage. A null owner leaves reclamation to
// the enclosing object. A shared owner gets a callback after destruction.
template <class Node> struct Slot {
  // Put any padding before the header so node_header() works for every alignment.
  static constexpr size_t alignment = alignof(Node) > alignof(PromiseNodeHeader)
                                        ? alignof(Node)
                                        : alignof(PromiseNodeHeader);
  static constexpr size_t offset =
    (sizeof(PromiseNodeHeader) + alignment - 1) / alignment * alignment;
  alignas(alignment) unsigned char bytes[offset + sizeof(Node)];

  template <class... Args> Node *emplace(PromiseNodeHeader::SharedStorage *owner, Args &&...args) {
    auto *node = bytes + offset;
    ::new (node_header(node))
      PromiseNodeHeader{owner, owner ? PromiseNodeHeader::Shared : PromiseNodeHeader::Embedded};
    return ::new (node) Node(std::forward<Args>(args)...);
  }
};

/* ── promise::allocate: create a node with NO arena (heap-only) ───── */
// Used for standalone nodes: resolve(), yield(), adapt(), all(), race(),
// coroutine start. These are not part of a .then() chain.
template <class T, class... Args> T *allocate(PromiseArena * /*arena*/, Args &&...args) {
  // The header owns a raw block. malloc reports failure directly and
  // guarantees fundamental alignment. Leave extra room for over-aligned nodes.
  const size_t extra = alignof(T) > alignof(PromiseNodeHeader) ? alignof(T) - 1 : 0;
  size_t       space = sizeof(T) + extra;
  void        *block = require_allocation(std::malloc(sizeof(PromiseNodeHeader) + space));
  void        *node  = static_cast<char *>(block) + sizeof(PromiseNodeHeader);
  if (extra) std::align(alignof(T), sizeof(T), node, space);
  ::new (node_header(node)) PromiseNodeHeader{block, PromiseNodeHeader::Heap};
  XPP_TRY {
    return ::new (node) T(std::forward<Args>(args)...);
  }
  XPP_CATCH(...) {
    std::free(block);
    XPP_RETHROW();
  }
}

/* ── promise::append: create a node in the predecessor's arena ─────── */
// KJ-style: reads the arena from the predecessor's header, bump-allocates
// the new node in the same arena (or heap if full/no arena), transfers
// arena ownership from predecessor to the new node.
//
// pred is the predecessor's raw node pointer (from OwnPromiseNode).
template <class T, class... Args> T *append(void *pred_raw, Args &&...args) {
  if (sizeof(T) > PromiseArena::capacity - sizeof(PromiseNodeHeader) ||
      alignof(T) > alignof(PromiseNodeHeader))
    return allocate<T>(nullptr, std::forward<Args>(args)...);
  const size_t size = sizeof(PromiseNodeHeader) + sizeof(T);

  auto *pred   = node_header(pred_raw);
  bool  extend = pred->kind == PromiseNodeHeader::ArenaOwner;
  auto *arena  = extend ? static_cast<PromiseArena *>(pred->storage) : new_object<PromiseArena>();
  void *mem    = arena->allocate(size, alignof(PromiseNodeHeader));
  if (!mem) {
    if (!extend) delete arena;
    return allocate<T>(nullptr, std::forward<Args>(args)...);
  }

  // Appended nodes take ownership of the predecessor before constructing
  // the callable. A throwing move unwinds that predecessor first.
  if (extend) pred->kind = PromiseNodeHeader::Embedded;
  ::new (mem) PromiseNodeHeader{arena, PromiseNodeHeader::ArenaOwner};
  XPP_TRY {
    return ::new (static_cast<char *>(mem) + sizeof(PromiseNodeHeader))
      T(std::forward<Args>(args)...);
  }
  XPP_CATCH(...) {
    delete arena;
    XPP_RETHROW();
  }
}

} // namespace promise
} // namespace _
} // namespace xpp

#endif // XPP_PROMISE_ALLOC_H
