/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TASK_LOCAL_H
#define XPP_TASK_LOCAL_H

#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/promise.h>
#include <xpp/promise/waker.h>
#include <xpp/string.h>

namespace xpp {
namespace _ {

class TaskState;
// A standalone root can finish without ever acquiring a tree. Keep a
// cleanup ticket in its driver so even a destructor can defer publication
// to a different loop without allocating. The driver owns the first count.
struct LocalRoot {
  explicit LocalRoot(const PromiseWaker &initial) : waker(initial) {}

  WakeState *wake_state() const noexcept {
    return waker.state();
  }

  TaskState *(*lookup)(LocalRoot *, bool create) = nullptr;
  void (*last)(LocalRoot *)                      = nullptr;
  PromiseWaker        waker;
  const RuntimeState *runtime                    = nullptr;
  std::atomic<size_t> outstanding{1};
  bool                waiting = false;

  void retain() {
    waiting = true;
    outstanding.fetch_add(1, std::memory_order_relaxed);
  }
  void release() {
    if (outstanding.fetch_sub(1, std::memory_order_acq_rel) == 1) last(this);
  }
};

struct LocalKey {};
struct Binding;
using Bindings = Option<Arc<Binding>>;

// A submitted child shares the immutable chain head. A Bytes handle can
// have a writable alias left over from its original buffer, so freeze the
// visible bytes once when binding and share that snapshot thereafter.
struct Binding {
  template <class T>
  Binding(const Arc<LocalKey> &key, const T &value, Bindings outer)
      : key(key), outer(std::move(outer)),
        value(require_allocation(::new(std::nothrow) const T(snapshot(value)))),
        destroy([](const void *p) { ::delete static_cast<const T *>(p); }) {}
  ~Binding() {
    destroy(value);
  }
  Binding(const Binding &)            = delete;
  Binding &operator=(const Binding &) = delete;

  template <class T> static T snapshot(const T &value) {
    return value;
  }
  static Bytes snapshot(const Bytes &value) {
    return Bytes::from(value.data(), value.size());
  }

  Arc<LocalKey> key;
  Bindings      outer;
  const void   *value;
  void (*destroy)(const void *);
};

// TLS identifies the currently executing poll, never a worker's permanent
// context. A nested event loop dispatches unrelated callbacks at a new depth.
class TaskContext {
public:
  TaskContext(TaskState *task, const Bindings &bindings)
      : m_previous(current()), m_depth(xEventLoopRunDepth()), m_task(task), m_bindings(bindings) {
    current() = this;
  }
  TaskContext(TaskState *task, LocalRoot *root, const Bindings &bindings)
      : TaskContext(task, bindings) {
    if (!task) m_root = root;
  }
  explicit TaskContext(const Bindings &bindings) : TaskContext(nullptr, bindings) {
    if (m_previous && m_previous->m_depth == m_depth) {
      m_task = m_previous->m_task;
      m_root = m_previous->m_root;
    }
  }
  ~TaskContext() {
    current() = m_previous;
  }
  TaskContext(const TaskContext &)            = delete;
  TaskContext &operator=(const TaskContext &) = delete;

  static TaskState *task(bool create = true) {
    auto *ctx = visible();
    if (!ctx) return nullptr;
    return ctx->m_root ? ctx->m_root->lookup(ctx->m_root, create) : ctx->m_task;
  }

  // Membership and placement checks never need to promote a lazy root.
  static TaskState *current_task() {
    return task(false);
  }

  static LocalRoot *local_root() {
    auto *ctx = visible();
    return ctx ? ctx->m_root : nullptr;
  }

  static Bindings snapshot() {
    auto *ctx = visible();
    return ctx ? ctx->m_bindings : Bindings();
  }

  static const Binding *binding() {
    auto *ctx = visible();
    return ctx ? ctx->m_bindings.as_deref() : nullptr;
  }

private:
  static const TaskContext *&current() {
    static thread_local const TaskContext *top = nullptr;
    return top;
  }

  static const TaskContext *visible() {
    auto *top = current();
    return top && top->m_depth == xEventLoopRunDepth() ? top : nullptr;
  }

  const TaskContext *m_previous;
  unsigned           m_depth;
  TaskState         *m_task;
  LocalRoot         *m_root = nullptr;
  const Bindings    &m_bindings;
};

template <class T> class BoundTask final : public PromiseNode<T> {
public:
  BoundTask(Bindings bindings, Promise<T> promise)
      : m_bindings(std::move(bindings)), m_body(_extract_node(std::move(promise))) {}

  ~BoundTask() override {
    TaskContext context(m_bindings);
    m_body.reset();
  }

  Option<typename PromiseNode<T>::ValueType> poll(const PromiseContext &cx) override {
    TaskContext context(m_bindings);
    return m_body->poll(cx);
  }

private:
  Bindings          m_bindings;
  OwnPromiseNode<T> m_body;
};

template <class T> Promise<T> bind_task(Bindings bindings, Promise<T> promise) {
  return Promise<T>(OwnPromiseNode<T>(
    promise::allocate<BoundTask<T>>(nullptr, std::move(bindings), std::move(promise))));
}

} // namespace _

namespace task {

/// A typed key for an immutable task-local value. Copies identify the same key.
template <class T> class Local {
  static_assert(std::is_same<T, typename std::decay<T>::type>::value &&
                  (std::is_arithmetic<T>::value || std::is_enum<T>::value ||
                   std::is_same<T, String>::value || std::is_same<T, Bytes>::value),
                "Local requires an arithmetic value, enum, String or Bytes");

public:
  Option<T> get() const {
    for (auto *entry = _::TaskContext::binding(); entry; entry = entry->outer.as_deref()) {
      if (entry->key.get() == m_key.get()) return *static_cast<const T *>(entry->value);
    }
    return none;
  }

  template <class F>
  auto with(const T &value, F &&fn) const -> decltype(xpp::lazy(std::forward<F>(fn))) {
    auto frame = Arc<_::Binding>::make(m_key, value, _::TaskContext::snapshot());
    return _::bind_task(std::move(frame), xpp::lazy(std::forward<F>(fn)));
  }

private:
  Arc<_::LocalKey> m_key = Arc<_::LocalKey>::make();
};

} // namespace task
} // namespace xpp

#endif // XPP_TASK_LOCAL_H
