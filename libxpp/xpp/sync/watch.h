/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * watch.h - xpp::sync::watch: single-value, version-tracked broadcast channel.
 *
 * Only the latest value is retained. Receivers independently track which
 * version they have "seen" via changed() or borrow_and_update().
 *
 * Aligned with tokio::sync::watch. The receiver's seen version and active
 * state live in shared ReceiverState so a pending wait survives moving or
 * destroying the Receiver handle.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_SYNC_WATCH_H
#define XPP_SYNC_WATCH_H

#include <utility>

#include <xpp/arc.h>
#include <xpp/pair.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/sync/notify.h>
#include <xpp/sys/internal.h>
#include <xpp/sys/mutex.h>

namespace xpp {
namespace sync {
namespace watch {

namespace _ {

template <class T> struct Value {
  T        m_value;
  uint64_t m_version = 0;

  template <typename... Args>
  explicit Value(Args &&...args) : m_value(std::forward<Args>(args)...) {}
};

// Dropping an endpoint must not reacquire the value lock. A Ref can be
// the last owner of the storage while the endpoint counts reach zero.
template <class T> struct State {
  xpp::sys::Mutex<Value<T>>      m_value;
  xpp::sys::_::Atomic<uint64_t>  m_sender_count{1};
  xpp::sys::_::Atomic<uint64_t>  m_receiver_count{1};
  xpp::sync::_::WaitList         m_notify;
  explicit State(const T &init) : m_value(init) {}
};

template <class T> struct ReceiverState {
  xpp::sys::_::Atomic<uint64_t> m_seen{0};
  xpp::sys::_::Atomic<bool>     m_active{true};
};

} // namespace _

// ── Error types ──────────────────────────────────────────────────────

template <typename T> struct SendError {
  enum Kind {
    NoReceiver
  };
  Kind kind;
  T    value;
};

struct RecvError {};

template <class T> class Ref {
public:
  Ref(Ref &&) noexcept = default;
  Ref &operator=(Ref &&other) noexcept {
    if (this != &other) {
      m_guard = std::move(other.m_guard);
      m_state = std::move(other.m_state);
    }
    return *this;
  }
  Ref(const Ref &)            = delete;
  Ref &operator=(const Ref &) = delete;

  const T &operator*() const noexcept {
    return (*m_guard).m_value;
  }
  const T *operator->() const noexcept {
    return &(*m_guard).m_value;
  }

  Ref(Arc<_::State<T>> state, xpp::sys::MutexGuard<_::Value<T>> g)
      : m_state(std::move(state)), m_guard(std::move(g)) {}

private:
  Arc<_::State<T>>                   m_state;
  xpp::sys::MutexGuard<_::Value<T>>  m_guard;
};

template <class T> class Receiver;

template <class T> class Sender {
public:
  Sender(Sender &&) noexcept = default;
  Sender &operator=(Sender &&o) noexcept {
    if (this != &o) {
      drop();
      m_state = std::move(o.m_state);
    }
    return *this;
  }
  Sender(const Sender &o) : m_state(o.m_state) {
    if (m_state) m_state->m_sender_count.fetch_add(1, std::memory_order_relaxed);
  }
  Sender &operator=(const Sender &o) {
    if (this != &o) {
      drop();
      m_state = o.m_state;
      if (m_state) m_state->m_sender_count.fetch_add(1, std::memory_order_relaxed);
    }
    return *this;
  }
  ~Sender() {
    drop();
  }

  xpp::Result<T, SendError<T>> send(T value);

  Ref<T> borrow() {
    return Ref<T>(m_state, m_state->m_value.lock());
  }

  Receiver<T> subscribe();

  size_t receiver_count() const {
    return m_state ? m_state->m_receiver_count.load(std::memory_order_acquire) : 0;
  }

  bool is_closed() const {
    return receiver_count() == 0;
  }

  xpp::Promise<void> closed();

private:
  template <class U> friend class Receiver;
  template <class U> friend Pair<Sender<U>, Receiver<U>> channel(const U &);

  using State = _::State<T>;
  Arc<State> m_state;

  explicit Sender(Arc<State> s) : m_state(std::move(s)) {}
  void drop();
};

template <class T> class Receiver {
public:
  Receiver(Receiver &&o) noexcept
      : m_state(std::move(o.m_state)), m_receiver(std::move(o.m_receiver)) {}

  Receiver &operator=(Receiver &&o) noexcept {
    if (this != &o) {
      if (m_state) deactivate_state();
      m_state    = std::move(o.m_state);
      m_receiver = std::move(o.m_receiver);
    }
    return *this;
  }
  Receiver(const Receiver &)            = delete;
  Receiver &operator=(const Receiver &) = delete;

  ~Receiver() {
    if (m_state) deactivate_state();
  }

  xpp::Promise<xpp::Result<void, RecvError>> changed();
  xpp::Result<bool, RecvError>               has_changed();
  Ref<T>                                     borrow() {
    return Ref<T>(m_state, m_state->m_value.lock());
  }
  Ref<T> borrow_and_update();

private:
  template <class U> friend class Sender;
  template <class U> friend Pair<Sender<U>, Receiver<U>> channel(const U &);
  using State = typename Sender<T>::State;

  Arc<State>               m_state;
  Arc<_::ReceiverState<T>> m_receiver;

  Receiver(Arc<State> s, Arc<_::ReceiverState<T>> r)
      : m_state(std::move(s)), m_receiver(std::move(r)) {}

  void deactivate_state() {
    m_receiver->m_active.store(false, std::memory_order_release);
    auto *s = m_state.get();
    s->m_receiver_count.fetch_sub(1, std::memory_order_acq_rel);
    s->m_notify.wake_all();
  }
};

template <class T> Receiver<T> Sender<T>::subscribe() {
  auto g  = m_state->m_value.lock();
  auto rs = Arc<_::ReceiverState<T>>::make();
  m_state->m_receiver_count.fetch_add(1, std::memory_order_relaxed);
  rs->m_seen.store(g->m_version, std::memory_order_relaxed);
  return Receiver<T>(m_state, std::move(rs));
}

template <class T> xpp::Result<T, SendError<T>> Sender<T>::send(T value) {
  if (!m_state) return xpp::err(SendError<T>{SendError<T>::NoReceiver, std::move(value)});

  xpp::Option<T> old;
  {
    auto  g = m_state->m_value.lock();
    auto &v = *g;
    if (is_closed()) return xpp::err(SendError<T>{SendError<T>::NoReceiver, std::move(value)});

    old       = xpp::some(std::move(v.m_value));
    v.m_value = std::move(value);
    ++v.m_version;
  }
  m_state->m_notify.wake_all();
  return xpp::ok(std::move(old).unwrap());
}

template <class T> void Sender<T>::drop() {
  if (!m_state) return;
  if (m_state->m_sender_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    m_state->m_notify.wake_all();
  }
}

template <class T> xpp::Result<bool, RecvError> Receiver<T>::has_changed() {
  if (!m_state || !m_receiver->m_active.load(std::memory_order_acquire))
    return xpp::err(RecvError{});
  auto     g       = m_state->m_value.lock();
  uint64_t current = g->m_version;
  if (current != m_receiver->m_seen.load(std::memory_order_acquire)) return xpp::ok(true);
  if (!m_state->m_sender_count.load(std::memory_order_acquire)) return xpp::err(RecvError{});
  return xpp::ok(false);
}

template <class T> Ref<T> Receiver<T>::borrow_and_update() {
  auto g = m_state->m_value.lock();
  m_receiver->m_seen.store(g->m_version, std::memory_order_release);
  return Ref<T>(m_state, std::move(g));
}

template <class T> xpp::Promise<xpp::Result<void, RecvError>> Receiver<T>::changed() {
  using ChangeResult = xpp::Result<void, RecvError>;
  if (!m_state || !m_receiver->m_active.load(std::memory_order_acquire))
    return xpp::resolve<ChangeResult>(xpp::err(RecvError{}));

  auto state    = m_state;
  auto receiver = m_receiver;
  return xpp::sync::_::wait_for<ChangeResult>(
    [state, receiver](xpp::sync::_::WaitList::Listener &listener,
                      const PromiseContext             &cx) -> Option<ChangeResult> {
      auto g = state->m_value.lock();
      if (!receiver->m_active.load(std::memory_order_acquire))
        return ChangeResult(xpp::err(RecvError{}));
      uint64_t current = g->m_version;
      if (current != receiver->m_seen.load(std::memory_order_acquire)) {
        receiver->m_seen.store(current, std::memory_order_release);
        return ChangeResult(xpp::ok);
      }
      state->m_notify.listen(listener, cx);
      // Endpoint drops do not take the value lock. Check both predicates
      // after registering to cover a concurrent drop before listen().
      if (!state->m_sender_count.load(std::memory_order_acquire) ||
          !receiver->m_active.load(std::memory_order_acquire))
        return ChangeResult(xpp::err(RecvError{}));
      return none;
    });
}

template <class T> xpp::Promise<void> Sender<T>::closed() {
  if (!m_state) return xpp::resolve();

  auto state = m_state;
  return xpp::sync::_::wait_for<void>(
    [state](xpp::sync::_::WaitList::Listener &listener, const PromiseContext &cx) -> Option<Void> {
      state->m_notify.listen(listener, cx);
      if (!state->m_receiver_count.load(std::memory_order_acquire) ||
          !state->m_sender_count.load(std::memory_order_acquire))
        return Void{};
      return none;
    });
}

template <class T> Pair<Sender<T>, Receiver<T>> channel(const T &init) {
  auto s  = Arc<typename Sender<T>::State>::make(init);
  auto rs = Arc<_::ReceiverState<T>>::make();
  return {Sender<T>(s), Receiver<T>(s, std::move(rs))};
}

} // namespace watch
} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_WATCH_H
