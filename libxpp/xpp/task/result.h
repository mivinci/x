/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * result.h - Transfer task completions without moving thread-local values.
 */

#ifndef XPP_TASK_RESULT_H
#define XPP_TASK_RESULT_H

#include <array>
#include <mutex>
#if __cplusplus >= 201402L
#include <shared_mutex>
#endif
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <xpp/panic.h>
#include <xpp/task/state.h>

namespace xpp {

template <class T, class Allocator> class Rc;
template <class T, class Allocator> class Weak;
namespace io {
class AsyncFd;
}
namespace sys {
template <class T> class MutexGuard;
}

namespace _ {

// Propagate known thread affinity through typed wrappers, including
// Option, Result, tuples, containers, join handles and join sets. Inspecting
// the fields of an arbitrary user-defined class requires xpp-check.
template <class T> struct LocalResult : std::false_type {};
template <class... T> struct ContainsLocal;
template <> struct ContainsLocal<> : std::false_type {};
template <class T, class... Rest>
struct ContainsLocal<T, Rest...>
    : std::conditional<LocalResult<typename std::decay<T>::type>::value, std::true_type,
                       ContainsLocal<Rest...>>::type {};

template <template <class...> class Wrapper, class... T>
struct LocalResult<Wrapper<T...>> : ContainsLocal<T...> {};
template <class T, size_t N> struct LocalResult<std::array<T, N>> : LocalResult<T> {};
template <class T, class A> struct LocalResult<Rc<T, A>> : std::true_type {};
template <class T, class A> struct LocalResult<Weak<T, A>> : std::true_type {};
template <> struct LocalResult<io::AsyncFd> : std::true_type {};
template <class T> struct LocalResult<sys::MutexGuard<T>> : std::true_type {};
template <class M> struct LocalResult<std::unique_lock<M>> : std::true_type {};
#if __cplusplus >= 201402L
template <class M> struct LocalResult<std::shared_lock<M>> : std::true_type {};
#endif

// Only the loop owner touches value and registered. The single transferable
// ticket can request disposal from anywhere, including after loop shutdown.
template <class T> class LocalTicket {
  struct Slot : LoopTask, ReadyTask {
    explicit Slot(Option<T> input)
        : owner(LoopState::get(EventLoop::current())), value(std::move(input)) {
      cancel   = [](LoopTask *entry) { static_cast<Slot *>(entry)->close(); };
      dispatch = [](ReadyTask *entry, bool) {
        auto *slot = static_cast<Slot *>(entry);
        auto  keep = slot->queued.take();
        slot->close();
      };
    }

    void close() {
      if (!registered) return;
      auto keep = registered.take();
      xListDel(static_cast<LoopTask *>(this));
      value = none;
    }

    LoopRef           owner;
    Option<T>         value;
    Option<Arc<Slot>> registered;
    Option<Arc<Slot>> queued;
    // The final reference acknowledges disposal, including when enqueue
    // loses to shutdown and the loop still owns the registered value.
    TaskCleanup cleanup;
  };

public:
  explicit LocalTicket(Option<T> value) : m_slot(Arc<Slot>::make(std::move(value))) {
    auto *slot       = m_slot.as_deref();
    slot->registered = m_slot;
    slot->owner->track(slot);
  }
  LocalTicket(LocalTicket &&) noexcept   = default;
  LocalTicket &operator=(LocalTicket &&) = delete;

  ~LocalTicket() {
    if (!m_slot) return;
    auto *slot = m_slot.as_deref();
    if (slot->owner->is_current_loop()) {
      slot->close();
      return;
    }
    slot->queued = m_slot;
    if (!slot->owner->enqueue(slot)) slot->queued = none;
  }

  void defer_discard() {
    auto *slot = m_slot.as_deref();
    if (!slot->owner->is_current_loop()) slot->cleanup.begin();
  }

  static bool check(const LoopState *owner) {
    // A stopped owner has already invalidated the value. Let the consumer
    // take the terminal error once, after the producer's cleanup barrier.
    if (owner->stopping()) return false;
    auto *current = TaskContext::current_task();
    auto *root    = TaskContext::local_root();
    if (!owner->is_current_loop() || (current && current->migratable()) ||
        (root && !root->wake->loop))
      XPP_THROW_AS(std::logic_error,
                   "local task result requires a pinned consumer on its owning loop");
    return true;
  }

  Option<T> take(const PromiseContext &cx) {
    auto *slot = m_slot.as_deref();
    if (!check(slot->owner.get())) return cx.cancel();
    auto value = slot->value.take();
    slot->close();
    return value;
  }

private:
  Option<Arc<Slot>> m_slot;
};

template <class T, bool Local = LocalResult<T>::value> struct TaskStorage {
  using Value  = typename FixVoid<T>::Type;
  using Stored = Value;

  static void store(Option<Stored> &slot, Option<Value> &&value) {
    slot = std::move(value);
  }
  static void discard(Option<Stored> &slot) {
    slot = none;
  }
  static void          check(const LoopState *) {}
  static Option<Value> take(Option<Stored> &&slot, const PromiseContext &) {
    return std::move(slot);
  }
};

template <class T> struct TaskStorage<T, true> {
  using Value  = T;
  using Stored = LocalTicket<T>;

  static void store(Option<Stored> &slot, Option<Value> &&value) {
    if (value) slot = Stored(std::move(value));
  }
  static void discard(Option<Stored> &slot) {
    slot.unwrap().defer_discard();
    slot = none;
  }
  static void check(const LoopState *owner) {
    if (!owner) XPP_THROW_AS(std::logic_error, "local task result requires a pinned producer");
    Stored::check(owner);
  }
  static Option<Value> take(Option<Stored> &&slot, const PromiseContext &cx) {
    return slot.unwrap().take(cx);
  }
};

} // namespace _
} // namespace xpp

#endif // XPP_TASK_RESULT_H
