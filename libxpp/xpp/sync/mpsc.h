/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * mpsc.h - xpp::sync::mpsc: bounded & unbounded MPSC channels.
 *
 * Bounded — channel<T>(cap):
 *   Backed by list::channel (lock-free ring buffer). send() may block
 *   when the buffer is full. Suspended senders wait in a FIFO.
 *
 * Unbounded — channel<T>():
 *   Backed by list::unbounded_channel (lock-free linked list). send()
 *   never blocks. Aligned with tokio::sync::mpsc.
 *
 * Dropping the last sender or the last read handle closes the channel.
 * A pending recv() retains the read end until completion or cancellation.
 *
 * ── Waiter protocol (tokio-aligned) ─────────────────────────────────
 *
 * Receivers park via a level-triggered poll node (RecvPromiseNode):
 * try_pop → empty → register the waker in the channel's
 * AtomicPromiseWaker slot → try_pop again → Pending. Every successful
 * push wakes the slot. The AtomicWaker state machine plus the
 * post-registration re-check make the register/push race
 * lost-wakeup-free (same structure as tokio's chan.rs). Late/duplicate
 * wakes are harmless: the spawn driver tolerates them.
 *
 * Senders (bounded, buffer full) park in a mutex-guarded FIFO of poll
 * nodes; the push attempt and the FIFO registration happen in one
 * critical section, so a concurrent pop cannot free capacity without
 * waking exactly one sender. The mutex only appears on the cold path
 * (buffer full); the data path stays lock-free.
 */

#ifndef XPP_SYNC_MPSC_H
#define XPP_SYNC_MPSC_H

#include <cstddef>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/loom/internal.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/sync/list.h>

namespace xpp {
namespace sync {
namespace mpsc {

// ── Error types (C++11, no coroutine dependency) ─────────────────────

/**
 * @brief Error returned by try_send() when the channel is full or closed.
 *
 * The unsent value is preserved in `value` so the caller can retry
 * or handle it without losing ownership.
 */
template <typename T> struct TrySendError {
  enum Kind {
    Full,   ///< Channel buffer is full (bounded only).
    Closed, ///< Channel has been closed; no more values accepted.
  };
  Kind kind;
  T    value;
};

/// Error returned by try_recv() when no value is available.
enum class TryRecvError {
  Empty,  ///< No value currently in the channel.
  Closed, ///< Channel closed and all values consumed.
};

// ── Bounded channel ──────────────────────────────────────────────────

namespace _ {

template <class T> class SendPromiseNode; // fwd — parks in Chan's writer FIFO

// A move-only receiver can still produce several lazy promises. Exclude
// competing polls before they touch the single-consumer queue or its waker.
class ReceiveGuard {
public:
  ReceiveGuard() = default;
  explicit ReceiveGuard(loom::_::Atomic<bool> &active) {
    acquire(active);
  }
  ReceiveGuard(const ReceiveGuard &)            = delete;
  ReceiveGuard &operator=(const ReceiveGuard &) = delete;
  ~ReceiveGuard() {
    release();
  }

  void acquire(loom::_::Atomic<bool> &active) {
    if (m_active) return; // Resuming the pending receive.
    if (active.exchange(true, std::memory_order_acquire))
      throw std::logic_error("mpsc receiver already has an active receive");
    m_active = &active;
  }

  void release() {
    if (m_active) m_active->store(false, std::memory_order_release);
    m_active = nullptr;
  }

private:
  loom::_::Atomic<bool> *m_active = nullptr;
};

// Pending receive nodes and the public receiver both own the read end.
// The channel can also have references held by senders waiting for space.
template <class ChanT> class ReadEnd {
public:
  explicit ReadEnd(Arc<ChanT> chan) : m_chan(std::move(chan)) {}
  ReadEnd(const ReadEnd &other) : m_chan(other.m_chan) {
    m_chan->m_receiver_count.fetch_add(1, std::memory_order_relaxed);
  }
  ReadEnd(ReadEnd &&) noexcept = default;
  ReadEnd &operator=(ReadEnd &&other) noexcept {
    if (this != &other) {
      release();
      m_chan = std::move(other.m_chan);
    }
    return *this;
  }
  ~ReadEnd() {
    release();
  }
  void release() {
    auto chan = std::move(m_chan);
    if (chan && chan->m_receiver_count.fetch_sub(1, std::memory_order_acq_rel) == 1) chan->close();
  }
  explicit operator bool() const {
    return static_cast<bool>(m_chan);
  }
  ChanT *operator->() const {
    return m_chan.get();
  }

private:
  Arc<ChanT> m_chan;
};

/**
 * @brief Shared state of a bounded channel.
 *
 * Waiter protocol — see the file header. m_rx_waker is the receiver
 * wake slot (lock-free, register→re-check→wake). m_tx_head/m_tx_tail
 * form the intrusive FIFO of suspended senders, entirely guarded by
 * m_tx_mtx; the fast paths (successful try_push / try_pop) never take
 * the mutex — it only appears on the backpressure path (buffer full),
 * where the sender is about to suspend anyway.
 */
template <class T> struct Chan {
  typedef T ValueType;

  list::Tx<T> m_tx;
  list::Rx<T> m_rx;

  /// Parked-receiver wake slot (see AtomicPromiseWaker).
  loom::_::Atomic<bool> m_receiving{false};
  AtomicPromiseWaker    m_rx_waker;

  /// Suspended senders (buffer full): intrusive doubly-linked FIFO.
  /// All guarded by m_tx_mtx.
  loom::_::Mutex               m_tx_mtx;
  SendPromiseNode<T>          *m_tx_head = nullptr;
  SendPromiseNode<T>          *m_tx_tail = nullptr;
  xpp::loom::_::Atomic<size_t> m_tx_waiter_count{0};

  xpp::loom::_::Atomic<size_t> m_sender_count{1};
  xpp::loom::_::Atomic<size_t> m_receiver_count{1};

  Chan(list::Tx<T> tx, list::Rx<T> rx) : m_tx(std::move(tx)), m_rx(std::move(rx)) {}

  bool closed() const {
    return m_tx.closed();
  }

  bool drained() const {
    return closed() && m_rx.empty();
  }

  bool try_push(T &value, loom::_::Lock *held = nullptr) {
    try {
      return m_tx.try_push(value);
    } catch (...) {
      // The ring either rolled back the reservation or published an
      // empty slot ahead of other messages. Both can unblock a waiter.
      if (held) held->unlock();
      m_rx_waker.wake();
      if (m_tx.count() < m_tx.capacity()) wake_one_writer();
      throw;
    }
  }

  Option<T> try_pop() {
    return m_rx.try_pop([this] { wake_one_writer(); });
  }

  /// Caller holds m_tx_mtx. Appends to the FIFO tail.
  void enqueue_writer_locked(SendPromiseNode<T> *w) {
    w->m_prev = m_tx_tail;
    w->m_next = nullptr;
    if (m_tx_tail)
      m_tx_tail->m_next = w;
    else
      m_tx_head = w;
    m_tx_tail = w;
    m_tx_waiter_count.fetch_add(1);
  }

  // A cancelled poll node may be destroyed immediately after unlock.
  // Transfer the waker under the mutex and only use the owned copy outside.
  bool wake_one_writer() {
    if (m_tx_waiter_count.load() == 0) return false;
    Option<PromiseWaker> wake;
    {
      loom::_::Lock g(m_tx_mtx);
      auto         *writer = m_tx_head;
      if (!writer) return false;
      writer->unregister_locked();
      wake = writer->m_waker.take();
    }
    wake.unwrap().wake();
    return true;
  }

  /// Closing prevents new registrations while existing waiters drain.
  void close() {
    if (!m_tx.close()) return;
    while (wake_one_writer()) {}
    m_rx_waker.wake();
  }
};

/**
 * @brief recv() node — level-triggered poll over the shared queue.
 *
 * try_pop; empty → register the waker; try_pop again (closes the
 * lost-wakeup window against a concurrent push); Pending. Retire the
 * registration as soon as the receive completes or is cancelled.
 */
template <class ChanT>
class RecvPromiseNode final : public xpp::_::PromiseNode<Option<typename ChanT::ValueType>> {
public:
  typedef Option<typename ChanT::ValueType> ValueType;
  typedef typename ChanT::ValueType         T;

  explicit RecvPromiseNode(const ReadEnd<ChanT> &chan) : m_chan(chan) {}

  ~RecvPromiseNode() {
    if (m_registered) m_chan->m_rx_waker.take_waker();
  }

  Option<ValueType> poll(const PromiseContext &cx) override {
    m_guard.acquire(m_chan->m_receiving);
    auto v = m_chan->try_pop();
    if (v.is_none() && !m_chan->drained()) {
      m_chan->m_rx_waker.register_by_ref(cx.waker());
      m_registered = true;
      v            = m_chan->try_pop();
      if (v.is_none() && !m_chan->drained()) return none;
    }
    if (m_registered) {
      m_chan->m_rx_waker.take_waker();
      m_registered = false;
    }
    m_guard.release();
    m_chan.release();
    return Option<ValueType>(std::move(v));
  }

private:
  ReadEnd<ChanT> m_chan;
  ReceiveGuard   m_guard;
  bool           m_registered = false;
};

/**
 * @brief send() node — push, or park in the writer FIFO when full.
 *
 * Fast path (space available): a lock-free try_push, no mutex. Slow
 * path (full): under the channel mutex, re-attempt the push and, if
 * still full, register in the FIFO — one critical section, so a
 * concurrent pop that frees capacity necessarily dequeues and wakes
 * this node.
 */
template <class T> class SendPromiseNode final : public xpp::_::PromiseNode<void> {
public:
  SendPromiseNode(Arc<Chan<T>> chan, T value)
      : m_chan(std::move(chan)), m_value(std::move(value)) {}

  ~SendPromiseNode() {
    if (!m_waiting) return;
    loom::_::Lock g(m_chan->m_tx_mtx);
    if (m_waker) {
      unregister_locked();
    } else if (!m_chan->closed()) {
      // We received a slot notification but were cancelled before using it.
      g.unlock();
      m_chan->wake_one_writer();
    }
  }

  Option<Void> poll(const PromiseContext &cx) override {
    if (m_done) return Option<Void>(Void{});

    /* Fast path — space available: lock-free push, no mutex. */
    if (!m_waiting && m_chan->try_push(m_value)) {
      m_done = true;
      m_chan->m_rx_waker.wake(); // data available — wake a parked receiver
      return Option<Void>(Void{});
    }

    loom::_::Lock g(m_chan->m_tx_mtx);
    // Publish the waiter before the final capacity check. The paired
    // sequence on pop frees capacity before checking the waiter count.
    // Sequential consistency prevents both sides from missing each other.
    if (!m_waker) {
      m_waker = cx.waker();
      m_chan->enqueue_writer_locked(this);
    }
    m_waiting       = true;
    const bool sent = m_chan->try_push(m_value, &g);
    if (!sent && !m_chan->closed()) return none;
    unregister_locked();
    m_waker   = none;
    m_waiting = false;
    m_done    = true;
    g.unlock();
    if (sent) m_chan->m_rx_waker.wake();
    return Option<Void>(Void{});
  }

private:
  friend struct Chan<T>;

  /// Caller holds m_chan->m_tx_mtx. O(1) unlink.
  void unregister_locked() {
    if (m_prev)
      m_prev->m_next = m_next;
    else
      m_chan->m_tx_head = m_next;
    if (m_next)
      m_next->m_prev = m_prev;
    else
      m_chan->m_tx_tail = m_prev;
    m_prev = m_next = nullptr;
    m_chan->m_tx_waiter_count.fetch_sub(1);
  }

  Arc<Chan<T>>         m_chan;
  T                    m_value;
  Option<PromiseWaker> m_waker;             // guarded by m_chan->m_tx_mtx
  SendPromiseNode<T>  *m_prev    = nullptr; // FIFO links, guarded by m_chan->m_tx_mtx
  SendPromiseNode<T>  *m_next    = nullptr;
  bool                 m_waiting = false; // poll owner only, including after a wake
  bool                 m_done    = false;
};

} // namespace _

template <class T> class Receiver;

/**
 * @brief Sender for the bounded MPSC channel.
 *
 * Cloneable. Multiple senders can call send() / try_send() concurrently.
 * The data path is lock-free (list::Tx). Pending sends join the writer
 * FIFO when the buffer is full.
 *
 * RAII close: when the last Sender drops, the channel auto-closes.
 *
 * @tparam T Value type. Must be move-constructible.
 *
 * @see Receiver, channel(size_t)
 */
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

  /**
   * @brief Asynchronously send a value. Suspends if full.
   *
   * @param value The value to send. Moved into the channel on success.
   * @return A promise. Resolves when the value is enqueued or silently
   *         dropped if the channel is closed.
   */
  Promise<void> send(T value);

  /**
   * @brief Synchronous, non-blocking send.
   *
   * @return Ok if the value was enqueued, or TrySendError on failure.
   */
  Result<Void, TrySendError<T>> try_send(T value);

  /**
   * @brief Explicitly close the channel. Idempotent.
   *
   * Wakes any blocked senders and receivers. The receiver can still
   * drain buffered values after close.
   */
  void close();

private:
  template <class U> friend class Receiver;
  template <class U> friend std::pair<Sender<U>, Receiver<U>> channel(size_t cap);

  Arc<_::Chan<T>> m_chan;
  explicit Sender(Arc<_::Chan<T>> c) : m_chan(std::move(c)) {}

  void drop() {
    if (!m_chan) return;
    if (m_chan->m_sender_count.fetch_sub(1, std::memory_order_acq_rel) == 1) close();
  }
};

/**
 * @brief Receiver for the bounded MPSC channel. Move-only.
 *
 * One receive at a time. Polling a second recv() or calling try_recv()
 * during a pending receive throws std::logic_error.
 *
 * @tparam T Value type.
 *
 * @see Sender, channel(size_t)
 */
template <class T> class Receiver {
public:
  Receiver(Receiver &&) noexcept            = default;
  Receiver &operator=(Receiver &&) noexcept = default;

  /**
   * @brief Asynchronously receive the next value. Suspends if empty.
   *
   * @return `some(T)` if a value was received, `none` if the channel
   *         is closed and empty.
   */
  Promise<Option<T>> recv();

  /**
   * @brief Synchronous, non-blocking receive.
   *
   * @return Ok(T) if a value is available, or TryRecvError.
   */
  Result<T, TryRecvError> try_recv();

private:
  template <class U> friend std::pair<Sender<U>, Receiver<U>> channel(size_t cap);
  _::ReadEnd<_::Chan<T>>                                      m_chan;
  explicit Receiver(Arc<_::Chan<T>> c) : m_chan(std::move(c)) {}
};

/* ── send() / recv() — one implementation for C++11 and C++20 ────── */

template <class T> Promise<void> Sender<T>::send(T value) {
  if (!m_chan) return xpp::resolve();
  return Promise<void>(xpp::_::OwnPromiseNode<void>(
    xpp::_::promise::allocate<_::SendPromiseNode<T>>(nullptr, m_chan, std::move(value))));
}

template <class T> Promise<Option<T>> Receiver<T>::recv() {
  if (!m_chan) return xpp::resolve(Option<T>(none));
  return Promise<Option<T>>(xpp::_::OwnPromiseNode<Option<T>>(
    xpp::_::promise::allocate<_::RecvPromiseNode<_::Chan<T>>>(nullptr, m_chan)));
}

/* ── Synchronous methods ───────────────────────────────────────────── */

template <class T> Result<Void, TrySendError<T>> Sender<T>::try_send(T value) {
  if (!m_chan || !m_chan->try_push(value)) {
    const auto kind = !m_chan || m_chan->closed() ? TrySendError<T>::Closed : TrySendError<T>::Full;
    return err(TrySendError<T>{kind, std::move(value)});
  }

  m_chan->m_rx_waker.wake(); // a parked receiver may now make progress
  return ok(Void{});
}

template <class T> void Sender<T>::close() {
  if (m_chan) m_chan->close();
}

template <class T> Result<T, TryRecvError> Receiver<T>::try_recv() {
  if (!m_chan) return err(TryRecvError::Closed);

  _::ReceiveGuard guard(m_chan->m_receiving);
  auto            v = m_chan->try_pop();
  if (v.is_some()) return ok(std::move(v).unwrap());
  return err(m_chan->drained() ? TryRecvError::Closed : TryRecvError::Empty);
}

/**
 * @brief Create a bounded MPSC channel.
 *
 * Pre-allocates `cap` slots. send() may block when the buffer is full.
 *
 * @param cap Maximum capacity.
 * @return A pair of Sender<T> (cloneable) and Receiver<T> (move-only).
 *
 * @code
 * auto [tx, rx] = mpsc::channel<int>(16);
 * co_await tx.send(42);
 * auto v = co_await rx.recv();
 * @endcode
 */
template <class T> std::pair<Sender<T>, Receiver<T>> channel(size_t cap) {
  auto queue = list::channel<T>(cap);
  auto chan  = Arc<_::Chan<T>>::make(std::move(queue.first), std::move(queue.second));
  return {Sender<T>(chan), Receiver<T>(std::move(chan))};
}

// ── Unbounded channel ────────────────────────────────────────────────

namespace _ {

/**
 * @brief Shared state of an unbounded channel.
 *
 * send() never blocks (no capacity limit), so there are no suspended
 * senders — only the receiver wake slot. wake_*_writer() are no-op
 * stubs so RecvPromiseNode works unchanged for both channel kinds.
 */
template <class T> struct UnboundedChan {
  typedef T ValueType;

  list::UnboundedTx<T> m_tx;
  list::UnboundedRx<T> m_rx;

  loom::_::Atomic<bool> m_receiving{false};
  AtomicPromiseWaker    m_rx_waker;

  xpp::loom::_::Atomic<size_t> m_sender_count{1};
  xpp::loom::_::Atomic<size_t> m_receiver_count{1};

  // Bit zero closes admission. Each accepted producer holds two units
  // until its node is fully linked, including while constructing T.
  xpp::loom::_::Atomic<size_t> m_writers{0};

  UnboundedChan(list::UnboundedTx<T> tx, list::UnboundedRx<T> rx)
      : m_tx(std::move(tx)), m_rx(std::move(rx)) {}

  bool try_push(T &value) {
    size_t writers = m_writers.load(std::memory_order_relaxed);
    do {
      if (writers & 1) return false;
    } while (!m_writers.compare_exchange_weak(writers, writers + 2, std::memory_order_acq_rel));

    struct Publish {
      UnboundedChan &chan;
      ~Publish() {
        chan.m_writers.fetch_sub(2, std::memory_order_acq_rel);
        chan.m_rx_waker.wake();
      }
    } publish{*this};
    m_tx.push(std::move(value));
    return true;
  }

  void close() {
    if (!(m_writers.fetch_or(1, std::memory_order_acq_rel) & 1)) m_rx_waker.wake();
  }

  bool drained() const {
    return m_writers.load(std::memory_order_acquire) == 1 && m_rx.empty();
  }

  Option<T> try_pop() {
    return m_rx.try_pop();
  }
};

} // namespace _

template <class T> class UnboundedReceiver;

/**
 * @brief Sender for the unbounded MPSC channel.
 *
 * Cloneable. send() never blocks — backed by a lock-free linked list
 * (list::UnboundedTx). Each send heap-allocates a Node; each recv
 * deletes it.
 *
 * RAII close when the last Sender drops.
 *
 * @tparam T Value type. Must be move-constructible.
 *
 * @see UnboundedReceiver, channel<T>()
 */
template <class T> class UnboundedSender {
public:
  UnboundedSender(UnboundedSender &&) noexcept = default;
  UnboundedSender &operator=(UnboundedSender &&o) noexcept {
    if (this != &o) {
      drop();
      m_chan = std::move(o.m_chan);
    }
    return *this;
  }
  UnboundedSender(const UnboundedSender &o) : m_chan(o.m_chan) {
    if (m_chan) m_chan->m_sender_count.fetch_add(1, std::memory_order_relaxed);
  }
  UnboundedSender &operator=(const UnboundedSender &o) {
    if (this != &o) {
      drop();
      m_chan = o.m_chan;
      if (m_chan) m_chan->m_sender_count.fetch_add(1, std::memory_order_relaxed);
    }
    return *this;
  }
  ~UnboundedSender() {
    drop();
  }

  /**
   * @brief Send without blocking. Drops the value if closed.
   *
   * @param value The value to send (moved into the channel).
   */
  void send(T value);

  /**
   * @brief Synchronous, non-blocking send.
   * @return false if closed.
   */
  bool try_send(T value);

  /** @brief Explicitly close the channel. Idempotent. */
  void close();

private:
  template <class U> friend class UnboundedReceiver;
  template <class U> friend std::pair<UnboundedSender<U>, UnboundedReceiver<U>> channel();

  Arc<_::UnboundedChan<T>> m_chan;
  explicit UnboundedSender(Arc<_::UnboundedChan<T>> c) : m_chan(std::move(c)) {}
  void drop() {
    if (!m_chan) return;
    if (m_chan->m_sender_count.fetch_sub(1, std::memory_order_acq_rel) == 1) close();
  }
};

/**
 * @brief Receiver for the unbounded MPSC channel. Move-only.
 *
 * One receive at a time. Polling a second recv() or calling try_recv()
 * during a pending receive throws std::logic_error.
 *
 * @tparam T Value type.
 *
 * @see UnboundedSender, channel<T>()
 */
template <class T> class UnboundedReceiver {
public:
  UnboundedReceiver(UnboundedReceiver &&) noexcept            = default;
  UnboundedReceiver &operator=(UnboundedReceiver &&) noexcept = default;

  /**
   * @brief Asynchronously receive the next value. Suspends if empty.
   */
  Promise<Option<T>> recv();

  /** @brief Synchronous, non-blocking receive. */
  Option<T> try_recv() {
    if (!m_chan) return xpp::none;
    _::ReceiveGuard guard(m_chan->m_receiving);
    return m_chan->try_pop();
  }

private:
  template <class U> friend std::pair<UnboundedSender<U>, UnboundedReceiver<U>> channel();
  _::ReadEnd<_::UnboundedChan<T>>                                               m_chan;
  explicit UnboundedReceiver(Arc<_::UnboundedChan<T>> c) : m_chan(std::move(c)) {}
};

/* ── UnboundedReceiver::recv() body ────────────────────────────────── */

template <class T> Promise<Option<T>> UnboundedReceiver<T>::recv() {
  if (!m_chan) return xpp::resolve(Option<T>(none));
  return Promise<Option<T>>(xpp::_::OwnPromiseNode<Option<T>>(
    xpp::_::promise::allocate<_::RecvPromiseNode<_::UnboundedChan<T>>>(nullptr, m_chan)));
}

/* ── UnboundedSender synchronous methods ──────────────────────────── */

template <class T> void UnboundedSender<T>::send(T value) {
  try_send(std::move(value));
}

template <class T> bool UnboundedSender<T>::try_send(T value) {
  return m_chan && m_chan->try_push(value);
}

template <class T> void UnboundedSender<T>::close() {
  if (m_chan) m_chan->close();
}

/**
 * @brief Create an unbounded MPSC channel.
 *
 * Backed by a lock-free linked list. send() never blocks on full.
 * No capacity limit — limited only by available memory.
 *
 * @return A pair of UnboundedSender<T> (cloneable) and
 *         UnboundedReceiver<T> (move-only).
 */
template <class T> std::pair<UnboundedSender<T>, UnboundedReceiver<T>> channel() {
  auto queue = list::unbounded_channel<T>();
  auto chan  = Arc<_::UnboundedChan<T>>::make(std::move(queue.first), std::move(queue.second));
  return {UnboundedSender<T>(chan), UnboundedReceiver<T>(std::move(chan))};
}

} // namespace mpsc
} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_MPSC_H
