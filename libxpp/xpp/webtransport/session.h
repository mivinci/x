/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_WEBTRANSPORT_SESSION_H
#define XPP_WEBTRANSPORT_SESSION_H

#ifdef X_HAS_WEBTRANSPORT

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise/waker.h>
#include <xpp/quic/connection.h>
#include <xpp/quic/owner.h>
#include <xpp/quic/session.h>
#include <xpp/quic/stream.h>
#include <xpp/result.h>
#include <xpp/stream/core.h>
#include <xpp/stream/source.h>
#include <xpp/string.h>
#include <xpp/vec.h>

#include <x/base/error.h>
#include <x/http/webtransport.h>
#include <x/quic/quic.h>

namespace xpp {
namespace webtransport {

using quic::BiStream;
using quic::Error;
using quic::RecvStream;
using quic::Result;
using quic::SendStream;

namespace _ {

using quic::_::Binding;
using quic::_::Lock;
using quic::_::Ref;

// Count the bytes before the literal's final terminator. Interior NULs
// belong to a close reason and must reach CString validation for URLs and
// origins instead of silently truncating either one.
template <size_t N> Option<Str> literal(const char (&text)[N]) {
  if (text[N - 1] != '\0') return none;
  return Str::from_utf8(text, N - 1).ok();
}

struct State;

struct DatagramInput {
  static constexpr unsigned kReadable = xQuicEvent_Datagram;
  using Queue                         = quic::_::IntakeQueue<Bytes, DatagramInput>;

  Queue &queue(State &state) const;
  xErrno read(State &state, Option<Bytes> &out) const;
};

struct State final : quic::_::StreamSession<State, xWebTransport> {
  // Match the default QUIC connection send buffer for staged remote writes.
  State() : StreamSession(1024 * 1024) {}

  static void observe(xWebTransport raw, xQuicNotifyFunc fn, void *arg) {
    xWebTransportSetNotify(raw, fn, arg);
  }
  static void destroy(xWebTransport raw) {
    xWebTransportDestroy(raw);
  }
  static Error detail(xWebTransport raw) {
    return xWebTransportError(raw);
  }

  // The session owns its CONNECT. There is no separate endpoint lease to
  // deliver a final notification after the loop cancels this resident.
  bool finished() const {
    return true;
  }
  void abandon() {
    StreamSession::abandon();
    // The handle is already detached. Outside waiters can still hold this
    // state after loop shutdown, but cannot take or submit another message.
    datagrams.ready = none;
    outgoing        = none;
    pending_close   = none;
  }
  xErrno current_status() const {
    return xWebTransportStatus(handle);
  }
  xErrno open_stream(xQuicDirection dir, xQuicStream *out) {
    return xWebTransportOpen(handle, dir, out);
  }
  void cancel_open(Lock &lock, xQuicDirection, Option<Ref<quic::_::StreamState>> &stream) {
    // The preface already exposed this stream to the peer. A later open
    // must not inherit its bytes or STOP_SENDING. The lease releases the
    // unread half on the owner loop. No code mapper is attached until claim.
    lock.unlock();
    stream.as_deref()->state->command(quic::_::StreamState::Reset, xWebTransportStreamCode(0));
  }
  xErrno next(xQuicDirection dir, xQuicStream *out) {
    return xWebTransportAcceptStream(handle, dir, out);
  }

  void snapshot() {
    if (status && status != xErrno_Again) return;
    auto current = current_status();
    if (current == xErrno_InvalidContext) return;
    status = current;
    if (status == xErrno_Again) return;
    if (!status) {
      if (!connected) limit = xWebTransportMaxDatagramSize(handle);
      connected = true;
      return;
    }
    limit            = 0;
    reason           = detail(handle);
    size_t      size = 0;
    const char *data = xWebTransportCloseReason(handle, &size);
    if (!size) return;
    XPP_IF_OK(text, String::from_utf8(data, size)) {
      close_text = std::move(*text);
    }
  }

  void commands(Lock &lock) {
    if (!outgoing && !pending_close) return;
    XPP_IF_SOME(bytes, outgoing) {
      auto rc = xWebTransportSendDatagram(handle, bytes->data(), bytes->size());
      if (rc == xErrno_Again && !pending_close) return;
    }
    auto message = outgoing.take();
    auto closing = pending_close.take();
    auto code    = close_code;
    auto raw     = handle;
    lock.unlock();
    message = none;
    // Finishing CONNECT can synchronously end the HTTP request.
    XPP_IF_SOME(text, std::move(closing)) {
      close_native(raw, code, text->as_str());
    }
    lock.lock();
  }

  void serve(Lock &lock, unsigned events) {
    if (!dead()) commands(lock);
    if (!handle) return;
    snapshot();
    // A response and CLOSE can arrive in the same packet. Preserve the
    // successful handshake even when the first wake already sees EOF.
    if (!dead() && (events & xQuicEvent_Connected)) connected = true;
    if (!dead() && !status && (events & xQuicEvent_Writable))
      limit = xWebTransportMaxDatagramSize(handle);
    Option<PromiseWaker> message;
    if (!events || (events & (xQuicEvent_Datagram | xQuicEvent_Closed)))
      message = datagrams.advance(*this, DatagramInput{}, events);
    if (events != xQuicEvent_Datagram) serve_streams(lock, events);
    lock.unlock();
    quic::_::notify(std::move(message));
  }

  void detach(void *waiter) {
    Option<PromiseWaker> dropped;
    Lock                 lock(gate);
    dropped = connecting.detach(waiter);
  }

  size_t max_datagram_size() {
    Lock lock(gate);
    if (dead() || close_requested || status) return 0;
    if (here()) limit = xWebTransportMaxDatagramSize(handle);
    return limit;
  }

  String close_reason() {
    Lock lock(gate);
    if (handle && owner->is_owner()) {
      Binding binding(loop);
      snapshot();
    }
    return close_text;
  }

  xErrno send(Bytes bytes) {
    Lock lock(gate);
    if (dead()) return xErrno_Cancelled;
    if (close_requested) return xErrno_InvalidState;
    if (status) return status;
    if (owner->is_owner() && !outgoing) {
      Binding binding(loop);
      return xWebTransportSendDatagram(handle, bytes.data(), bytes.size());
    }
    if (bytes.size() > limit) return xErrno_InvalidArg;
    if (outgoing) return xErrno_Again;
    outgoing = std::move(bytes);
    post();
    return xErrno_Ok;
  }

  xErrno close(uint32_t code, Str text) {
    Lock lock(gate);
    if (dead()) return xErrno_Cancelled;
    if (close_requested || (status && status != xErrno_Again)) return xErrno_Ok;
    if (text.len() > 1024) return xErrno_InvalidArg;
    if (owner->is_owner()) {
      close_requested = true;
      auto raw        = handle;
      lock.unlock();
      Binding binding(loop);
      auto    rc = close_native(raw, code, text);
      lock.lock();
      // Publish the reason before the caller can hand the session to a
      // different thread. The HTTP close may already have run teardown.
      if (handle) snapshot();
      return rc;
    }
    pending_close   = text.to_string();
    close_code      = code;
    close_requested = true;
    post();
    return xErrno_Ok;
  }

  bool                 connected = false;
  DatagramInput::Queue datagrams;

private:
  static xErrno close_native(xWebTransport raw, uint32_t code, Str text) {
    auto bytes = reinterpret_cast<const char *>(text.as_bytes().data());
    return xWebTransportClose(raw, code, bytes, text.len());
  }

  size_t         limit = 0;
  Option<Bytes>  outgoing;
  Option<String> pending_close;
  String         close_text;
  uint32_t       close_code      = 0;
  bool           close_requested = false;
};

inline DatagramInput::Queue &DatagramInput::queue(State &state) const {
  return state.datagrams;
}

inline xErrno DatagramInput::read(State &state, Option<Bytes> &out) const {
  // Probe before allocating. A zero-length message succeeds on the probe
  // itself. A short buffer leaves the entire message queued for the retry.
  size_t size = 0;
  auto   rc   = xWebTransportRecvDatagram(state.handle, nullptr, 0, &size);
  if (rc == xErrno_Ok) {
    out = Bytes();
    return rc;
  }
  if (rc != xErrno_InvalidArg || !size) return rc;
  Vec<uint8_t> bytes;
  if (bytes.try_reserve(size).is_err()) return xErrno_NoMemory;
  bytes.resize(size, 0);
  rc = xWebTransportRecvDatagram(state.handle, bytes.data(), bytes.len(), &size);
  if (!rc) out = Bytes::from(std::move(bytes));
  return rc;
}

// Only delivered streams keep their session alive. The receive and spare
// queues belong to the session and must never hold a reference back to it.
inline void claim(const Ref<State> &session, Ref<quic::_::StreamState> &stream) {
  using Code              = quic::_::StreamState::Code;
  stream->state->map_code = [session](Code direction, uint64_t &code) {
    if (direction == Code::Encode) {
      if (code > UINT32_MAX) return false;
      code = xWebTransportStreamCode(static_cast<uint32_t>(code));
    } else {
      uint32_t application;
      if (!xWebTransportApplicationCode(code, &application)) return false;
      code = application;
    }
    return true;
  };
}

struct Connect;
template <class F> struct Upgrade;

} // namespace _

/// An owned CONNECT session. Its streams and operations retain the transport
/// and can move between workers. The creating loop owns every native handle.
/// The last release cancels a handshake or closes the session on that loop.
class Session final : public quic::_::SessionHandle<_::State> {
public:
  Session(Session &&) noexcept            = default;
  Session &operator=(Session &&) noexcept = default;
  Session(const Session &)                = delete;
  Session &operator=(const Session &)     = delete;

  /// Queue one whole message. Off-loop, a single staging slot hands it to
  /// the owner. A full queue returns Again. Delivery is unreliable.
  Result<void> try_send_datagram(Bytes bytes) const {
    if (!m_session) return err(quic::_::error(xErrno_InvalidState));
    auto rc = m_session->state->send(std::move(bytes));
    if (rc) return err(m_session->state->error_of(rc));
    return ok;
  }

  /// Dropping a pending next() leaves its message for the next reader.
  /// A clean close ends the sequence. Other failures yield one final error.
  Stream<Result<Bytes>> datagrams() const {
    if (!m_session) XPP_THROW_AS(std::logic_error, "WebTransport session was moved");
    using Source = quic::_::Incoming<Bytes, _::State, _::DatagramInput>;
    return xpp::_::make_stream<Result<Bytes>, Source>(m_session, _::DatagramInput{});
  }

  size_t max_datagram_size() const noexcept {
    return m_session ? m_session->state->max_datagram_size() : 0;
  }

  /// Own the full UTF-8 reason, including embedded NULs, once closed.
  /// Other workers see the snapshot published by the session's loop.
  String close_reason() const {
    return m_session ? m_session->state->close_reason() : String();
  }

  /// Finish CONNECT with the first close code and up to 1024 UTF-8 bytes.
  /// A call from another worker queues the close on the session's loop.
  Result<void> close(uint32_t code = 0, Str reason = {}) const {
    if (!m_session) return err(quic::_::error(xErrno_InvalidState));
    auto keep = m_session;
    auto rc   = keep->state->close(code, reason);
    if (rc) return err(quic::_::error(rc));
    return ok;
  }
  template <size_t N> Result<void> close(uint32_t code, const char (&reason)[N]) const {
    XPP_IF_SOME(text, _::literal(reason)) {
      return close(code, *text);
    }
    return err(quic::_::error(xErrno_InvalidArg));
  }

private:
  friend struct _::Connect;
  template <class F> friend struct _::Upgrade;

  explicit Session(_::Ref<_::State> session) : SessionHandle(std::move(session)) {}
};

} // namespace webtransport
namespace wt = webtransport;
} // namespace xpp

#endif // X_HAS_WEBTRANSPORT
#endif // XPP_WEBTRANSPORT_SESSION_H
