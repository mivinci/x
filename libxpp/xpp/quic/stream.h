/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_QUIC_STREAM_H
#define XPP_QUIC_STREAM_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/compiler.h>
#ifdef X_HAS_WEBTRANSPORT
#include <xpp/http/callback.h>
#endif
#include <xpp/io/utils.h>
#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/promise/context.h>
#include <xpp/promise/error.h>
#include <xpp/quic/owner.h>
#include <xpp/vec.h>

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

struct StreamInput;
template <class T, class Owner, class Input = StreamInput> struct Incoming;
template <class T, class Owner> struct Open;

// ngtcp2 rejects application error codes beyond a 62-bit varint.
constexpr uint64_t kMaxCode = (UINT64_C(1) << 62) - 1;

struct Transfer;

struct StreamState final : Resident<StreamState, xQuicStream> {
  enum Side {
    Read,
    Write
  };
  enum Command : unsigned {
    Finish = 1,
    Reset  = 2,
    Stop   = 4
  };

  // Largest copy made for one remote transfer. Received bytes stay charged
  // to the receive window until a task takes them, and outlive a cancelled
  // read. Outgoing copies count against the connection's staging limit.
  static constexpr size_t kChunk = 16 * 1024;

  explicit StreamState(const Arc<Staging> &staging) : staging(staging) {}

  static void observe(xQuicStream stream, xQuicNotifyFunc fn, void *arg) {
    xQuicStreamSetNotify(stream, fn, arg);
  }
  static void destroy(xQuicStream stream) {
    xQuicStreamDestroy(stream);
  }

  void opened() {
    id   = xQuicStreamId(handle);
    room = xQuicStreamWriteCapacity(handle);
  }
  bool finished() const {
    return true;
  }
  void abandon() {}

  // Everything below needs the gate.

  void snapshot(unsigned events = ~0u) {
    if ((events & (xQuicEvent_Readable | xQuicEvent_Closed)) && !errors[Read].status)
      errors[Read] = xQuicStreamReadError(handle);
    if ((events & (xQuicEvent_Writable | xQuicEvent_Closed)) && !errors[Write].status)
      errors[Write] = xQuicStreamWriteError(handle);
    if (events & xQuicEvent_Closed) last_acked = xQuicStreamAcked(handle);
  }

  void commands(Lock &) {
    flush();
  }

  // Apply what other threads did before the owner's next operation.
  void flush() {
    if (!credit && !posted) return;
    Binding binding(loop);
    if (credit) xQuicStreamAdvance(handle, 0, credit);
    if (posted & Stop) xQuicStreamStop(handle, codes[Read]);
    if (posted & Reset) xQuicStreamReset(handle, codes[Write]);
    if (posted & Finish) xQuicStreamFinish(handle);
    credit = 0;
    posted = 0;
  }

  void serve(Lock &lock, unsigned events) {
    if (!dead()) flush();
    snapshot(events);
    auto reading = advance(reader, events, xQuicEvent_Readable);
    auto writing = advance(writer, events, xQuicEvent_Writable);
    lock.unlock();
    notify(std::move(reading));
    notify(std::move(writing));
  }

  Option<PromiseWaker> advance(WaitSlot &slot, unsigned events, unsigned mask);

  bool has_bytes() const {
    return taken < bytes.len();
  }
  bool read_stopped() const {
    return ended[Read];
  }

  // Copy out of the receive queue without returning any credit yet.
  xErrno fill(size_t want) {
    if (want > kChunk) want = kChunk;
    for (;;) {
      const uint8_t *data;
      size_t         len;
      auto           status = xQuicStreamPeek(handle, &data, &len);
      if (status || !len) return has_bytes() ? xErrno_Ok : status;
      size_t used = bytes.len();
      if (len > want - used) len = want - used;
      if (bytes.try_reserve(len).is_err()) return used ? xErrno_Ok : xErrno_NoMemory;
      bytes.resize(used + len, 0);
      std::memcpy(bytes.data() + used, data, len);
      status = xQuicStreamAdvance(handle, len, 0);
      XPP_ASSERT(!status, "QUIC receive queue changed during a read");
      if (used + len == want) return xErrno_Ok;
    }
  }

  size_t take(void *dst, size_t len) {
    size_t left = bytes.len() - taken;
    if (len > left) len = left;
    std::memcpy(dst, bytes.data() + taken, len);
    taken += len;
    if (taken == bytes.len()) drop_bytes();
    credit += len;
    if (here())
      flush();
    else
      post();
    return len;
  }

  void drop_bytes() {
    bytes.clear();
    taken = 0;
  }

  xErrno command(Command what, uint64_t code) {
#ifdef X_HAS_WEBTRANSPORT
    if (what != Finish && map_code && !map_code(Code::Encode, code)) return xErrno_InvalidArg;
#endif
    Lock lock(gate);
    if (!handle) return xErrno_Cancelled;
    const Side side = what == Stop ? Read : Write;
    if (owner->is_owner()) {
      flush();
      auto status = what == Finish  ? xQuicStreamFinish(handle)
                    : what == Reset ? xQuicStreamReset(handle, code)
                                    : xQuicStreamStop(handle, code);
      if (!status) end(side);
      return status;
    }
    if (dead()) return xErrno_Cancelled;
    if (what != Finish && code > kMaxCode) return xErrno_InvalidArg;
    if (errors[side].status) return errors[side].status;
    if (ended[side]) return xErrno_InvalidState;
    // Answer from the latest snapshot. A connection that fails before the
    // loop gets here reports it through the error and later operations.
    if (what != Finish) {
      errors[side].status = xErrno_InvalidState;
      errors[side].kind   = what == Stop ? xQuicError_Stopped : xQuicError_Reset;
      errors[side].code   = code;
      codes[side]         = code;
    }
    end(side);
    posted |= what;
    post();
    return xErrno_Ok;
  }

  void end(Side side) {
    ended[side] = true;
    if (side == Read) drop_bytes();
  }

  Error error_of(Side side) {
    Lock lock(gate);
    if (handle && owner->is_owner()) {
      flush();
      return side == Read ? xQuicStreamReadError(handle) : xQuicStreamWriteError(handle);
    }
    if (!errors[side].status && dead()) return error(xErrno_Cancelled);
    return errors[side];
  }

  size_t buffered() {
    Lock lock(gate);
    return handle ? xQuicStreamBuffered(handle) : 0;
  }

  uint64_t acked() {
    Lock lock(gate);
    return handle ? xQuicStreamAcked(handle) : last_acked;
  }

  const Arc<Staging> staging;
#ifdef X_HAS_WEBTRANSPORT
  // Only delivered WebTransport streams hold this inline lease. Snapshots
  // and queued commands always use the wire code, including on other loops.
  enum class Code {
    Encode,
    Decode
  };
  http::Callback<bool(Code, uint64_t &)> map_code;
#endif

  int64_t  id   = -1;
  size_t   room = 0; // Free send space when the loop last looked.
  WaitSlot reader;
  WaitSlot writer;

  // Opened for a request that was cancelled before it took the stream.
  Option<Ref<StreamState>> spare;

private:
  Vec<uint8_t> bytes;
  size_t       taken      = 0;
  size_t       credit     = 0;
  uint64_t     last_acked = 0;
  unsigned     posted     = 0;
  uint64_t     codes[2]   = {};
  bool         ended[2]   = {};
  Error        errors[2]  = {};
};

// A remote read is served from bytes the loop copied into the state. A remote
// write hands over its Bytes, or a copy of the prefix that is likely to fit.
// With no space left the copy is dropped, and made again once there is some.
// A write the loop has accepted stays accepted, as with any stream. Keep an
// Operation if the count has to survive a timeout.
struct Transfer final : xpp::_::PromiseNode<io::Result<size_t>> {
  Transfer(const Ref<StreamState> &stream, void *dst, size_t len)
      : stream(stream), slot(stream->state->reader), dst(dst), len(len) {}
  Transfer(const Ref<StreamState> &stream, const void *src, size_t len)
      : stream(stream), slot(stream->state->writer), src(src), len(len) {}
  Transfer(const Ref<StreamState> &stream, Bytes bytes)
      : Transfer(stream, bytes.data(), bytes.size()) {
    storage.reset(xpp::_::new_object<Bytes>(std::move(bytes)));
    owned = true;
  }

  ~Transfer() {
    if (!registered && !staged) return;
    Option<PromiseWaker> dropped;
    Lock                 lock(stream->state->gate);
    dropped = slot.detach(this);
    unstage();
  }

  Option<io::Result<size_t>> poll(const PromiseContext &cx) override {
    auto &state = *stream->state;
    if (!state.reach(cx)) return none;
    // Detach under the same lock that observed completion. A waker may
    // reenter the stream and must be released after settle drops the gate.
    Option<PromiseWaker> dropped;
    auto attempt = [&](bool here) {
      slot.check(this);
      if (!done && state.dead()) finish(xErrno_Cancelled);
      if (!done && fills_buffer() && state.has_bytes()) finish(xErrno_Ok);
      if (!done && here) {
        state.flush();
        unstage();
        transfer();
      } else if (!done && !slot.remote && !storage) {
        stage();
      }
      if (!done) {
        slot.active = this;
        registered  = true;
        return false;
      }
      if (is_read() && !status && !count) {
        // Stopping discards the bytes a finished request was going to take.
        if (state.read_stopped())
          status = xErrno_InvalidState;
        else if (fills_buffer() && state.has_bytes())
          count = state.take(dst, len);
      }
      if (registered) {
        dropped    = slot.detach(this);
        registered = false;
      }
      return true;
    };
    if (!settle(state, cx, attempt, [&](PromiseWaker waker, bool remote) {
          return state.park(slot, this, std::move(waker), remote);
        }))
      return none;
    storage.reset();
    if (status == xErrno_Cancelled) return cx.cancel();
    if (!status) return io::Result<size_t>(ok, count);
    if (status == xErrno_InvalidState)
      return io::Result<size_t>(
        err, io::Error(is_read() ? io::ErrorKind::ConnectionReset : io::ErrorKind::BrokenPipe));
    return io::Result<size_t>(err, io::Error::from_xerrno(status));
  }

  bool is_read() const {
    return &slot == &stream->state->reader;
  }

  bool fills_buffer() const {
    return is_read() && dst && len;
  }

  void finish(xErrno result) {
    status = result;
    done   = true;
  }

  // Everything below needs the gate. Copy from the borrowed buffer in a
  // poll by another thread. Without space the loop is asked to find some.
  void stage() {
    if (is_read() || !len) return;
    if (!src) return finish(xErrno_InvalidArg);
    auto &state = *stream->state;
    staged      = state.staging->reserve(std::min(std::min(len, state.room), +StreamState::kChunk));
    if (!staged) return;
    Vec<uint8_t> copy;
    if (copy.try_reserve(staged).is_err()) {
      unstage();
      return finish(xErrno_NoMemory);
    }
    copy.resize(staged, 0);
    std::memcpy(copy.data(), src, staged);
    storage.reset(xpp::_::new_object<Bytes>(Bytes::from(std::move(copy))));
  }

  void unstage() {
    if (!owned) storage.reset();
    if (staged) stream->state->staging->release(staged);
    staged = 0;
  }

  // Call libx on the loop, in a poll or on behalf of another thread.
  void transfer() {
    auto   handle = stream->state->handle;
    xErrno result;
    if (is_read()) {
      result = xQuicStreamRead(handle, dst, len, &count);
    } else {
      auto *data = storage ? storage->data() : src;
      auto  size = storage ? storage->size() : len;
      if (storage && size <= xQuicStreamWriteCapacity(handle)) {
        result = xQuicStreamWriteRef(handle, data, size, release, storage.get(), &count);
        if (count) storage.release();
      } else {
        // A short write should not keep the entire unused suffix alive.
        result = xQuicStreamWrite(handle, data, size, &count);
      }
    }
    if (result != xErrno_Again) finish(result);
  }

  // Serve a request from another thread. Return whether to wake it.
  bool transfer_remote() {
    auto &state = *stream->state;
    if (fills_buffer()) {
      auto result = state.fill(len);
      if (result != xErrno_Again) finish(result);
    } else if (is_read() || storage || !len) {
      transfer();
      unstage();
    } else if (!state.room) {
      // Fails, or registers for the next writable event. It cannot succeed
      // without any space, and the byte is not part of the stream.
      const uint8_t probe  = 0;
      auto          result = xQuicStreamWrite(state.handle, &probe, 1, &count);
      if (result != xErrno_Again) finish(result);
    } else {
      // Let the operation copy again and submit a new request.
      slot.remote = false;
      return true;
    }
    return done;
  }

  static void release(void *arg) noexcept {
    Own<Bytes> storage(static_cast<Bytes *>(arg));
  }

  Ref<StreamState> stream;
  WaitSlot        &slot;
  void            *dst = nullptr;
  const void      *src = nullptr;
  size_t           len;
  Own<Bytes>       storage;        // The caller's Bytes or a staged copy.
  bool             owned  = false; // The former.
  size_t           staged = 0;     // Charge for the latter.
  bool             registered = false; // Only the polling task attaches and detaches the slot.
  bool             done   = false;
  xErrno           status = xErrno_Ok;
  size_t           count  = 0;
};

inline Option<PromiseWaker> StreamState::advance(WaitSlot &slot, unsigned events, unsigned mask) {
  if (!slot.active) return none;
  if (!slot.remote || dead()) {
    if (!(events & (mask | xQuicEvent_Closed))) return none;
    return slot.waker.take();
  }
  auto &request = *static_cast<Transfer *>(slot.active);
  if (!request.done) {
    room      = xQuicStreamWriteCapacity(handle);
    bool wake = request.transfer_remote();
    room      = xQuicStreamWriteCapacity(handle);
    if (!wake) return none;
    // A failed operation must find the reason already in place.
    if (request.status) snapshot();
  }
  return slot.waker.take();
}

class StreamHandle {
public:
  StreamHandle(StreamHandle &&) noexcept            = default;
  StreamHandle &operator=(StreamHandle &&) noexcept = default;
  StreamHandle(const StreamHandle &)                = delete;
  StreamHandle &operator=(const StreamHandle &)     = delete;

  int64_t id() const noexcept {
    return m_stream ? m_stream->state->id : -1;
  }

protected:
  explicit StreamHandle(Ref<StreamState> stream) : m_stream(std::move(stream)) {}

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
    return m_stream ? m_stream->state->buffered() : 0;
  }
  uint64_t acked() const noexcept {
    return m_stream ? m_stream->state->acked() : 0;
  }
  Error read_error() const noexcept {
    return error_of(StreamState::Read);
  }
  Error write_error() const noexcept {
    return error_of(StreamState::Write);
  }

  Result<void> finish() const {
    return command(StreamState::Finish);
  }
  Result<void> reset(uint64_t code) const {
    return command(StreamState::Reset, code);
  }
  Result<void> stop(uint64_t code) const {
    return command(StreamState::Stop, code);
  }

private:
  Error error_of(StreamState::Side side) const {
    if (!m_stream) return error(xErrno_InvalidArg);
    auto &state  = *m_stream->state;
    auto  detail = state.error_of(side);
#ifdef X_HAS_WEBTRANSPORT
    if (state.map_code && (detail.kind == xQuicError_Reset || detail.kind == xQuicError_Stopped) &&
        !state.map_code(StreamState::Code::Decode, detail.code))
      detail.kind = xQuicError_Protocol;
#endif
    return detail;
  }

  Result<void> command(StreamState::Command what, uint64_t code = 0) const {
    auto status = m_stream ? m_stream->state->command(what, code) : xErrno_InvalidArg;
    if (!status) return ok;
#if XPP_HAS_EXCEPTIONS
    if (status == xErrno_Cancelled) throw TaskCancelled();
#endif
    auto detail = error_of(what == StreamState::Stop ? StreamState::Read : StreamState::Write);
    return err(detail.status == status ? detail : error(status));
  }

  template <class... Args> Promise<io::Result<size_t>> transfer(Args &&...args) const {
    if (!m_stream)
      return xpp::resolve(io::Result<size_t>(err, io::Error(io::ErrorKind::BadDescriptor)));
    return io::_::operation<io::Result<size_t>, Transfer>(m_stream, std::forward<Args>(args)...);
  }

  Ref<StreamState> m_stream;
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
  template <class T, class Owner> friend struct _::Open;
  explicit SendStream(_::Ref<_::StreamState> stream) : StreamHandle(std::move(stream)) {}
};

class RecvStream final : public _::StreamHandle {
public:
  using StreamHandle::read;
  using StreamHandle::read_error;
  using StreamHandle::stop;

private:
  template <class T, class Owner, class Input> friend struct _::Incoming;
  explicit RecvStream(_::Ref<_::StreamState> stream) : StreamHandle(std::move(stream)) {}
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
  template <class T, class Owner> friend struct _::Open;
  template <class T, class Owner, class Input> friend struct _::Incoming;
  explicit BiStream(_::Ref<_::StreamState> stream) : StreamHandle(std::move(stream)) {}
};

} // namespace quic
} // namespace xpp

#endif // XPP_QUIC_STREAM_H
