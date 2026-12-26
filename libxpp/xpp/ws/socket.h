/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_WS_SOCKET_H
#define XPP_WS_SOCKET_H

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/io/utils.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/promise/context.h>
#include <xpp/result.h>
#include <xpp/scheduler.h>
#include <xpp/stream/core.h>
#include <xpp/string.h>

#include <x/http/ws.h>

namespace xpp {
namespace ws {

struct Options {
  size_t   max_message_bytes  = 1024 * 1024;
  size_t   max_write_bytes    = 1024 * 1024 + 14; // Include the longest masked header.
  uint64_t close_timeout_ms   = 5000;
  int      connect_timeout_ms = 10000;
};

namespace _ {
struct Connection;

inline bool valid(const Options &options) {
  return options.max_message_bytes && options.max_write_bytes && options.connect_timeout_ms >= 0 &&
         options.close_timeout_ms <= INT64_MAX;
}

} // namespace _

/// An owned message. Copies share immutable bytes, including for broadcasts.
class Message {
public:
  static Message text(String value) {
    return Message(xWsOpcode_Text, Bytes::from(std::move(value)));
  }
  static Message text(const char *value) {
    return Message(xWsOpcode_Text, Bytes::from(value));
  }
  static Message binary(Bytes value) {
    return Message(xWsOpcode_Binary, std::move(value));
  }

  bool is_text() const noexcept {
    return m_opcode == xWsOpcode_Text;
  }
  const Bytes &data() const noexcept {
    return m_data;
  }

private:
  friend struct _::Connection;
  Message(xWsOpcode opcode, Bytes data) : m_opcode(opcode), m_data(std::move(data)) {}
  xWsOpcode m_opcode;
  Bytes     m_data;
};

struct Error {
  enum class Kind {
    InvalidArgument,
    Connect,
    Handshake,
    Busy,
    Closed,
    Transport,
    Protocol,
    TooLarge
  };

  explicit Error(Kind kind, uint16_t code = 0, Bytes reason = {})
      : kind(kind), code(code), reason(std::move(reason)) {}

  Kind     kind;
  uint16_t code;
  Bytes    reason;
};

template <class T> using Result = xpp::Result<T, Error>;

class WebSocket;

namespace _ {

struct Connect;
template <class F> struct Upgrade;

// Only one operation owns each registration. A losing poll or a cancelled
// operation must never clear a sibling's wake handle.
struct Waiter {
  const void          *owner = nullptr;
  Option<PromiseWaker> waker;

  bool busy(const void *node) const {
    return owner && owner != node;
  }
  void wait(const void *node, const PromiseContext &cx) {
    owner = node;
    waker = cx.waker();
  }
  void release(const void *node) {
    if (owner == node) {
      owner = nullptr;
      waker = none;
    }
  }
  void wake() {
    if (waker) waker.unwrap().wake();
  }
};

// The C callbacks borrow this stable address. The connection, its operations
// and the stream share ownership on the loop thread. The last reference
// cancels a handshake or aborts an open socket synchronously.
struct Connection final : xpp::_::LoopTask {
  explicit Connection(const Options &options) : loop(xEventLoopCurrent()) {
    flow.max_message_bytes = options.max_message_bytes;
    flow.max_write_bytes   = options.max_write_bytes;
    flow.close_timeout_ms  = options.close_timeout_ms;
    flow.on_drain          = [](xWsConn, void *arg) {
      auto &self   = *static_cast<Connection *>(arg);
      self.drained = true;
      self.writer.wake();
    };
    cancel = [](LoopTask *task) {
      auto &self     = *static_cast<Connection *>(task);
      self.cancelled = true;
      self.dispose();
    };
    xpp::_::LoopState::get(loop)->track(this);
  }

  ~Connection() {
    dispose();
  }

  void dispose() {
    if (!linked) return;
    unlink();
    const bool rebind = loop != xEventLoopCurrent();
    if (rebind) xEventLoopEnter(loop);
    if (pending) {
      xWsConnectCancel(pending);
      pending = nullptr;
      connecting.wake();
    }
    if (handle) xWsAbort(handle);
    if (rebind) xEventLoopLeave();
  }

  void unlink() {
    if (linked) xListDel(this);
    linked = false;
  }

  bool ready(const PromiseContext &cx) const {
    if (cancelled) {
      cx.cancel();
      return false;
    }
    return !linked || cx.require_loop(loop);
  }

  static xWsCallbacks callbacks() {
    xWsCallbacks cbs = {};
    cbs.on_open      = [](xWsConn handle, void *arg) {
      auto &self   = *static_cast<Connection *>(arg);
      self.pending = nullptr;
      self.opened  = true;
      self.handle  = handle;
      if (xWsSetFlowControl(handle, &self.flow) != xErrno_Ok) xWsAbort(handle);
      self.connecting.wake();
    };
    cbs.on_message = [](xWsConn handle, xWsOpcode opcode, const void *data, size_t size,
                        void *arg) {
      auto &self = *static_cast<Connection *>(arg);
      // The callback's payload expires on return. Stop before the parser
      // can dispatch another message, even from the same TCP read.
      self.inbox = Message(opcode, Bytes::from(static_cast<const uint8_t *>(data), size));
      if (xWsPause(handle) != xErrno_Ok) xWsAbort(handle);
      self.reader.wake();
    };
    cbs.on_close = [](xWsConn, uint16_t code, const char *reason, size_t size, void *arg) {
      auto &self = *static_cast<Connection *>(arg);
      self.unlink();
      self.pending = nullptr;
      self.handle  = nullptr;
      self.code    = code;
      self.reason  = Bytes::copy(reason, size);
      self.connecting.wake();
      self.reader.wake();
      self.writer.wake();
      self.closer.wake();
      self.session.wake();
    };
    return cbs;
  }

  bool clean() const {
    return code == 1000 || code == 1001 || code == 1005;
  }

  Error error() const {
    auto kind = Error::Kind::Closed;
    if (!opened)
      kind = code == 1002 ? Error::Kind::Handshake : Error::Kind::Connect;
    else if (code == 1006)
      kind = Error::Kind::Transport;
    else if (code == 1009)
      kind = Error::Kind::TooLarge;
    else if (code && !clean() && code < 3000)
      kind = Error::Kind::Protocol;
    return Error(kind, code, reason);
  }

  xEventLoop      loop;
  xWsFlowControl  flow               = {};
  xWsConnectOp    pending            = nullptr;
  xWsConn         handle             = nullptr;
  bool            linked             = true;
  bool            cancelled          = false;
  bool            opened             = false;
  bool            drained            = false;
  bool            reading            = false;
  bool            terminal_delivered = false;
  uint16_t        code               = 0;
  Bytes           reason;
  Option<Message> inbox;
  Waiter          connecting, reader, writer, closer, session;
};

struct Messages final : xpp::_::StreamSource<Result<Message>> {
  explicit Messages(Arc<Connection> state) : state(std::move(state)) {
    if (this->state->reading)
      XPP_THROW_AS(std::logic_error, "WebSocket already has a message stream");
    this->state->reading = true;
  }
  ~Messages() {
    detach();
    state->reading = false;
  }

  xpp::_::StreamStep<Result<Message>> poll_next(const PromiseContext &cx,
                                                xpp::_::StreamBudget &budget) override {
    if (!state->ready(cx) || !budget.allow(cx)) return none;
    detach();
    if (state->inbox) {
      budget.consumed(cx);
      auto msg = state->inbox.take();
      if (xWsIsOpen(state->handle) && xWsResume(state->handle) != xErrno_Ok)
        xWsAbort(state->handle);
      return Option<Result<Message>>(Result<Message>(ok, std::move(msg).unwrap()));
    }
    if (state->handle) {
      state->reader.wait(this, cx);
      return none;
    }
    if (state->clean() || state->terminal_delivered) return Option<Result<Message>>(none);
    state->terminal_delivered = true;
    budget.consumed(cx);
    return Option<Result<Message>>(Result<Message>(err, state->error()));
  }

  void detach() noexcept override {
    state->reader.release(this);
  }
  Arc<Connection> state;
};

struct Send final : xpp::_::PromiseNode<Result<void>> {
  Send(Arc<Connection> state, Message message)
      : state(std::move(state)), message(std::move(message)) {}
  ~Send() {
    state->writer.release(this);
  }

  Option<Result<void>> poll(const PromiseContext &cx) override {
    if (!state->ready(cx)) return none;
    if (state->writer.busy(this)) return Result<void>(err, Error(Error::Kind::Busy));
    state->writer.release(this);
    if (submitted && state->drained) return Result<void>(ok);
    if (!state->handle || (!submitted && !xWsIsOpen(state->handle)))
      return Result<void>(err, state->error());

    // A dropped writer may have already committed a frame. Wait for it to
    // drain before submitting ours. Never retry a frame after acceptance.
    if (!submitted && xWsBufferedAmount(state->handle) == 0) {
      const auto &bytes  = message.data();
      auto        opcode = message.is_text() ? xWsOpcode_Text : xWsOpcode_Binary;
      state->drained     = false;
      auto rc            = xWsSend(state->handle, opcode, bytes.data(), bytes.size());
      if (rc == xErrno_InvalidArg) {
        // The C limit includes the variable-length header and client mask.
        bool invalid =
          message.is_text() && xpp::_::validate_utf8(bytes.data(), bytes.size()) != SIZE_MAX;
        return Result<void>(err,
                            Error(invalid ? Error::Kind::InvalidArgument : Error::Kind::TooLarge));
      }
      if (rc != xErrno_Ok) return Result<void>(err, state->error());
      if (!xWsBufferedAmount(state->handle)) return Result<void>(ok);
      submitted = true;
    }
    state->writer.wait(this, cx);
    return none;
  }

  Arc<Connection> state;
  Message         message;
  bool            submitted = false;
};

struct Close final : xpp::_::PromiseNode<Result<void>> {
  Close(Arc<Connection> state, uint16_t code) : state(std::move(state)), code(code) {}
  ~Close() {
    state->closer.release(this);
  }

  Option<Result<void>> poll(const PromiseContext &cx) override {
    if (!state->ready(cx)) return none;
    if (state->closer.busy(this)) return Result<void>(err, Error(Error::Kind::Busy));
    state->closer.release(this);
    if (xWsIsOpen(state->handle) && xWsClose(state->handle, code) != xErrno_Ok)
      return Result<void>(err, Error(Error::Kind::InvalidArgument));
    if (!state->handle)
      return state->clean() ? Result<void>(ok) : Result<void>(err, state->error());
    state->closer.wait(this, cx);
    return none;
  }

  Arc<Connection> state;
  uint16_t        code;
};

} // namespace _

/// An owner-loop handle. Copies share one reader, writer and close handshake.
class WebSocket {
public:
  Stream<Result<Message>> messages() const {
    if (!m_state) XPP_THROW_AS(std::logic_error, "WebSocket was moved");
    return xpp::_::make_stream<Result<Message>, _::Messages>(m_state);
  }

  /// Complete when the local transport has drained this frame.
  Promise<Result<void>> send(Message message) const {
    if (!m_state) return xpp::resolve(Result<void>(err, Error(Error::Kind::Closed)));
    return io::_::operation<Result<void>, _::Send>(m_state, std::move(message));
  }

  /// Send a Close frame and wait for the peer's reply or the close deadline.
  Promise<Result<void>> close(uint16_t code = 1000) const {
    if (!m_state) return xpp::resolve(Result<void>(err, Error(Error::Kind::Closed)));
    return io::_::operation<Result<void>, _::Close>(m_state, code);
  }

  void abort() const {
    if (m_state && m_state->handle) xWsAbort(m_state->handle);
  }
  bool is_open() const noexcept {
    return m_state && xWsIsOpen(m_state->handle);
  }
  uint16_t close_code() const noexcept {
    return m_state ? m_state->code : 0;
  }
  Bytes close_reason() const noexcept {
    return m_state ? m_state->reason : Bytes{};
  }

private:
  friend struct _::Connect;
  template <class F> friend struct _::Upgrade;
  explicit WebSocket(Arc<_::Connection> state) : m_state(std::move(state)) {}
  Arc<_::Connection> m_state;
};

} // namespace ws
} // namespace xpp

#endif // XPP_WS_SOCKET_H
