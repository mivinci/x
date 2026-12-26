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
 * Bounded send() and reserve() share one intrusive FIFO. The ring's
 * capacity word gates new arrivals while the FIFO is nonempty. A pop
 * or a dropped permit hands capacity to the oldest waiter before waking
 * it. A permit takes a ring position only when it sends.
 */

#ifndef XPP_SYNC_MPSC_H
#define XPP_SYNC_MPSC_H

#include <cstddef>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/pair.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/sync/list.h>
#include <xpp/sys/internal.h>

#include <x/base/list.h>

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

/// Only try_reserve() reports Full. An asynchronous reserve() waits for space.
enum class ReserveError {
  Full,
  Closed,
};

// ── Bounded channel ──────────────────────────────────────────────────

template <class T> class Sender;

namespace _ {

template <class T> struct Chan;
template <class T> class ReservePromiseNode;

// The promise owns the node. Only the queue mutex protects its links,
// waker and grant, including the interval between a wake and the next poll.
template <class T> struct Writer : xList {
  explicit Writer(Arc<Chan<T>> channel) : chan(std::move(channel)) {}
  Writer(const Writer &)            = delete;
  Writer &operator=(const Writer &) = delete;

  ~Writer() {
    if (waiting) chan->cancel(*this);
  }

  bool ready(const PromiseContext &cx) {
    waiting = !chan->poll_writer(*this, cx);
    return !waiting;
  }

  Arc<Chan<T>>         chan;
  Option<PromiseWaker> waker;
  bool                 granted = false;
  bool                 waiting = false; // Poll owner only, including after a wake.
};

// A move-only receiver can still produce several lazy promises. Exclude
// competing polls before they touch the single-consumer queue or its waker.
class ReceiveGuard {
public:
  ReceiveGuard() = default;
  explicit ReceiveGuard(sys::_::Atomic<bool> &active) {
    acquire(active);
  }
  ReceiveGuard(const ReceiveGuard &)            = delete;
  ReceiveGuard &operator=(const ReceiveGuard &) = delete;
  ~ReceiveGuard() {
    release();
  }

  void acquire(sys::_::Atomic<bool> &active) {
    if (m_active) return; // Resuming the pending receive.
    if (active.exchange(true, std::memory_order_acquire))
      XPP_THROW_AS(std::logic_error, "mpsc receiver already has an active receive");
    m_active = &active;
  }

  void release() {
    if (m_active) m_active->store(false, std::memory_order_release);
    m_active = nullptr;
  }

private:
  sys::_::Atomic<bool> *m_active = nullptr;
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

/// Shared state of a bounded channel.
template <class T> struct Chan {
  typedef T ValueType;

  list::Tx<T> m_tx;
  list::Rx<T> m_rx;

  sys::_::Atomic<bool> m_receiving{false};
  AtomicPromiseWaker   m_rx_waker;

  sys::_::Mutex m_tx_mtx;
  xList         m_writers;

  // The ring counts both writes and unused permits. Close retires the
  // latter in one step so they cannot delay the receiver's end of stream.
  static constexpr size_t Retired = list::_::Core<T>::Closed;
  sys::_::Atomic<size_t>  m_permits{0};

  sys::_::Atomic<size_t> m_sender_count{1};
  sys::_::Atomic<size_t> m_receiver_count{1};

  Chan(list::Tx<T> tx, list::Rx<T> rx) : m_tx(std::move(tx)), m_rx(std::move(rx)) {
    xListInit(&m_writers);
  }

  bool closed() const {
    return m_tx.closed();
  }

  bool drained() const {
    return closed() && m_rx.empty();
  }

  bool try_push(T &value) {
    if (!m_tx.try_claim()) return false;
    publish(value);
    return true;
  }

  void publish(T &value) {
    m_tx.publish(value, [this](bool rewound) {
      // A tombstone returns capacity later, when the reader skips it.
      if (rewound) grant_one();
      m_rx_waker.wake();
    });
    m_rx_waker.wake();
  }

  Option<T> try_pop() {
    return m_rx.try_pop([this] { grant_one(); });
  }

  bool try_reserve() {
    if (!m_tx.try_claim()) return false;
    if (!(m_permits.fetch_add(1) & Retired)) return true;
    // Close retired the other permits between our claim and registration.
    m_permits.fetch_sub(1);
    return_slot();
    return false;
  }

  // Remove the idle permit before checking close. If we win admission,
  // close leaves this slot counted until the receiver reads the write.
  bool send_reserved(T &value) {
    if (m_permits.fetch_sub(1) & Retired) return false;
    if (closed()) {
      return_slot();
      return false;
    }
    publish(value);
    return true;
  }

  void release_permit() {
    if (!(m_permits.fetch_sub(1) & Retired)) return_slot();
  }

  void return_slot() {
    m_tx.release();
    if (closed())
      m_rx_waker.wake();
    else
      grant_one();
  }

  void unlink_locked(Writer<T> &writer) {
    xListDel(&writer);
    if (xListEmpty(&m_writers)) m_tx.clear_queued();
  }

  // Called only after an unsuccessful fast path. Set Queued before the
  // final capacity check so a racing release either sees us or is visible
  // here. A spurious poll only refreshes the current waker.
  bool poll_writer(Writer<T> &writer, const PromiseContext &cx) {
    sys::_::Lock lock(m_tx_mtx);
    if (writer.granted) return true;
    if (closed()) {
      if (writer.waker) unlink_locked(writer);
      return true;
    }
    const auto &waker = cx.waker();
    if (xListEmpty(&m_writers)) {
      m_tx.set_queued();
      writer.granted = m_tx.try_claim(true);
      if (writer.granted || closed()) {
        if (writer.granted) m_permits.fetch_add(1);
        m_tx.clear_queued();
        return true;
      }
    }
    if (!writer.waker) xListAddTail(&m_writers, &writer);
    writer.waker = waker;
    return false;
  }

  void cancel(Writer<T> &writer) {
    sys::_::Lock lock(m_tx_mtx);
    if (writer.waker) unlink_locked(writer);
    if (writer.granted) {
      lock.unlock();
      release_permit();
    }
  }

  void grant_one() {
    if (!m_tx.queued()) return;
    sys::_::Lock lock(m_tx_mtx);
    if (xListEmpty(&m_writers) || !m_tx.try_claim(true)) return;
    m_permits.fetch_add(1);
    auto *writer = static_cast<Writer<T> *>(m_writers.next);
    unlink_locked(*writer);
    writer->granted = true;
    auto wake       = writer->waker.take();
    lock.unlock();
    wake.unwrap().wake();
  }

  void close() {
    if (!m_tx.close()) return;
    // A queued grant registers its permit before clearing Queued. Wait
    // for that critical section before retiring outstanding permits.
    if (m_tx.queued()) close_writers();
    if (m_tx.count()) {
      const size_t unused = m_permits.fetch_or(Retired);
      if (unused) m_tx.release(unused);
    }
    m_rx_waker.wake();
  }

  void close_writers() {
    sys::_::Lock lock(m_tx_mtx);
    while (!xListEmpty(&m_writers)) {
      auto *writer = static_cast<Writer<T> *>(m_writers.next);
      unlink_locked(*writer);
      auto wake = writer->waker.take();
      lock.unlock();
      wake.unwrap().wake();
      lock.lock();
    }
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
    if (!cx.has_budget()) return none;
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
    if (v) cx.consume_budget();
    return Option<ValueType>(std::move(v));
  }

private:
  ReadEnd<ChanT> m_chan;
  ReceiveGuard   m_guard;
  bool           m_registered = false;
};

template <class T> class SendPromiseNode final : public xpp::_::PromiseNode<void> {
public:
  SendPromiseNode(Arc<Chan<T>> chan, T &&value)
      : m_value(std::move(value)), m_writer(std::move(chan)) {}

  Option<Void> poll(const PromiseContext &cx) override {
    if (!cx.has_budget()) return none;
    if (m_writer.waiting || !m_writer.chan->try_push(m_value)) {
      if (!m_writer.ready(cx)) return none;
      if (m_writer.granted) m_writer.chan->send_reserved(m_value);
    }
    cx.consume_budget();
    return Void{};
  }

private:
  T         m_value;
  Writer<T> m_writer; // Cancel the registration before destroying the payload.
};

} // namespace _

/// Move-only ownership of one bounded channel slot. An unused slot returns
/// to the oldest waiting writer on destruction or move assignment.
template <class T> class SendPermit {
public:
  SendPermit(SendPermit &&) noexcept = default;
  SendPermit &operator=(SendPermit &&other) noexcept {
    if (this != &other) {
      SendPermit old(std::move(*this));
      m_chan = std::move(other.m_chan);
    }
    return *this;
  }
  ~SendPermit() {
    if (m_chan) m_chan->release_permit();
  }

  /// Consume this permit once. Closed, spent and moved-from permits
  /// return the unsent value with TrySendError<T>::Closed.
  Result<Void, TrySendError<T>> send(T &&value) {
    auto chan = std::move(m_chan);
    if (!chan || !chan->send_reserved(value))
      return err(TrySendError<T>{TrySendError<T>::Closed, std::move(value)});
    return ok(Void{});
  }

  Result<Void, TrySendError<T>> send(const T &value) {
    return send(T(value));
  }

private:
  friend class Sender<T>;
  friend class _::ReservePromiseNode<T>;
  explicit SendPermit(Arc<_::Chan<T>> chan) : m_chan(std::move(chan)) {}
  Arc<_::Chan<T>> m_chan;
};

namespace _ {

template <class T>
class ReservePromiseNode final : public xpp::_::PromiseNode<Result<SendPermit<T>, ReserveError>> {
  using Reservation = Result<SendPermit<T>, ReserveError>;

public:
  explicit ReservePromiseNode(Arc<Chan<T>> chan) : m_writer(std::move(chan)) {}

  Option<Reservation> poll(const PromiseContext &cx) override {
    if (!cx.has_budget()) return none;
    auto &chan = m_writer.chan;
    if (m_writer.waiting || !chan->try_reserve()) {
      if (!m_writer.ready(cx)) return none;
      if (!m_writer.granted) return Reservation(err, ReserveError::Closed);
      if (chan->closed()) {
        chan->release_permit();
        return Reservation(err, ReserveError::Closed);
      }
    }
    cx.consume_budget();
    return Reservation(ok, SendPermit<T>(std::move(chan)));
  }

private:
  Writer<T> m_writer;
};

} // namespace _

template <class T> class Receiver;

/**
 * @brief Sender for the bounded MPSC channel.
 *
 * Cloneable. Sends and reservations share the lock-free admission path
 * and the FIFO of writers waiting for capacity.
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

  /// Lazily acquire one slot, waiting in the same FIFO as send().
  Promise<Result<SendPermit<T>, ReserveError>> reserve();

  /// Acquire one slot immediately or report Full or Closed.
  Result<SendPermit<T>, ReserveError> try_reserve();

  /**
   * @brief Explicitly close the channel. Idempotent.
   *
   * Wakes blocked senders, reservations and receivers. The receiver can
   * drain admitted writes. Unused permits lose their capacity.
   */
  void close();

private:
  template <class U> friend class Receiver;
  template <class U> friend Pair<Sender<U>, Receiver<U>> channel(size_t cap);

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
  template <class U> friend Pair<Sender<U>, Receiver<U>>      channel(size_t cap);
  _::ReadEnd<_::Chan<T>>                                      m_chan;
  explicit Receiver(Arc<_::Chan<T>> c) : m_chan(std::move(c)) {}
};

/* ── send() / recv() — one implementation for C++11 and C++20 ────── */

template <class T> Promise<void> Sender<T>::send(T value) {
  if (!m_chan) return xpp::resolve();
  return Promise<void>(xpp::_::OwnPromiseNode<void>(
    xpp::_::promise::allocate<_::SendPromiseNode<T>>(nullptr, m_chan, std::move(value))));
}

template <class T> Promise<Result<SendPermit<T>, ReserveError>> Sender<T>::reserve() {
  using Reservation = Result<SendPermit<T>, ReserveError>;
  if (!m_chan) return xpp::resolve(Reservation(err, ReserveError::Closed));
  return Promise<Reservation>(xpp::_::OwnPromiseNode<Reservation>(
    xpp::_::promise::allocate<_::ReservePromiseNode<T>>(nullptr, m_chan)));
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

  return ok(Void{});
}

template <class T> Result<SendPermit<T>, ReserveError> Sender<T>::try_reserve() {
  if (!m_chan || !m_chan->try_reserve())
    return err(!m_chan || m_chan->closed() ? ReserveError::Closed : ReserveError::Full);
  return ok(SendPermit<T>(m_chan));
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
template <class T> Pair<Sender<T>, Receiver<T>> channel(size_t cap) {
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

  sys::_::Atomic<bool>  m_receiving{false};
  AtomicPromiseWaker    m_rx_waker;

  xpp::sys::_::Atomic<size_t> m_sender_count{1};
  xpp::sys::_::Atomic<size_t> m_receiver_count{1};

  // Bit zero closes admission. Each accepted producer holds two units
  // until its node is fully linked, including while constructing T.
  xpp::sys::_::Atomic<size_t> m_writers{0};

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
  template <class U> friend Pair<UnboundedSender<U>, UnboundedReceiver<U>> channel();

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
  template <class U> friend Pair<UnboundedSender<U>, UnboundedReceiver<U>>      channel();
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
template <class T> Pair<UnboundedSender<T>, UnboundedReceiver<T>> channel() {
  auto queue = list::unbounded_channel<T>();
  auto chan  = Arc<_::UnboundedChan<T>>::make(std::move(queue.first), std::move(queue.second));
  return {UnboundedSender<T>(chan), UnboundedReceiver<T>(std::move(chan))};
}

} // namespace mpsc
} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_MPSC_H
