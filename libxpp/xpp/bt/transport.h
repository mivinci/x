/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_TRANSPORT_H
#define XPP_BT_TRANSPORT_H

#include <cerrno>
#include <cstdint>
#include <utility>

#include <xpp/bt/types.h>
#include <xpp/net/tcp.h>
#include <xpp/net/udp.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/promise/adapter/timer.h>

namespace xpp {
namespace bt {
namespace _ {

// Protocol deadlines already use the owner loop's monotonic nanosecond clock.
inline Promise<void> timer_at(uint64_t deadline) {
  return xpp::_::adapt_on_loop<void, TimerAdapter>(xpp::_::TimerDeadline{deadline});
}

// The protocol owns the deadline. Its pinned driver keeps one stable waker,
// so a timer only needs to register it when the earliest deadline changes.
class Alarm {
public:
  bool due(uint64_t now) const {
    return m_deadline <= now;
  }

  void arm(const PromiseContext &cx, uint64_t deadline) {
    if (deadline == m_deadline) return;
    reset();
    if (deadline == UINT64_MAX) return;
    m_deadline = deadline;
    m_timer    = xpp::_::_extract_node(timer_at(deadline));
    if (m_timer->poll(cx)) cx.reschedule();
  }

  void reset() {
    m_timer.reset();
    m_deadline = UINT64_MAX;
  }

private:
  uint64_t                     m_deadline = UINT64_MAX;
  xpp::_::OwnPromiseNode<void> m_timer;
};

template <class T> class Pending {
public:
  using Checked = xpp::Result<T, AsyncError>;
  void start(Promise<T> value) {
    m_node = xpp::_::_extract_node(std::move(value).into_result(), "empty BitTorrent operation");
  }
  Option<Checked> poll(const PromiseContext &cx) {
    if (!m_node) return none;
    auto result = m_node->poll(cx);
    if (result) m_node.reset();
    return result;
  }
  explicit operator bool() const {
    return bool(m_node);
  }
  void reset() {
    m_node.reset();
  }

private:
  xpp::_::OwnPromiseNode<Checked> m_node;
};

inline xErrno accepted(ssize_t count, size_t &bytes) {
  if (count > 0) {
    bytes = static_cast<size_t>(count);
    return xErrno_Ok;
  }
  if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return xErrno_Again;
  return xErrno_SysError;
}

class Pipe {
public:
  virtual ~Pipe()                                                     = default;
  virtual Promise<io::Result<size_t>> read(uint8_t *dst, size_t size) = 0;
  virtual xErrno                      write(const uint8_t *src, size_t size, size_t &bytes) = 0;
  virtual Promise<io::Result<void>>   writable()                                            = 0;
};

class TcpPipe final : public Pipe {
public:
  explicit TcpPipe(net::TcpStream stream) : m_stream(std::move(stream)) {}
  Promise<io::Result<size_t>> read(uint8_t *dst, size_t size) override {
    return m_stream.read(dst, size);
  }
  xErrno write(const uint8_t *src, size_t size, size_t &bytes) override {
    return accepted(m_stream.try_write(src, size), bytes);
  }
  Promise<io::Result<void>> writable() override {
    return m_stream.writable();
  }

private:
  net::TcpStream m_stream;
};

struct Incoming {
  Own<Pipe> pipe;
  xBtPeer   peer    = {};
  TorrentId torrent = 0;
};

/// The poller owns transport resources. An adapter keeps a pending connection
/// until handed to the driver, or drops it on cancellation and shutdown.
class Adapter {
public:
  virtual ~Adapter() = default;
  virtual Promise<io::Result<void>> start(net::SocketAddr) {
    return resolve(io::Result<void>(ok));
  }
  virtual Promise<io::Result<Own<Pipe>>> connect(net::SocketAddr) {
    return resolve(io::Result<Own<Pipe>>(err, io::Error::from_xerrno(xErrno_NotSupported)));
  }
  virtual Promise<io::Result<uint32_t>> announce(const xBtJobInfo &) {
    return resolve(io::Result<uint32_t>(err, io::Error::from_xerrno(xErrno_NotSupported)));
  }
  virtual Option<Incoming> poll(const PromiseContext &cx) = 0;
  virtual void             remove(TorrentId) {}
};

struct Adapters {
  Own<Adapter> utp;
  Own<Adapter> webtorrent;
};

class Connection {
public:
  explicit Connection(Own<Pipe> pipe) : m_pipe(std::move(pipe)) {}
  xErrno send(const xBtWrite &write, size_t &count) {
    auto rc = m_pipe->write(write.data, write.len, count);
    if (rc == xErrno_Again) m_writable.start(m_pipe->writable());
    return rc;
  }
  void resume() {
    m_paused = false;
  }
  bool poll(const PromiseContext &cx, xBtSession session, uint64_t now, xBtConnId id) {
    xBtInput event = {};
    event.conn     = id;
    if (m_writable) {
      XPP_IF_SOME(ready, m_writable.poll(cx)) {
        event.kind = *ready && ready->unwrap() ? xBtInputKind_Writable : xBtInputKind_Disconnected;
        xBtHandleEvent(session, now, &event);
        return true;
      }
    }
    if (m_paused) return false;
    if (m_begin == m_end) {
      if (!m_read) m_read.start(m_pipe->read(m_data, sizeof(m_data)));
      auto result = m_read.poll(cx);
      if (!result) return false;
      auto &value = result.unwrap();
      if (!value || !value.unwrap() || !*value.unwrap()) {
        event.kind = xBtInputKind_Disconnected;
        xBtHandleEvent(session, now, &event);
        return true;
      }
      m_begin = 0;
      m_end   = *value.unwrap();
    }
    size_t consumed = 0;
    auto   rc       = xBtHandleRead(session, now, id, m_data + m_begin, m_end - m_begin, &consumed);
    m_begin += consumed;
    m_paused = rc != xErrno_Ok;
    return true;
  }

private:
  Own<Pipe>                   m_pipe;
  uint8_t                     m_data[32768];
  size_t                      m_begin = 0, m_end = 0;
  bool                        m_paused = false;
  Pending<io::Result<size_t>> m_read;
  Pending<io::Result<void>>   m_writable;
};

class DatagramPort {
public:
  DatagramPort(xBtEndpoint endpoint, net::UdpSocket socket)
      : m_endpoint(endpoint), m_socket(std::move(socket)) {}
  xErrno send(const xBtWrite &write, size_t &count) {
    auto n  = m_socket.try_send_to(write.data, write.len, address(write.address));
    auto rc = accepted(n, count);
    if (rc == xErrno_Again) m_writable.start(m_socket.writable());
    return rc;
  }
  bool poll(const PromiseContext &cx, xBtSession session, uint64_t now) {
    if (m_writable) {
      XPP_IF_SOME(ready, m_writable.poll(cx)) {
        (void)ready;
        xBtInput input = {};
        input.endpoint = m_endpoint;
        input.kind     = xBtInputKind_Writable;
        xBtHandleEvent(session, now, &input);
        return true;
      }
    }
    if (!m_read) m_read.start(m_socket.recv_from(m_data, sizeof(m_data)));
    auto response = m_read.poll(cx);
    if (!response) return false;
    auto &result = response.unwrap();
    if (result && result.unwrap()) {
      auto &packet = *result.unwrap();
      auto  sender = address(packet.second);
      xBtHandleDatagram(session, now, m_endpoint, &sender, m_data, packet.first);
    }
    return true;
  }

private:
  xBtEndpoint                                        m_endpoint;
  net::UdpSocket                                     m_socket;
  uint8_t                                            m_data[65536];
  Pending<io::Result<Pair<size_t, net::SocketAddr>>> m_read;
  Pending<io::Result<void>>                          m_writable;
};
} // namespace _
} // namespace bt
} // namespace xpp

#endif // XPP_BT_TRANSPORT_H
