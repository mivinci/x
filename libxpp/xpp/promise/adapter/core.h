/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/adapter/core.h - Core adapter infrastructure for Promise.
 *
 * ResolveState<T> + PromiseResolver<T> + AdapterPromiseNode<T, Adapter>.
 * PromiseResolver holds ArcWeak — resolve() is safe after Promise destruction.
 *
 * Specific adapters (TimerAdapter, WorkAdapter) are in separate headers.
 *
 * C++11-compatible. Header-only.
 */
#ifndef XPP_PROMISE_ADAPTER_CORE_H
#define XPP_PROMISE_ADAPTER_CORE_H

#include <atomic>
#include <cstdint>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/pair.h>
#include <xpp/panic.h>
#include <xpp/promise/allocator.h>
#include <xpp/promise/error.h>
#include <xpp/promise/node.h>
#include <xpp/void.h>

namespace xpp {

/* ── Forward declarations ────────────────────────────────────────── */

template <class T> class PromiseResolver;

namespace _ {

template <class T> Pair<Promise<T>, PromiseResolver<T>> manual_promise(const LoopRef *owner);

/* ── ResolveState<T> ─────────────────────────────────────────────── */

/**
 * @brief Shared state behind every xpp::async() / adapt() promise.
 *
 * Tri-state publication protocol: resolve() claims Waiting→Resolving
 * (exactly-once via CAS), writes the payload, then release-stores
 * Ready. A poller only reads the payload after an acquire-load of
 * Ready — that load/release-store pair is the happens-before edge that
 * makes the payload safe to read. (A two-state bool resolved *before*
 * the payload write left the write unordered with concurrent pollers:
 * a poller could acquire the flag and race on `value` — TSan-visible,
 * a torn read for non-word-sized types.)
 */
template <class T> struct ResolveState {
  enum State : uint8_t {
    Waiting   = 0, ///< No resolve() in progress.
    Resolving = 1, ///< resolve() claimed the state; payload write in flight.
    Ready     = 2, ///< Payload published (release); safe to read.
  };

  // A rejection is published by the same release store as a value.
  Failure            exception;
  Option<T>          value;
  AtomicPromiseWaker waker;
  std::atomic<State> state{Waiting};

  bool ready() const {
    return state.load(std::memory_order_acquire) == Ready;
  }

  bool claim() {
    auto expected = Waiting;
    return state.compare_exchange_strong(expected, Resolving, std::memory_order_acq_rel);
  }

  void publish() {
    state.store(Ready, std::memory_order_release);
    waker.wake();
  }
};

// Unit signals include timers. Typed payloads keep Arc's allocation path
// for arbitrary size and extended alignment, including C++11.
template <class T>
using ResolveAlloc =
  typename std::conditional<std::is_same<T, Void>::value, SignalAllocator, GlobalAllocator>::type;
template <class T> using ResolveRef  = Arc<ResolveState<T>, ResolveAlloc<T>>;
template <class T> using ResolveWeak = ArcWeak<ResolveState<T>, ResolveAlloc<T>>;

/* ── poll_state helper (shared by all node types) ────────────────── */

// A concurrent publisher either sees the registration or leaves a result
// this poll can take directly. Remove the now redundant wake in that case.
template <class State> inline bool ready_after_register(State &s, const PromiseContext &cx) {
  s.waker.register_by_ref(cx.waker());
  if (!s.ready()) return false;
  s.waker.take_waker();
  return true;
}

template <class T> inline Option<T> poll_state(ResolveState<T> &s, const PromiseContext &cx) {
  if (!s.ready() && !ready_after_register(s, cx)) return none;
  if (s.exception) return cx.fail(std::move(s.exception));
  return std::move(s.value);
}

// Only operations whose completion requires loop dispatch carry a loop
// reference. Worker results and user-supplied resolvers can finish anywhere.
template <class Node> class LoopBoundNode final : public Node {
public:
  template <class... Args>
  LoopBoundNode(const LoopRef &owner, Args &&...args)
      : Node(std::forward<Args>(args)...), m_owner(owner) {}

  Option<typename Node::ValueType> poll(const PromiseContext &cx) override {
    auto value = Node::poll(cx);
    if (!value && !cx.failed()) cx.pending_on(*m_owner);
    return value;
  }

private:
  LoopRef m_owner;
};

/* ── ManualResolveNode<T> ────────────────────────────────────────── */

template <class T> class ManualResolveNode : public PromiseNode<T> {
public:
  using ValueType = typename PromiseNode<T>::ValueType;
  explicit ManualResolveNode(ResolveRef<ValueType> state) : m_state(std::move(state)) {}
  Option<ValueType> poll(const PromiseContext &cx) override {
    return poll_state(*m_state, cx);
  }

private:
  ResolveRef<ValueType> m_state;
};

/* ── AdapterPromiseNode<T, Adapter> ──────────────────────────────── */

template <class T, class Adapter> class AdapterPromiseNode : public PromiseNode<T> {
public:
  using ValueType = typename PromiseNode<T>::ValueType;

  template <class... AdapterArgs>
  explicit AdapterPromiseNode(AdapterArgs &&...args)
      : m_state(ResolveRef<ValueType>::make()),
        m_adapter(PromiseResolver<T>(ResolveRef<ValueType>::downgrade(m_state)),
                  std::forward<AdapterArgs>(args)...) {}

  ~AdapterPromiseNode() override {
    // Drop the consumer before the adapter stops its operation. Synchronous
    // cancellation callbacks must see an expired resolver, not wake a loser
    // of race() or a task that is already being destroyed.
    auto released = std::move(m_state);
  }

  Option<ValueType> poll(const PromiseContext &cx) override {
    return poll_state(*m_state, cx);
  }

private:
  ResolveRef<ValueType>        m_state;
  Adapter                      m_adapter;
};

} // namespace _

/* ── PromiseResolver<T> ─────────────────────────────────────────────── */

template <class T> class PromiseResolver {
public:
  using ValueType = typename FixVoid<T>::Type;

  PromiseResolver()                                       = default;
  PromiseResolver(PromiseResolver &&) noexcept            = default;
  PromiseResolver &operator=(PromiseResolver &&) noexcept = default;
  PromiseResolver(const PromiseResolver &)                = delete;
  PromiseResolver &operator=(const PromiseResolver &)     = delete;

  void resolve(ValueType &&value) {
    auto  owner = m_weak.upgrade();
    auto *state = owner.as_deref();
    if (!state || !state->claim()) return;
    XPP_TRY {
      state->value = Option<ValueType>(std::forward<ValueType>(value));
    }
    XPP_CATCH(...) {
      // Once claimed, even a throwing payload move must settle the waiter.
      state->exception = _::current_failure();
    }
    state->publish();
  }

  template <class U = ValueType>
  typename std::enable_if<!std::is_reference<U>::value>::type resolve(const ValueType &value) {
    resolve(ValueType(value));
  }

  void reject(AsyncError error) {
    reject(_::async_failure(error));
  }

  void reject(_::Failure exception) {
    XPP_ASSERT(exception, "reject requires a failure");
    auto  owner = m_weak.upgrade();
    auto *state = owner.as_deref();
    if (!state || !state->claim()) return;
    state->exception = std::move(exception);
    state->publish();
  }

  bool is_pending() const {
    auto  owner = m_weak.upgrade();
    auto *state = owner.as_deref();
    return state && !state->ready();
  }

private:
  explicit PromiseResolver(_::ResolveWeak<ValueType> weak) : m_weak(std::move(weak)) {}
  _::ResolveWeak<ValueType> m_weak;

  friend class PromiseResolver<void>;
  template <class U, class A> friend class _::AdapterPromiseNode;
  template <class U>
  friend Pair<Promise<U>, PromiseResolver<U>> _::manual_promise(const _::LoopRef *);
};

/* ── PromiseResolver<void> ──────────────────────────────────────────── */

template <> class PromiseResolver<void> {
public:
  PromiseResolver()                                       = default;
  PromiseResolver(PromiseResolver &&) noexcept            = default;
  PromiseResolver &operator=(PromiseResolver &&) noexcept = default;
  PromiseResolver(const PromiseResolver &)                = delete;
  PromiseResolver &operator=(const PromiseResolver &)     = delete;

  void resolve() {
    m_resolver.resolve(Void{});
  }

  void reject(AsyncError error) {
    m_resolver.reject(error);
  }

  void reject(_::Failure exception) {
    m_resolver.reject(std::move(exception));
  }

  bool is_pending() const {
    return m_resolver.is_pending();
  }

private:
  explicit PromiseResolver(_::ResolveWeak<Void> weak) : m_resolver(std::move(weak)) {}
  PromiseResolver<Void> m_resolver;

  template <class U, class A> friend class _::AdapterPromiseNode;
  template <class U>
  friend Pair<Promise<U>, PromiseResolver<U>> _::manual_promise(const _::LoopRef *);
};

namespace _ {

// Fiber and worker callables both complete a resolver on their own stack.
template <class T, class Func> void invoke_and_resolve(PromiseResolver<T> &resolver, Func &fn) {
  resolver.resolve(fn());
}

template <class Func> void invoke_and_resolve(PromiseResolver<void> &resolver, Func &fn) {
  fn();
  resolver.resolve();
}

} // namespace _
} // namespace xpp

#endif // XPP_PROMISE_ADAPTER_CORE_H
