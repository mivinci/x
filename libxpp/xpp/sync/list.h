/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * list.h - xpp::sync::list: lock-free MPSC queues.
 *
 * Bounded variant (channel(cap)):
 *   Pre-allocated ring buffer. Producers reserve capacity with CAS.
 *   Values stored inline, zero per-push allocation.
 *
 * Unbounded variant (unbounded_channel()):
 *   Lock-free linked list. push() is lock-free via XCHG on tail.
 *   Each push heap-allocates a Node; each pop deletes it.
 *
 * Both are the data-path backends for xpp::sync::mpsc, which adds
 * coroutine suspension on empty/full conditions.
 */

#ifndef XPP_SYNC_LIST_H
#define XPP_SYNC_LIST_H

#include <cstddef>
#include <limits>
#include <new>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/arc.h>
#include <xpp/arena.h>
#include <xpp/compiler.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/pair.h>
#include <xpp/panic.h>
#include <xpp/promise/allocator.h>
#include <xpp/sys/internal.h>

namespace xpp {
namespace sync {
namespace mpsc {
namespace _ {
template <class T> struct Chan;
}
} // namespace mpsc

namespace list {

// ── Forward declarations ────────────────────────────────────────────

template <class T> class Rx;
template <class T> class UnboundedRx;

// ── Bounded (ring-buffer) Core ──────────────────────────────────────

namespace _ {

/**
 * @brief Internal state for the bounded lock-free ring buffer.
 *
 * Pre-allocates `cap` slots. Each slot has a `ready` flag so the
 * consumer never reads half-written data from a concurrent producer.
 *
 * @tparam T The value type stored in each slot.
 */
template <class T> struct Core {
  struct Slot {
    sys::_::Atomic<bool> ready{false}; ///< Set by producer when write completes.
    Option<T>            data;         ///< Empty slots need no default-constructed T.
  };

  Own<void>              m_storage; ///< Original allocation before alignment.
  Slot                  *m_buf;     ///< Pre-allocated slot array.
  size_t                 m_cap;     ///< Maximum number of in-flight values.
  sys::_::Atomic<size_t> m_wpos{0}; ///< Next write position (CAS'd by producers).
  // A single CAS orders admission against close and the first queued
  // writer. Both flags make a fresh producer's count >= capacity.
  static constexpr size_t Closed = size_t(1) << (std::numeric_limits<size_t>::digits - 1);
  static constexpr size_t Queued = Closed >> 1;
  sys::_::Atomic<size_t>  m_count{0};

  size_t count() const {
    return m_count.load(std::memory_order_acquire) & ~(Closed | Queued);
  }

  /** @brief Allocate and default-construct `cap` slots. */
  Core(size_t cap) : m_cap(cap) {
    // Atomic slots cannot move. Construct one fixed array in storage with
    // enough padding for extended alignment even with C++11 operator new.
    const size_t extra = alignof(Slot) > alignof(std::max_align_t) ? alignof(Slot) - 1 : 0;
    if (cap > (std::numeric_limits<size_t>::max() - extra) / sizeof(Slot))
      XPP_THROW(std::bad_array_new_length(), "array size exceeds storage capacity");
    auto block = GlobalAllocator{}.allocate(Layout::array(cap * sizeof(Slot) + extra, 1));
    if (block.is_err()) XPP_THROW(std::bad_alloc(), "xpp out of memory");
    m_storage.reset(block.unwrap().data());
    auto *start = xpp::_::align_up(static_cast<char *>(m_storage.get()), alignof(Slot));
    m_buf       = ::new (start) Slot[cap];
  }
  ~Core() {
    for (size_t i = m_cap; i > 0; --i)
      m_buf[i - 1].~Slot();
  }
};

} // namespace _

// ── Bounded Tx (multi-producer sender) ──────────────────────────────

/**
 * @brief Lock-free sender for the bounded MPSC ring buffer.
 *
 * Cloneable via Arc<Core>. Multiple instances can call try_push()
 * concurrently — the underlying fetch_add on m_wpos is lock-free.
 *
 * @tparam T The value type.
 *
 * @see Rx, channel(size_t)
 */
template <class T> class Tx {
public:
  Tx(const Tx &)                = default;
  Tx &operator=(const Tx &)     = default;
  Tx(Tx &&) noexcept            = default;
  Tx &operator=(Tx &&) noexcept = default;

  /**
   * @brief Try to push a value into the buffer.
   *
   * @param value Reference to the value to enqueue. Only moved on success.
   *        If this returns false, the value is untouched and can be retried.
   * @return true if enqueued, false if the buffer is full or closed.
   *
   * Lock-free via fetch_add on m_wpos. A `ready` flag per slot
   * ensures the consumer never observes a partially-written value.
   */
  bool try_push(T &value) {
    if (!try_claim()) return false;
    publish(value, [](bool) {});
    return true;
  }

  /** @brief Maximum capacity. */
  size_t capacity() const {
    return m_core->m_cap;
  }

  /** @brief Current number of buffered values. */
  size_t count() const {
    return m_core->count();
  }

  /// Prevent further reservations. Existing values remain readable.
  bool close() {
    return !(m_core->m_count.fetch_or(_::Core<T>::Closed) & _::Core<T>::Closed);
  }

  bool closed() const {
    return (m_core->m_count.load() & _::Core<T>::Closed) != 0;
  }

private:
  friend struct mpsc::_::Chan<T>;
  template <class U> friend Pair<Tx<U>, Rx<U>>      channel(size_t cap);
  Arc<_::Core<T>>                                   m_core;
  explicit Tx(Arc<_::Core<T>> c) : m_core(std::move(c)) {}

  // Claim capacity without choosing a position. Only the FIFO head may
  // bypass Queued. A held permit cannot block publication by other writers.
  bool try_claim(bool front = false) {
    auto  *c     = m_core.get();
    size_t mask  = front ? _::Core<T>::Queued : 0;
    size_t count = c->m_count.load();
    do {
      if ((count & ~mask) >= c->m_cap) return false;
    } while (!c->m_count.compare_exchange_weak(count, count + 1));
    return true;
  }

  void set_queued() {
    m_core->m_count.fetch_or(_::Core<T>::Queued);
  }

  void clear_queued() {
    m_core->m_count.fetch_and(~_::Core<T>::Queued);
  }

  bool queued() const {
    return (m_core->m_count.load() & _::Core<T>::Queued) != 0;
  }

  void release(size_t count = 1) {
    m_core->m_count.fetch_sub(count);
  }

  template <class OnFailure> void publish(T &value, OnFailure on_failure) {
    auto  *c = m_core.get();
    size_t w = c->m_wpos.fetch_add(1, std::memory_order_acq_rel);
    auto  &s = c->m_buf[w % c->m_cap];
    XPP_TRY {
      s.data = std::move(value);
    }
    XPP_CATCH(...) {
      // A later producer may already own the next position. In that case
      // the reader releases this empty slot when it reaches it.
      size_t     next    = w + 1;
      const bool rewound = c->m_wpos.compare_exchange_strong(next, w);
      if (rewound)
        release();
      else
        s.ready.store(true, std::memory_order_release);
      on_failure(rewound);
      XPP_RETHROW();
    }
    s.ready.store(true, std::memory_order_release);
  }
};

// ── Bounded Rx (single-consumer receiver) ───────────────────────────

/**
 * @brief Single-consumer receiver for the bounded MPSC ring buffer.
 *
 * Not thread-safe — only one thread may call try_pop() at a time.
 * This matches the MPSC contract: multi-producer, *single*-consumer.
 *
 * @tparam T The value type.
 *
 * @see Tx, channel(size_t)
 */
template <class T> class Rx {
public:
  Rx(const Rx &)                = delete;
  Rx &operator=(const Rx &)     = delete;
  Rx(Rx &&) noexcept            = default;
  Rx &operator=(Rx &&) noexcept = default;

  /**
   * @brief Try to pop a value from the buffer.
   *
   * @return The value if available, `none` if the buffer is empty.
   *
   * A reserved slot becomes readable when its producer publishes it.
   */
  xpp::Option<T> try_pop() {
    return try_pop([] {});
  }

  // Return capacity for each slot consumed, including a failed write or
  // a value whose move out of the queue throws. The channel uses the hook
  // to wake one blocked writer per freed slot.
  template <class OnRelease> xpp::Option<T> try_pop(OnRelease on_release) {
    auto &core = *m_core;
    while (core.count()) {
      auto &slot = core.m_buf[m_rpos % core.m_cap];
      if (!slot.ready.load(std::memory_order_acquire)) return xpp::none;

      struct Release {
        typename _::Core<T>::Slot &slot;
        _::Core<T>                &core;
        size_t                    &position;
        OnRelease                 &notify;
        ~Release() {
          slot.data = xpp::none;
          slot.ready.store(false, std::memory_order_relaxed);
          ++position;
          core.m_count.fetch_sub(1);
          notify();
        }
      } release{slot, core, m_rpos, on_release};
      if (slot.data) return std::move(slot.data);
    }
    return xpp::none;
  }

  /** @brief True if no values are currently buffered. */
  bool empty() const {
    return m_core->count() == 0;
  }

private:
  template <class U> friend Pair<Tx<U>, Rx<U>>      channel(size_t cap);
  Arc<_::Core<T>>                                   m_core;
  size_t                                            m_rpos = 0;
  explicit Rx(Arc<_::Core<T>> c) : m_core(std::move(c)) {}
};

/**
 * @brief Create a bounded lock-free MPSC ring buffer.
 *
 * Pre-allocates `cap` slots. Values are stored inline — no heap
 * allocation per push/pop.
 *
 * @param cap Maximum capacity.
 * @return A pair of Tx<T> (cloneable) and Rx<T> (move-only).
 */
template <class T> Pair<Tx<T>, Rx<T>> channel(size_t cap) {
  XPP_ASSERT(cap > 0 && cap < _::Core<T>::Closed, "invalid bounded channel capacity");
  if (cap >= _::Core<T>::Queued)
    XPP_THROW(std::bad_array_new_length(), "array size exceeds storage capacity");
  auto core = Arc<_::Core<T>>::make(cap);
  return {Tx<T>(core), Rx<T>(std::move(core))};
}

// ── Unbounded (linked-list) Core ─────────────────────────────────────

/**
 * @brief Internal state for the unbounded lock-free linked list.
 *
 * Each push heap-allocates a Node. Nodes are freed by pop().
 * The list uses the Dmitry Vyukov MPSC algorithm: producers XCHG
 * on the tail pointer, consumer reads and advances head.
 *
 * @tparam T The value type.
 */
template <class T> struct UnboundedCore {
  struct Node {
    /* Atomic: producers release-store `next` to publish a node (the
     * consumer acquire-loads it in try_pop) — a plain pointer here is
     * a data race under cross-thread use. */
    sys::_::Atomic<Node *>  next{nullptr}; ///< Next node in the list.
    T                       data;          ///< Stored value.

    explicit Node(T &&v) : data(std::move(v)) {}
  };

  // Pair the aligned allocation used by JoinSet with its matching deleter.
  using OwnedNode = Own<Node, xpp::_::PromiseNodeAllocator>;

  sys::_::Atomic<Node *> m_head{nullptr}; ///< First node (consumer reads).
  sys::_::Atomic<Node *> m_tail{nullptr}; ///< Last node (producers append).

  ~UnboundedCore() {
    OwnedNode node(m_head.load(std::memory_order_relaxed));
    while (node)
      node.reset(node->next.load(std::memory_order_acquire));
  }
};

// ── Unbounded Tx (multi-producer sender) ────────────────────────────

/**
 * @brief Lock-free sender for the unbounded MPSC linked list.
 *
 * Cloneable via Arc<Core>. push() always succeeds (heap-allocates
 * a Node per value). There is no capacity limit — push never blocks.
 *
 * @tparam T The value type.
 *
 * @see UnboundedRx, unbounded_channel()
 */
template <class T> class UnboundedTx {
public:
  UnboundedTx(const UnboundedTx &)                = default;
  UnboundedTx &operator=(const UnboundedTx &)     = default;
  UnboundedTx(UnboundedTx &&) noexcept            = default;
  UnboundedTx &operator=(UnboundedTx &&) noexcept = default;

  /**
   * @brief Push a value onto the list.
   *
   * Always succeeds (heap-allocates a Node). Lock-free: uses atomic
   * XCHG on the tail pointer, then links the previous node.
   *
   * @param value The value to enqueue.
   */
  void push(T value) {
    using Node = typename UnboundedCore<T>::Node;
    auto *node = xpp::_::promise::allocate<Node>(nullptr, std::move(value));

    auto *old_tail = m_core->m_tail.exchange(node, std::memory_order_acq_rel);
    if (old_tail) {
      old_tail->next.store(node, std::memory_order_release);
    } else {
      m_core->m_head.store(node, std::memory_order_release);
    }
  }

private:
  template <class U> friend Pair<UnboundedTx<U>, UnboundedRx<U>>      unbounded_channel();
  Arc<UnboundedCore<T>>                                               m_core;
  explicit UnboundedTx(Arc<UnboundedCore<T>> c) : m_core(std::move(c)) {}
};

// ── Unbounded Rx (single-consumer receiver) ─────────────────────────

/**
 * @brief Single-consumer receiver for the unbounded MPSC linked list.
 *
 * Not thread-safe — only one thread may call try_pop() at a time.
 * Each pop deletes the consumed node.
 *
 * @tparam T The value type.
 *
 * @see UnboundedTx, unbounded_channel()
 */
template <class T> class UnboundedRx {
public:
  UnboundedRx(const UnboundedRx &)                = delete;
  UnboundedRx &operator=(const UnboundedRx &)     = delete;
  UnboundedRx(UnboundedRx &&) noexcept            = default;
  UnboundedRx &operator=(UnboundedRx &&) noexcept = default;

  /**
   * @brief Try to pop a value from the list.
   *
   * @return The value if available, `none` if the list is empty.
   *
   * Uses the Vyukov single-consumer pop: loads head, handles the
   * single-node (head == tail) and multi-node cases with CAS on tail.
   */
  xpp::Option<T> try_pop() {
    auto *head = m_core->m_head.load(std::memory_order_acquire);
    if (!head) return xpp::none;

    auto *next = head->next.load(std::memory_order_acquire);
    if (!next) {
      auto *expected = head;
      if (m_core->m_tail.compare_exchange_strong(expected, nullptr, std::memory_order_release)) {
        // A producer may already have installed a new head after observing
        // the empty tail. Only clear the head we actually removed.
        m_core->m_head.compare_exchange_strong(expected, nullptr, std::memory_order_release);
      } else {
        // A producer has claimed the tail but has not linked its node.
        // Leave the head intact. Publication wakes a pending receiver.
        return xpp::none;
      }
    } else {
      m_core->m_head.store(next, std::memory_order_release);
    }

    typename UnboundedCore<T>::OwnedNode removed(head);
    return xpp::some(std::move(removed->data));
  }

  /** @brief True if the list has no nodes. */
  bool empty() const {
    return m_core->m_head.load(std::memory_order_acquire) == nullptr;
  }

private:
  template <class U> friend Pair<UnboundedTx<U>, UnboundedRx<U>>      unbounded_channel();
  Arc<UnboundedCore<T>>                                               m_core;
  explicit UnboundedRx(Arc<UnboundedCore<T>> c) : m_core(std::move(c)) {}
};

/**
 * @brief Create an unbounded lock-free MPSC linked list.
 *
 * Each push heap-allocates a Node; each pop deletes it.
 * No capacity limit — push never blocks (limited only by memory).
 *
 * @return A pair of UnboundedTx<T> (cloneable) and UnboundedRx<T> (move-only).
 */
template <class T> Pair<UnboundedTx<T>, UnboundedRx<T>> unbounded_channel() {
  auto core = Arc<UnboundedCore<T>>::make();
  return {UnboundedTx<T>(core), UnboundedRx<T>(std::move(core))};
}

} // namespace list
} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_LIST_H
