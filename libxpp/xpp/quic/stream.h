/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_QUIC_STREAM_H
#define XPP_QUIC_STREAM_H

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/io/utils.h>
#include <xpp/own.h>

#include <x/quic/quic.h>

namespace xpp {
namespace quic {

using Error                     = xQuicError;
template <class T> using Result = xpp::Result<T, Error>;

class Connection;

namespace _ {

inline Error error(xErrno status) {
  Error detail  = {};
  detail.status = status;
  detail.kind   = xQuicError_Local;
  return detail;
}

// An operation owns its direction from the first pending poll through
// completion or cancellation. A wake grants another poll, never the bytes.
struct WaitSlot {
  void check(const void *request) const {
    if (waiter && waiter != request) throw std::logic_error("another QUIC operation is pending");
  }

  void listen(const void *request, const PromiseContext &cx) {
    waker  = cx.waker();
    waiter = request;
  }

  void detach(const void *request) noexcept {
    if (waiter != request) return;
    waiter = nullptr;
    waker  = none;
  }

  void wake() noexcept {
    if (!waker) return;
    try {
      waker.take().unwrap().wake();
    } catch (...) {
      xpp::_::LoopDispatch::callback_failed();
    }
  }

  const void          *waiter = nullptr;
  Option<PromiseWaker> waker;
};

template <class T, class Owner> struct Incoming;

struct StreamState {
  explicit StreamState(xQuicStream stream) : handle(stream) {
    xQuicStreamSetNotify(
      handle,
      [](void *arg, unsigned events) {
        auto &state = *static_cast<StreamState *>(arg);
        if (events & (xQuicEvent_Readable | xQuicEvent_Closed)) state.reader.wake();
        if (events & (xQuicEvent_Writable | xQuicEvent_Closed)) state.writer.wake();
      },
      this);
  }

  ~StreamState() {
    xQuicStreamDestroy(handle);
  }

  xEventLoop  loop = xEventLoopCurrent();
  xQuicStream handle;
  WaitSlot    reader;
  WaitSlot    writer;
};

struct Transfer final : xpp::_::PromiseNode<io::Result<size_t>> {
  Transfer(const Arc<StreamState> &state, void *dst, size_t len)
      : state(state), slot(state->reader), dst(dst), len(len) {}
  Transfer(const Arc<StreamState> &state, const void *src, size_t len)
      : state(state), slot(state->writer), src(src), len(len) {}
  Transfer(const Arc<StreamState> &state, Bytes bytes)
      : Transfer(state, bytes.data(), bytes.size()) {
    storage.reset(new Bytes(std::move(bytes)));
  }

  ~Transfer() {
    slot.detach(this);
  }

  Option<io::Result<size_t>> poll(const PromiseContext &cx) override {
    slot.check(this);
    size_t count  = 0;
    auto   stream = state->handle;
    bool   read   = &slot == &state->reader;
    xErrno status;
    if (read) {
      status = xQuicStreamRead(stream, dst, len, &count);
    } else if (storage && len <= xQuicStreamWriteCapacity(stream)) {
      status = xQuicStreamWriteRef(stream, src, len, release, storage.get(), &count);
      if (count) storage.release();
    } else {
      // A short write should not keep the entire unused suffix alive.
      status = xQuicStreamWrite(stream, src, len, &count);
    }
    if (status == xErrno_InvalidContext && !cx.require_loop(state->loop)) return none;
    if (status == xErrno_Again) {
      slot.listen(this, cx);
      return none;
    }
    slot.detach(this);
    storage.reset();
    if (status == xErrno_Cancelled) throw TaskCancelled();
    if (!status) return io::Result<size_t>(ok, count);
    if (status == xErrno_InvalidState)
      return io::Result<size_t>(
        err, io::Error(read ? io::ErrorKind::ConnectionReset : io::ErrorKind::BrokenPipe));
    return io::Result<size_t>(err, io::Error::from_xerrno(status));
  }

  static void release(void *arg) noexcept {
    Own<Bytes> storage(static_cast<Bytes *>(arg));
  }

  Arc<StreamState> state;
  WaitSlot        &slot;
  void            *dst = nullptr;
  const void      *src = nullptr;
  size_t           len;
  Own<Bytes>       storage;
};

class StreamHandle {
public:
  StreamHandle(StreamHandle &&) noexcept            = default;
  StreamHandle &operator=(StreamHandle &&) noexcept = default;
  StreamHandle(const StreamHandle &)                = delete;
  StreamHandle &operator=(const StreamHandle &)     = delete;

  int64_t id() const noexcept {
    return xQuicStreamId(raw());
  }

protected:
  explicit StreamHandle(xQuicStream stream) try : m_state(Arc<StreamState>::make(stream)) {
  } catch (...) {
    xQuicStreamDestroy(stream);
    throw;
  }

  /// Borrow dst until the promise completes or is dropped. A nonempty
  /// read returning zero bytes denotes the peer's FIN.
  Promise<io::Result<size_t>> read(void *dst, size_t len) const {
    return transfer(dst, len);
  }

  /// Borrow src only while pending. The accepted prefix is copied.
  Promise<io::Result<size_t>> write(const void *src, size_t len) const {
    return transfer(src, len);
  }

  /// Keep immutable bytes available for retransmission through the last ACK.
  Promise<io::Result<size_t>> write(Bytes bytes) const {
    return transfer(std::move(bytes));
  }

  size_t buffered() const noexcept {
    return xQuicStreamBuffered(raw());
  }
  uint64_t acked() const noexcept {
    return xQuicStreamAcked(raw());
  }
  Error read_error() const noexcept {
    return xQuicStreamReadError(raw());
  }
  Error write_error() const noexcept {
    return xQuicStreamWriteError(raw());
  }

  Result<void> finish() const {
    return outcome(xQuicStreamFinish(raw()), false);
  }
  Result<void> reset(uint64_t code) const {
    return outcome(xQuicStreamReset(raw(), code), false);
  }
  Result<void> stop(uint64_t code) const {
    return outcome(xQuicStreamStop(raw(), code), true);
  }

private:
  xQuicStream raw() const noexcept {
    return m_state ? m_state->handle : nullptr;
  }

  Result<void> outcome(xErrno status, bool read) const {
    if (!status) return ok;
    if (status == xErrno_Cancelled) throw TaskCancelled();
    auto detail = read ? read_error() : write_error();
    return err(detail.status == status ? detail : error(status));
  }

  template <class... Args> Promise<io::Result<size_t>> transfer(Args &&...args) const {
    if (!m_state)
      return xpp::resolve(io::Result<size_t>(err, io::Error(io::ErrorKind::BadDescriptor)));
    return io::_::operation<io::Result<size_t>, Transfer>(m_state, std::forward<Args>(args)...);
  }

  Arc<StreamState> m_state;
};

} // namespace _

class SendStream final : public _::StreamHandle {
public:
  using StreamHandle::acked;
  using StreamHandle::buffered;
  using StreamHandle::finish;
  using StreamHandle::reset;
  using StreamHandle::write;
  using StreamHandle::write_error;

private:
  friend class Connection;
  explicit SendStream(xQuicStream stream) : StreamHandle(stream) {}
};

class RecvStream final : public _::StreamHandle {
public:
  using StreamHandle::read;
  using StreamHandle::read_error;
  using StreamHandle::stop;

private:
  template <class T, class Owner> friend struct _::Incoming;
  explicit RecvStream(xQuicStream stream) : StreamHandle(stream) {}
};

class BiStream final : public _::StreamHandle {
public:
  using StreamHandle::acked;
  using StreamHandle::buffered;
  using StreamHandle::finish;
  using StreamHandle::read;
  using StreamHandle::read_error;
  using StreamHandle::reset;
  using StreamHandle::stop;
  using StreamHandle::write;
  using StreamHandle::write_error;

private:
  friend class Connection;
  template <class T, class Owner> friend struct _::Incoming;
  explicit BiStream(xQuicStream stream) : StreamHandle(stream) {}
};

} // namespace quic
} // namespace xpp

#endif // XPP_QUIC_STREAM_H
