/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * broadcast.h - xpp::sync::broadcast: multi-producer, multi-consumer channel.
 *
 * Every sent value is seen by every connected receiver. The buffer is
 * bounded; when full, the oldest value is evicted. A receiver that falls
 * behind gets Lagged and resumes from the current head.
 *
 * Values are copied into each receiver's result, so T must be copyable.
 * The first async receive shares its cursor with pending operations so
 * they remain valid if the Receiver is moved or dropped.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_SYNC_BROADCAST_H
#define XPP_SYNC_BROADCAST_H

#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/arc.h>
#include <xpp/pair.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/sync/notify.h>
#include <xpp/sys/internal.h>

namespace xpp {
namespace sync {
namespace broadcast {

template <typename T> struct SendError;
enum class RecvError;
enum class TryRecvError;

namespace _ {

template <class T> struct ReceiverState {
  struct Channel {
    using Slot = typename std::aligned_storage<sizeof(T), alignof(T)>::type;

    Slot                          *m_buf;
    size_t                         m_cap;
    xpp::sys::_::Atomic<uint64_t>  m_head{0}; ///< oldest retained sequence
    xpp::sys::_::Atomic<uint64_t>  m_tail{0}; ///< next sequence to write
    xpp::sys::_::Atomic<size_t>    m_sender_count{1};
    xpp::sys::_::Atomic<size_t>    m_live_receivers{1};
    xpp::sys::_::Atomic<bool>      m_closed{false};
    xpp::sys::_::Mutex             m_mutex;
    xpp::sync::_::WaitList         m_notify;

    explicit Channel(size_t cap)
        : m_buf(xpp::_::require_allocation(new(std::nothrow) Slot[cap])), m_cap(cap) {
      XPP_ASSERT(cap > 0, "broadcast channel capacity must be positive");
    }

    ~Channel() {
      xpp::sys::_::Lock  lock(m_mutex);
      uint64_t           head = m_head.load(std::memory_order_relaxed);
      uint64_t           tail = m_tail.load(std::memory_order_relaxed);
      while (head < tail) {
        slot(static_cast<size_t>(head % m_cap))->~T();
        ++head;
      }
      delete[] m_buf;
    }

    T *slot(size_t index) {
      return reinterpret_cast<T *>(&m_buf[index]);
    }

    bool close_locked() {
      return !m_closed.exchange(true, std::memory_order_acq_rel);
    }
  };

  Arc<Channel> m_chan;
  // Both fields are protected by the channel mutex.
  uint64_t m_cursor;
  bool     m_active = true;

  explicit ReceiverState(Arc<Channel> ch, uint64_t cursor = 0)
      : m_chan(std::move(ch)), m_cursor(cursor) {}

  xpp::Result<T, TryRecvError> try_recv_locked();
};

} // namespace _

template <typename T> struct SendError {
  enum Kind {
    NoReceiver
  };
  Kind kind;
  T    value;
};

enum class RecvError {
  Lagged,
  Closed,
};

enum class TryRecvError {
  Empty,
  Closed,
  Lagged,
};

template <class T> class Receiver;

template <class T> class Sender {
public:
  Sender(Sender &&) noexcept = default;
  Sender &operator=(Sender &&o) noexcept {
    if (this != &o) {
      drop();
      m_chan = std::move(o.m_chan);
    }
    return *this;
  }
  Sender(const Sender &o) : m_chan(o.m_chan) {
    if (m_chan) m_chan->m_sender_count.fetch_add(1, std::memory_order_relaxed);
  }
  Sender &operator=(const Sender &o) {
    if (this != &o) {
      drop();
      m_chan = o.m_chan;
      if (m_chan) m_chan->m_sender_count.fetch_add(1, std::memory_order_relaxed);
    }
    return *this;
  }
  ~Sender() {
    drop();
  }

  xpp::Promise<xpp::Result<size_t, SendError<T>>> send(T value) {
    return xpp::resolve(try_send(std::move(value)));
  }

  xpp::Result<size_t, SendError<T>> try_send(T value);
  Receiver<T>                       subscribe();

  size_t len() const {
    if (!m_chan) return 0;
    uint64_t head = m_chan->m_head.load(std::memory_order_acquire);
    uint64_t tail = m_chan->m_tail.load(std::memory_order_acquire);
    return tail >= head ? static_cast<size_t>(tail - head) : 0;
  }

  size_t receiver_count() const {
    return m_chan ? m_chan->m_live_receivers.load(std::memory_order_relaxed) : 0;
  }

  void close();

private:
  template <class U> friend Pair<Sender<U>, Receiver<U>> channel(size_t cap);
  template <class U> friend class Receiver;
  using Chan = typename _::ReceiverState<T>::Channel;

  Arc<Chan> m_chan;

  explicit Sender(Arc<Chan> c) : m_chan(std::move(c)) {}

  void drop() {
    if (!m_chan) return;
    if (m_chan->m_sender_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      bool closed;
      {
        xpp::sys::_::Lock lock(m_chan->m_mutex);
        closed = m_chan->close_locked();
      }
      if (closed) m_chan->m_notify.wake_all();
    }
  }
};

template <class T> class Receiver {
public:
  Receiver(Receiver &&) noexcept = default;

  Receiver &operator=(Receiver &&o) noexcept {
    if (this != &o) {
      detach();
      m_local  = std::move(o.m_local);
      m_shared = std::move(o.m_shared);
    }
    return *this;
  }

  Receiver(const Receiver &)            = delete;
  Receiver &operator=(const Receiver &) = delete;

  ~Receiver() {
    detach();
  }

  xpp::Promise<xpp::Result<T, RecvError>> recv();
  xpp::Result<T, TryRecvError>            try_recv();

private:
  template <class U> friend class Sender;
  template <class U> friend Pair<Sender<U>, Receiver<U>> channel(size_t cap);

  using State = _::ReceiverState<T>;
  // Synchronous subscribers keep their cursor inline. Once recv() can
  // outlive this handle, both APIs advance the same shared cursor.
  State              m_local;
  Option<Arc<State>> m_shared;

  explicit Receiver(Arc<typename State::Channel> channel, uint64_t cursor = 0)
      : m_local(std::move(channel), cursor) {}

  Arc<State> share() {
    xpp::sys::_::Lock lock(m_local.m_chan->m_mutex);
    if (!m_shared) m_shared = Arc<State>::make(m_local);
    return Option<Arc<State>>(m_shared).unwrap();
  }

  void detach() {
    if (!m_local.m_chan) return;
    auto *ch = m_local.m_chan.get();
    ch->m_live_receivers.fetch_sub(1, std::memory_order_acq_rel);
    if (!m_shared) return;
    {
      xpp::sys::_::Lock lock(ch->m_mutex);
      m_shared.as_deref()->m_active = false;
    }
    ch->m_notify.wake_all();
  }
};

template <class T> Pair<Sender<T>, Receiver<T>> channel(size_t cap) {
  static_assert(std::is_copy_constructible<T>::value,
                "broadcast values must be copy-constructible so every receiver can read them");
  using Chan = typename _::ReceiverState<T>::Channel;
  auto ch    = Arc<Chan>::make(cap);
  return {Sender<T>(ch), Receiver<T>(std::move(ch))};
}

template <class T> xpp::Result<size_t, SendError<T>> Sender<T>::try_send(T value) {
  if (!m_chan) return xpp::err(SendError<T>{SendError<T>::NoReceiver, std::move(value)});
  auto *ch = m_chan.get();

  xpp::sys::_::Lock lock(ch->m_mutex);

  if (ch->m_closed.load(std::memory_order_acquire))
    return xpp::err(SendError<T>{SendError<T>::NoReceiver, std::move(value)});

  size_t n = ch->m_live_receivers.load(std::memory_order_acquire);
  if (n == 0) return xpp::err(SendError<T>{SendError<T>::NoReceiver, std::move(value)});

  uint64_t head = ch->m_head.load(std::memory_order_relaxed);
  uint64_t tail = ch->m_tail.load(std::memory_order_relaxed);
  if (tail - head == ch->m_cap) {
    ch->slot(static_cast<size_t>(head % ch->m_cap))->~T();
    ++head;
    ch->m_head.store(head, std::memory_order_release);
  }

  new (ch->slot(static_cast<size_t>(tail % ch->m_cap))) T(std::move(value));
  ch->m_tail.store(tail + 1, std::memory_order_release);
  lock.unlock();
  ch->m_notify.wake_all();
  return xpp::ok(n);
}

template <class T> Receiver<T> Sender<T>::subscribe() {
  auto    *ch = m_chan.get();
  uint64_t pos;
  {
    xpp::sys::_::Lock lock(ch->m_mutex);
    ch->m_live_receivers.fetch_add(1, std::memory_order_relaxed);
    pos = ch->m_tail.load(std::memory_order_relaxed);
  }
  return Receiver<T>(m_chan, pos);
}

template <class T> void Sender<T>::close() {
  if (!m_chan) return;
  bool closed;
  {
    xpp::sys::_::Lock lock(m_chan->m_mutex);
    closed = m_chan->close_locked();
  }
  if (closed) m_chan->m_notify.wake_all();
}

template <class T> xpp::Result<T, TryRecvError> _::ReceiverState<T>::try_recv_locked() {
  auto *ch = m_chan.get();
  if (!m_active) return xpp::err(TryRecvError::Closed);

  uint64_t head = ch->m_head.load(std::memory_order_relaxed);
  uint64_t tail = ch->m_tail.load(std::memory_order_relaxed);

  if (m_cursor < head) {
    m_cursor = head;
    return xpp::err(TryRecvError::Lagged);
  }
  if (m_cursor >= tail) {
    return xpp::err(ch->m_closed.load(std::memory_order_acquire) ? TryRecvError::Closed
                                                                 : TryRecvError::Empty);
  }

  T value = *ch->slot(static_cast<size_t>(m_cursor % ch->m_cap));
  ++m_cursor;
  return xpp::ok(std::move(value));
}

template <class T> xpp::Result<T, TryRecvError> Receiver<T>::try_recv() {
  if (!m_local.m_chan) return xpp::err(TryRecvError::Closed);
  xpp::sys::_::Lock  lock(m_local.m_chan->m_mutex);
  auto              *state = m_shared ? m_shared.as_deref() : &m_local;
  return state->try_recv_locked();
}

template <class T> xpp::Promise<xpp::Result<T, RecvError>> Receiver<T>::recv() {
  using RecvResult = xpp::Result<T, RecvError>;
  if (!m_local.m_chan) return xpp::resolve<RecvResult>(xpp::err(RecvError::Closed));

  auto state = share();
  return xpp::sync::_::wait_for<RecvResult>(
    [state](xpp::sync::_::WaitList::Listener &listener,
            const PromiseContext             &cx) -> Option<RecvResult> {
      auto              *ch = state->m_chan.get();
      xpp::sys::_::Lock  lock(ch->m_mutex);
      auto               r = state->try_recv_locked();
      if (r.is_ok()) return RecvResult(xpp::ok(std::move(r).unwrap()));
      if (r.unwrap_err() == TryRecvError::Empty) {
        ch->m_notify.listen(listener, cx);
        return none;
      }
      return RecvResult(
        xpp::err(r.unwrap_err() == TryRecvError::Closed ? RecvError::Closed : RecvError::Lagged));
    });
}

} // namespace broadcast
} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_BROADCAST_H
