/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_UTP_H
#define XPP_BT_UTP_H

#include <algorithm>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bt/transport.h>
#include <xpp/scheduler.h>
#include <xpp/vec.h>

#include <x/base/random.h>
#include <x/utp/utp.h>

namespace xpp {
namespace bt {
namespace _ {

struct UtpFlow {
  UtpFlow(xUtpSocket socket, net::SocketAddr addr) : native(socket), remote(addr) {}
  UtpFlow(const UtpFlow &)            = delete;
  UtpFlow &operator=(const UtpFlow &) = delete;
  ~UtpFlow() {
    xUtpDestroy(native);
  }
  xUtpStats stats() const {
    xUtpStats value;
    xUtpGetStats(native, &value);
    return value;
  }
  xUtpSocket      native;
  net::SocketAddr remote;
};

/// Transport waits are children of the same driver poll. The UDP adapter
/// registers its read, write and timeout wakes on that shared context.
class UtpRead : public xpp::_::PromiseNode<io::Result<size_t>> {
public:
  UtpRead(Arc<UtpFlow> flow, uint8_t *dst, size_t len)
      : m_flow(std::move(flow)), m_dst(dst), m_len(len) {}
  Option<io::Result<size_t>> poll(const PromiseContext &) override {
    size_t n  = 0;
    auto   rc = xUtpRead(m_flow->native, m_dst, m_len, &n);
    if (rc == xErrno_Again) return none;
    if (rc) return io::Result<size_t>(err, io::Error::from_xerrno(rc));
    return io::Result<size_t>(ok, n);
  }

private:
  Arc<UtpFlow> m_flow;
  uint8_t     *m_dst;
  size_t       m_len;
};

class UtpWritable : public xpp::_::PromiseNode<io::Result<void>> {
public:
  explicit UtpWritable(Arc<UtpFlow> flow) : m_flow(std::move(flow)) {}
  Option<io::Result<void>> poll(const PromiseContext &) override {
    auto stats = m_flow->stats();
    if (stats.state >= xUtpState_Closing)
      return io::Result<void>(err, io::Error(io::ErrorKind::BrokenPipe));
    if (!stats.writable) return none;
    return io::Result<void>(ok);
  }

private:
  Arc<UtpFlow> m_flow;
};

class UtpPipe final : public Pipe {
public:
  explicit UtpPipe(Arc<UtpFlow> flow) : m_flow(std::move(flow)) {}
  ~UtpPipe() override {
    xUtpClose(m_flow->native);
  }
  Promise<io::Result<size_t>> read(uint8_t *dst, size_t len) override {
    return xpp::_::make_pending<io::Result<size_t>, UtpRead>(nullptr, m_flow, dst, len);
  }
  xErrno write(const uint8_t *data, size_t len, size_t &count) override {
    return xUtpSend(m_flow->native, data, len, &count);
  }
  Promise<io::Result<void>> writable() override {
    return xpp::_::make_pending<io::Result<void>, UtpWritable>(nullptr, m_flow);
  }

private:
  Arc<UtpFlow> m_flow;
};

class UtpConnect : public xpp::_::PromiseNode<io::Result<Own<Pipe>>> {
public:
  explicit UtpConnect(Arc<UtpFlow> flow) : m_flow(std::move(flow)) {}
  ~UtpConnect() override {
    if (!m_delivered) xUtpClose(m_flow->native);
  }
  Option<io::Result<Own<Pipe>>> poll(const PromiseContext &) override {
    auto stats = m_flow->stats();
    if (stats.state == xUtpState_Connecting) return none;
    if (stats.state != xUtpState_Connected)
      return io::Result<Own<Pipe>>(err, io::Error::from_xerrno(stats.error));
    m_delivered = true;
    return io::Result<Own<Pipe>>(ok, Own<Pipe>(new UtpPipe(m_flow)));
  }

private:
  Arc<UtpFlow> m_flow;
  bool         m_delivered = false;
};

class UtpAdapter final : public Adapter {
public:
  explicit UtpAdapter(size_t capacity) : m_capacity(capacity) {}
  Promise<io::Result<void>> start(net::SocketAddr addr) override {
    return net::UdpSocket::bind(addr).map_ok(
      [this](net::UdpSocket socket) { m_socket = std::move(socket); });
  }

  Promise<io::Result<Own<Pipe>>> connect(net::SocketAddr remote) override {
    using Result = io::Result<Own<Pipe>>;
    if (m_flows.size() >= m_capacity || !remote.is_ipv4())
      return resolve(Result(err, io::Error(io::ErrorKind::AddrNotAvailable)));
    xUtpConfig config;
    xUtpConfigInit(&config);
    auto rc = xRandomBytes(reinterpret_cast<uint8_t *>(&config.connection_id), 2);
    if (rc) return resolve(Result(err, io::Error::from_xerrno(rc)));
    while (find(remote, config.connection_id))
      ++config.connection_id;
    xUtpSocket socket = nullptr;
    rc                = xUtpConnect(&config, current_time(), &socket);
    if (rc) return resolve(Result(err, io::Error::from_xerrno(rc)));
    auto flow = Arc<UtpFlow>::make(socket, remote);
    m_flows.push(flow);
    return xpp::_::make_pending<Result, UtpConnect>(nullptr, std::move(flow));
  }

  Option<Incoming> poll(const PromiseContext &cx) override {
    const auto now = current_time();
    if (m_timer && m_timer.poll(cx)) m_deadline = UINT64_MAX;
    if (m_writable) m_writable.poll(cx);
    Option<Incoming> incoming;
    auto            &udp = m_socket.unwrap();
    for (unsigned i = 0; i < 64; ++i) {
      if (!m_read) m_read.start(udp.recv_from(m_input, sizeof(m_input)));
      auto ready = m_read.poll(cx);
      if (!ready) break;
      auto &packet = ready.unwrap();
      if (!packet || !packet.unwrap()) {
        cx.reschedule();
        break;
      }
      auto &result = *packet.unwrap();
      incoming     = receive(result.second, result.first, now);
      cx.reschedule();
      if (incoming) break;
    }
    uint64_t deadline = UINT64_MAX;
    unsigned sent     = 0;
    m_flows.retain([&](const Arc<UtpFlow> &flow) {
      auto     native = flow->native;
      uint64_t due    = UINT64_MAX;
      if (!xUtpPollTimeout(native, &due) && due <= now) {
        xUtpHandleTimeout(native, now);
        cx.reschedule();
      }
      while (!m_writable && sent < 128) {
        xUtpWrite packet;
        if (xUtpPollWrite(native, now, &packet)) break;
        size_t count = 0;
        auto   rc    = accepted(udp.try_send_to(packet.data, packet.len, flow->remote), count);
        xUtpHandleWriteResult(native, now, rc);
        if (rc == xErrno_Again) {
          m_writable.start(udp.writable());
          cx.reschedule();
        }
        if (rc) break;
        ++sent;
      }
      if (xUtpPollTimeout(native, &due) == xErrno_Again) {
        cx.reschedule();
        return false;
      }
      if (due < deadline) deadline = due;
      return true;
    });
    if (sent == 128) cx.reschedule();
    if (deadline != m_deadline) {
      m_timer.reset();
      m_deadline = deadline;
      if (deadline != UINT64_MAX) {
        m_timer.start(after(deadline > now ? (deadline - now + 999999) / 1000000 : 0));
        if (m_timer.poll(cx)) {
          m_deadline = UINT64_MAX;
          cx.reschedule();
        }
      }
    }
    return incoming;
  }

private:
  static uint64_t current_time() {
    return xpp::_::LoopState::get(xEventLoopCurrent())->clock.now();
  }
  UtpFlow *find(net::SocketAddr addr, uint16_t id) {
    for (auto &flow : m_flows)
      if (flow->remote == addr && flow->stats().receive_id == id) return flow.get();
    return nullptr;
  }
  Option<Incoming> receive(net::SocketAddr remote, size_t size, uint64_t now) {
    xUtpPacket packet;
    if (xUtpInspect(m_input, size, &packet)) return none;
    if (auto *flow = find(remote, packet.receive_id)) {
      xUtpHandleDatagram(flow->native, now, m_input, size);
      return none;
    }
    if (!packet.syn || m_flows.size() >= m_capacity) return none;
    xUtpConfig config;
    xUtpConfigInit(&config);
    if (xRandomBytes(reinterpret_cast<uint8_t *>(&config.initial_sequence), 2)) return none;
    xUtpSocket socket = nullptr;
    if (xUtpAccept(&config, now, m_input, size, &socket)) return none;
    auto flow = Arc<UtpFlow>::make(socket, remote);
    m_flows.push(flow);
    Incoming incoming;
    incoming.pipe.reset(new UtpPipe(std::move(flow)));
    incoming.peer.transport = xBtTransport_Utp;
    incoming.peer.address   = address(remote);
    return std::move(incoming);
  }

  size_t                                             m_capacity;
  Vec<Arc<UtpFlow>>                                  m_flows;
  Option<net::UdpSocket>                             m_socket;
  uint8_t                                            m_input[65536];
  Pending<io::Result<Pair<size_t, net::SocketAddr>>> m_read;
  Pending<io::Result<void>>                          m_writable;
  Pending<void>                                      m_timer;
  uint64_t                                           m_deadline = UINT64_MAX;
};

} // namespace _

/// Register with ClientBuilder::utp. UDP and TCP share a numeric listen port.
inline Own<_::Adapter> utp(size_t capacity = 128) {
  return Own<_::Adapter>(new _::UtpAdapter(std::min<size_t>(capacity, 65535)));
}

} // namespace bt
} // namespace xpp

#endif // XPP_BT_UTP_H
