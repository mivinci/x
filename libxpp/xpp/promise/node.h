/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/node.h - Internal PromiseNode<T> hierarchy for xpp::Promise<T>.
 *
 * This header defines the virtual PromiseNode interface and the concrete
 * node types that implement Promise chaining, flattening, and deferred
 * resolution. Users should not include this directly — use <xpp/promise.h>.
 *
 * C++11-compatible. Header-only (templates).
 */

#ifndef XPP_PROMISE_NODE_H
#define XPP_PROMISE_NODE_H

#include <cstdint>
#include <type_traits>
#include <utility>

#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/promise/allocator.h>
#include <xpp/promise/context.h>
#include <xpp/void.h>

namespace xpp {

template <class T> class Promise;

namespace _ {

// A node owns a decayed copy and invokes it as an lvalue, even when
// submission received a temporary or a const reference.
template <class Func, class... Args>
using StoredResult =
  decltype(std::declval<typename std::decay<Func>::type &>()(std::declval<Args>()...));

/* ── ReducePromise ───────────────────────────────────────────────── */

template <class T, class Outer> class ChainPromiseNode;

// Both lazy() and then() flatten exactly one level. Only a callable
// returning a promise needs storage for a suspended child.
template <class T> struct ReducePromise {
  using Type                        = T;
  template <class Outer> using Node = Outer;
};
template <class U> struct ReducePromise<Promise<U>> {
  using Type                        = U;
  template <class Outer> using Node = ChainPromiseNode<U, Outer>;
};

/* ── PromiseNode<T> ──────────────────────────────────────────────── */

/**
 * @brief Core async computation interface — analogous to Rust's `Future` trait.
 *
 * A `PromiseNode` represents an asynchronous operation that may not have
 * completed yet.  The operation is driven by repeated calls to `poll()`
 * until it signals completion.  This is a pull-based model: the caller
 * (typically `Promise::await()`) asks "are you done yet?", and the node
 * either hands over the result or says "not yet — wake me up when
 * something changes."
 *
 * @par The poll() contract
 *
 * Each `poll()` call returns an `Option<ValueType>`:
 *
 * - `Some(value)` — the operation is complete.  The value is extracted
 *   in the same call; no separate `take()` step.  **After returning
 *   `Some`, `poll()` must never be called again** — the node is
 *   considered consumed and may be destroyed.
 *
 * - `None` with `cx.failed()` — the operation failed. Propagate it to the
 *   next checked boundary or task driver without polling another branch.
 *
 * - `None` otherwise — the operation is still pending. Before returning,
 *   the node **must** arrange to be woken up when progress is possible.
 *   It does this by extracting the waker from `cx.waker()` and storing
 *   it (cloning the `PromiseWaker` as needed).  When the underlying
 *   operation completes, the stored waker's `wake()` is called, which
 *   causes the awaiter to re-poll this node.
 *
 * @par The waker protocol
 *
 * `poll()` receives a `const PromiseContext &cx`.  `PromiseContext` is
 * non-cloneable — it only lives for the duration of the `poll()` call.
 * To wake the awaiter later, extract the `PromiseWaker` and store a copy:
 *
 * @code
 * Option<T> poll(const PromiseContext &cx) override {
 *   if (m_ready) return Some(std::move(m_value));
 *
 *   // Store a clone of the waker so we can fire it later.
 *   m_atomic_waker.register_by_ref(cx.waker());
 *
 *   // Re-check after registering — the operation may have completed
 *   // in the race window between the first check and register.
 *   if (m_ready) {
 *     m_atomic_waker.wake();   // self-wake: avoid lost wakeup
 *     return Some(std::move(m_value));
 *   }
 *   return none;               // still pending — awaiter will park
 * }
 * @endcode
 *
 * The double-check after `register_by_ref` is critical: without it, a
 * completion that races with registration would be lost (the waker was
 * stored too late, and `wake()` was already called before registration).
 *
 * @par One-shot semantics
 *
 * A `PromiseNode` is single-use.  Once `poll()` returns `Some`, the node
 * is consumed.  There is no way to "reset" it.  If you need to poll the
 * same logical operation again, create a new node.
 *
 * @par Thread safety
 *
 * - Only one caller may poll a node at a time. After a pending poll,
 *   Runtime::spawn may resume or destroy the node on another worker.
 *   Executor::spawn pins the pending chain to its chosen loop.
 * - A resolver can publish from a different thread, including while the
 *   caller is polling. Synchronize the result before notifying the waker.
 *   PromiseResolver uses `AtomicPromiseWaker` and atomic state for this
 *   handoff.
 *
 * @par The void specialization
 *
 * `PromiseNode<void>` uses `Void` as the value type and returns
 * `Option<Void>`.  `Some(Void{})` signals completion; there is no
 * payload to carry.
 *
 * @see PromiseContext  — the poll context (non-cloneable, owns the waker)
 * @see PromiseWaker    — the cloneable wake handle (extract via cx.waker())
 * @see AtomicPromiseWaker — lock-free cell for storing a waker across threads
 */
template <class T> class PromiseNode {
public:
  using ValueType = typename FixVoid<T>::Type;

  virtual ~PromiseNode() = default;

  /**
   * @brief Check if the operation is complete.
   *
   * @param cx  The poll context.  Extract `cx.waker()` and clone it if
   *            you need to wake the awaiter later.  The context is only
   *            valid for the duration of this call — do not store it.
   * @return `Some(value)` on success. On `None`, check cx.failed() before
   *         waiting for a wake. A pending operation must arrange a wake.
   */
  virtual Option<ValueType> poll(const PromiseContext &cx) = 0;
};

/* ── Convenience typedef: arena-aware Own for PromiseNode ─────────── */
template <class T> using OwnPromiseNode = Own<PromiseNode<T>, _::PromiseNodeAllocator>;

// A checkpoint fits in the promise itself. Only a consumer that needs a
// standalone node (e.g. a .then() chain) has to materialize it.
enum class Checkpoint : uint8_t {
  Budget = 1,
  Yield  = 2
};

class BudgetNode final : public PromiseNode<void> {
public:
  Option<Void> poll(const PromiseContext &cx) override {
    if (!cx.consume_budget()) return none;
    return Void{};
  }
};

class YieldNode final : public PromiseNode<void> {
public:
  Option<Void> poll(const PromiseContext &cx) override {
    if (m_yielded) return Void{};
    m_yielded = true;
    cx.reschedule();
    return none;
  }

private:
  bool m_yielded = false;
};

// Keep Promise<void> one word. The two checkpoint values cannot alias an
// aligned node. They never enter Own or the arena allocator as pointers.
class VoidPromiseStorage {
public:
  VoidPromiseStorage() = default;
  explicit VoidPromiseStorage(Checkpoint kind) : m_word(static_cast<uintptr_t>(kind)) {}
  explicit VoidPromiseStorage(OwnPromiseNode<void> node) {
    if (node) m_word = reinterpret_cast<uintptr_t>(node.release());
  }

  VoidPromiseStorage(VoidPromiseStorage &&other) noexcept : m_word(other.m_word) {
    other.m_word = 0;
  }
  VoidPromiseStorage &operator=(VoidPromiseStorage other) noexcept {
    std::swap(m_word, other.m_word);
    return *this;
  }
  ~VoidPromiseStorage() {
    OwnPromiseNode<void> destroy(get());
  }

  explicit operator bool() const {
    return m_word != 0;
  }
  bool is(Checkpoint kind) const {
    return m_word == static_cast<uintptr_t>(kind);
  }
  PromiseNode<void> *get() const {
    static_assert(alignof(PromiseNode<void>) > 2, "checkpoint tags require aligned nodes");
    if (m_word <= static_cast<uintptr_t>(Checkpoint::Yield)) return nullptr;
    return reinterpret_cast<PromiseNode<void> *>(m_word);
  }
  PromiseNode<void> *release() {
    auto *node = get();
    if (is(Checkpoint::Budget)) node = promise::allocate<BudgetNode>(nullptr);
    if (is(Checkpoint::Yield)) node = promise::allocate<YieldNode>(nullptr);
    m_word = 0;
    return node;
  }

private:
  uintptr_t m_word = 0;
};

template <class T>
OwnPromiseNode<T> _extract_node(Promise<T> &&p,
                                const char  *error = "cannot consume an empty promise");

/* ── ImmediatePromiseNode ────────────────────────────────────── */

template <class T> class ImmediatePromiseNode final : public PromiseNode<T> {
public:
  using ValueType = typename PromiseNode<T>::ValueType;

  explicit ImmediatePromiseNode(T &&value) : m_val(std::forward<T>(value)) {}

  Option<ValueType> poll(const PromiseContext &) override {
    return Option<ValueType>(std::forward<ValueType>(m_val));
  }

private:
  ValueType m_val;
};

template <> class ImmediatePromiseNode<void> final : public PromiseNode<void> {
public:
  Option<Void> poll(const PromiseContext &) override {
    return Option<Void>(Void{});
  }
};

/* ── LazyPromiseNode ─────────────────────────────────────────── */

template <class U, class Func> class LazyPromiseNode final : public PromiseNode<U> {
public:
  using OutputType = typename PromiseNode<U>::ValueType;

  template <class F> explicit LazyPromiseNode(F &&fn) : m_fn(std::forward<F>(fn)) {}

  Option<OutputType> poll(const PromiseContext &) override {
    return Option<OutputType>(::xpp::_voidwrap::call<U>(m_fn));
  }

private:
  Func m_fn;
};

template <class Func, class Out = StoredResult<Func>>
using LazyNode =
  typename ReducePromise<Out>::template Node<LazyPromiseNode<Out, typename std::decay<Func>::type>>;

/* ── TransformPromiseNode ────────────────────────────────────── */

template <class U, class T, class Func> class TransformPromiseNode final : public PromiseNode<U> {
public:
  using OutputType = typename PromiseNode<U>::ValueType;

  template <class F>
  TransformPromiseNode(OwnPromiseNode<T> dep, F &&func)
      : m_dep(std::move(dep)), m_fn(std::forward<F>(func)) {}

  Option<OutputType> poll(const PromiseContext &cx) override {
    auto r = m_dep->poll(cx);
    if (r.is_none()) return none;
    return Option<OutputType>(::xpp::_voidwrap::call<U>(m_fn, std::move(r).unwrap()));
  }

private:
  _::OwnPromiseNode<T> m_dep;
  Func                 m_fn;
};

template <class U, class Func>
class TransformPromiseNode<U, void, Func> final : public PromiseNode<U> {
public:
  using OutputType = typename PromiseNode<U>::ValueType;

  template <class F>
  TransformPromiseNode(OwnPromiseNode<void> dep, F &&func)
      : m_dep(std::move(dep)), m_fn(std::forward<F>(func)) {}

  Option<OutputType> poll(const PromiseContext &cx) override {
    if (m_dep->poll(cx).is_none()) return none;
    return Option<OutputType>(::xpp::_voidwrap::call<U>(m_fn));
  }

private:
  _::OwnPromiseNode<void> m_dep;
  Func                    m_fn;
};

/* ── ChainPromiseNode ────────────────────────────────────────────── */

template <class T, class Outer> class ChainPromiseNode final : public PromiseNode<T> {
public:
  using ValueType = typename PromiseNode<T>::ValueType;

  template <class... Args>
  explicit ChainPromiseNode(Args &&...args) : m_outer(std::forward<Args>(args)...) {}

  Option<ValueType> poll(const PromiseContext &cx) override {
    if (!m_inner) {
      auto outer = m_outer.poll(cx);
      if (outer.is_none()) return none;
      m_inner = _extract_node(std::move(outer).unwrap(), "continuation returned an empty promise");
    }
    // A submitted callable returning a promise flattens into that promise.
    if (cx.m_producer == this) cx.m_producer = m_inner.get();
    return m_inner->poll(cx);
  }

private:
  // A coroutine lambda can borrow its closure across suspensions. Keep
  // the producer inline and destroy the child frame before its captures.
  Outer             m_outer;
  OwnPromiseNode<T> m_inner;
};

} // namespace _
} // namespace xpp

#endif // XPP_PROMISE_NODE_H
