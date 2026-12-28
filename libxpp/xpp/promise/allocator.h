/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/allocator.h — Internal: arena-aware allocation for PromiseNode.
 *
 * The node header tracks arena ownership. Each thread can reuse small blocks
 * after destroying their nodes. All PromiseNode allocations use
 * _::promise::allocate(), _::promise::append() or an embedded slot.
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
#include <cstdint>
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

// Recycle only raw malloc storage on the thread that releases it. A node
// may outlive its original loop and change threads between polls.
class PromiseBlocks {
public:
  static constexpr uint8_t slot_for(size_t bytes) noexcept {
    return bytes <= kMaxBytes && bytes % sizeof(void *) == 0
             ? static_cast<uint8_t>(bytes / sizeof(void *))
             : 0;
  }

  static void *take(uint8_t slot) noexcept {
    if (!slot) return nullptr;
    auto &cache = local();
    auto &head  = cache.heads[slot - 1];
    auto *block = head;
    if (block) {
      head = block->next;
      cache.bytes -= slot * sizeof(void *);
    }
    return block;
  }

  static XPP_NOINLINE void release(void *ptr, uint8_t slot) noexcept {
    if (!slot) {
      std::free(ptr);
      return;
    }
    auto        &cache = local();
    const size_t size  = slot * sizeof(void *);
    if (cache.bytes > kBudget - size) {
      std::free(ptr);
      return;
    }
    static thread_local Cleanup cleanup;
    auto                       &head = cache.heads[slot - 1];
    head                             = ::new (ptr) Block{head};
    cache.bytes += size;
  }

private:
  // A service call can exceed 128 bytes even without tracing. Keep one
  // size class per pointer up to an arena-sized block, under the same cap.
  static constexpr size_t kMaxBytes = PromiseArena::total_capacity();
  static constexpr size_t kBudget   = 8 * 1024;
  struct Block {
    Block *next;
  };
  Block *heads[kMaxBytes / sizeof(void *)];
  size_t bytes;

  // Keep the list heads trivially destructible. Later TLS destructors
  // can still create and drop promises, but cannot refill a retired cache.
  static PromiseBlocks &local() noexcept {
    static thread_local PromiseBlocks cache = {};
    return cache;
  }

  struct Cleanup {
    ~Cleanup() {
      auto &cache = local();
      // A full cache with empty lists cannot accept another release.
      cache.bytes = kBudget;
      for (auto &head : cache.heads) {
        while (head) {
          auto *block = head;
          head        = block->next;
          std::free(block);
        }
      }
    }
  };
};

// Timer callbacks and their shared signals have exact, statically known
// layouts. Recycle raw storage only after the last weak reference drops,
// including when a remote stop finishes on the owning event loop.
struct SignalAllocator {
  Result<Span<uint8_t>, AllocError> allocate(Layout layout) const {
    if (layout.align > alignof(std::max_align_t)) return err(AllocError{});
    void *block = PromiseBlocks::take(PromiseBlocks::slot_for(layout.size));
    if (!block) block = std::malloc(layout.size);
    if (!block) return err(AllocError{});
    return ok(Span<uint8_t>(static_cast<uint8_t *>(block), layout.size));
  }

  void deallocate(void *block, Layout layout) const noexcept {
    PromiseBlocks::release(block, PromiseBlocks::slot_for(layout.size));
  }
};

/* ── Header layout ────────────────────────────────────────────────── */
struct alignas(std::max_align_t) PromiseNodeHeader {
  // A shared slot returns its storage after the node's destructor runs.
  struct SharedStorage {
    void (*release)(SharedStorage *);
  };

  void *storage;
  enum Kind : uint8_t {
    Heap,
    Embedded,
    ArenaOwner,
    Shared
  } kind;
  uint8_t slot; // Heap only. A size class, never a pointer to the submitting worker.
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
      PromiseBlocks::release(hdr->storage, hdr->slot);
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
      PromiseNodeHeader{owner, owner ? PromiseNodeHeader::Shared : PromiseNodeHeader::Embedded, 0};
    return ::new (node) Node(std::forward<Args>(args)...);
  }
};

/* ── promise::allocate: create a node with NO arena (heap-only) ───── */
// Used for standalone nodes: resolve(), yield(), adapt(), all(), race(),
// coroutine start. These are not part of a .then() chain.
template <class T, class... Args> T *allocate(PromiseArena * /*arena*/, Args &&...args) {
  // The header owns a raw block. malloc reports failure directly and
  // guarantees fundamental alignment. Leave extra room for over-aligned nodes.
  constexpr size_t  extra = alignof(T) > alignof(PromiseNodeHeader) ? alignof(T) - 1 : 0;
  constexpr uint8_t slot =
    extra ? 0 : PromiseBlocks::slot_for(sizeof(PromiseNodeHeader) + sizeof(T));
  size_t space = sizeof(T) + extra;
  void  *block = PromiseBlocks::take(slot);
  if (!block) block = require_allocation(std::malloc(sizeof(PromiseNodeHeader) + space));
  void        *node  = static_cast<char *>(block) + sizeof(PromiseNodeHeader);
  if (extra) std::align(alignof(T), sizeof(T), node, space);
  ::new (node_header(node)) PromiseNodeHeader{block, PromiseNodeHeader::Heap, slot};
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
  ::new (mem) PromiseNodeHeader{arena, PromiseNodeHeader::ArenaOwner, 0};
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
