/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * udp.h - xpp::net::UdpSocket: Promise-based async UDP.
 *
 * libx has no UDP API, so UdpSocket is built directly on ::socket(),
 * ::bind(), and a single owner-loop registration. recv_from/send_to use the fast-path syscall
 * + EAGAIN readiness wait pattern (same as io::read/io::write).
 *
 * recv_from and peek_from return the byte count and peer address together
 * on success. A zero-length datagram still has a sender.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_NET_UDP_H
#define XPP_NET_UDP_H

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <string>
#include <utility>

#include <xpp/io/async_fd.h>
#include <xpp/io/error.h>
#include <xpp/net/addr.h>
#include <xpp/net/dns.h>
#include <xpp/net/socket.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>

#include <x/base/error.h>

namespace xpp {
namespace net {

/**
 * @brief RAII async UDP socket.
 *
 * The socket can move between workers while one loop owns its registration.
 * recv_from / send_to use the fast-path syscall + EAGAIN readiness wait
 * pattern. Destructor closes the fd.
 *
 * Keep borrowed buffers valid until the transfer completes or the caller
 * drops the returned promise.
 *
 * Move-only. A pending operation follows the socket across moves. Explicit
 * close or destruction settles outstanding transfers with EBADF.
 * The moved-from socket is empty (is_open() == false).
 */
class UdpSocket {
public:
  UdpSocket() = default;

  UdpSocket(UdpSocket &&) noexcept            = default;
  UdpSocket &operator=(UdpSocket &&) noexcept = default;
  UdpSocket(const UdpSocket &)                = delete;
  UdpSocket &operator=(const UdpSocket &)     = delete;

  /**
   * @brief Bind to a SocketAddr.
   *
   * Sync bind wrapped in a Promise (resolves immediately).
   * Requires a current event loop. Returns Err(io::Error) on failure to
   * create, bind or register the socket.
   */
  static Promise<io::Result<UdpSocket>> bind(SocketAddr addr) {
    if (!xEventLoopCurrent())
      return xpp::resolve(
        io::Result<UdpSocket>(xpp::err, io::Error::from_xerrno(xErrno_InvalidContext)));
    struct sockaddr_storage ss;
    socklen_t               slen;
    addr.to_sockaddr(&ss, &slen);

    int fd = ::socket(ss.ss_family, SOCK_DGRAM, 0);
    if (fd < 0) {
      return xpp::resolve(io::Result<UdpSocket>(xpp::err, io::Error::from_errno(errno)));
    }

    if (io::_::set_nonblocking(fd) != 0) {
      int err = errno;
      ::close(fd);
      return xpp::resolve(io::Result<UdpSocket>(xpp::err, io::Error::from_errno(err)));
    }

    if (::bind(fd, reinterpret_cast<struct sockaddr *>(&ss), slen) != 0) {
      int err = errno;
      ::close(fd);
      return xpp::resolve(io::Result<UdpSocket>(xpp::err, io::Error::from_errno(err)));
    }

    UdpSocket socket(fd);
    auto      rc = socket.m_async.state()->registration_error;
    if (rc != xErrno_Ok)
      return xpp::resolve(io::Result<UdpSocket>(xpp::err, io::Error::from_xerrno(rc)));
    return xpp::resolve(io::Result<UdpSocket>(xpp::ok, std::move(socket)));
  }

  /**
   * @brief Bind to an address string.
   *
   * Accepts "IP:port" (e.g. "127.0.0.1:9090", "[::1]:9090") — resolved
   * synchronously. Also accepts "hostname:port" (e.g. "localhost:9090") —
   * resolved asynchronously via lookup_host().
   *
   * Returns Err(InvalidInput) on malformed input, Err(HostNotFound)
   * if the hostname can't be resolved, or Err(io::Error) on bind failure.
   */
  static Promise<io::Result<UdpSocket>> bind(const char *addr) {
    if (!addr || *addr == '\0') {
      return xpp::resolve(
        io::Result<UdpSocket>(xpp::err, io::Error::from_kind(io::ErrorKind::InvalidInput)));
    }

    auto parsed = SocketAddr::parse(addr);
    if (parsed.is_ok()) {
      return bind(parsed.unwrap());
    }

    auto hp_r = parse_host_port(addr);
    if (hp_r.is_err()) {
      return xpp::resolve(io::Result<UdpSocket>(xpp::err, hp_r.unwrap_err()));
    }
    return _::lookup_host_port(hp_r.unwrap()).and_then([](Vec<SocketAddr> addrs) {
      return bind(addrs[0]);
    });
  }

  Promise<io::Result<std::pair<size_t, SocketAddr>>> recv_from(void *buf, size_t len) {
    return receive_from(buf, len, 0);
  }

  Promise<io::Result<size_t>> send_to(const void *buf, size_t len, SocketAddr target) {
    return m_async.perform(xEvent_Write, buf, len, [target](int fd, const void *data, size_t size) {
      return io::_::fd_result(send_datagram(fd, data, size, target));
    });
  }

  /** @brief Close the socket and deregister from the event loop. */
  void close() {
    m_async.close();
  }

  int fd() const {
    return m_async.fd();
  }
  bool is_open() const {
    return !m_async.is_closed();
  }

  /** @brief Bound local address. None on error or after close. */
  Option<SocketAddr> local_addr() const {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return none;
    return sockname(lease.fd());
  }

  /** @brief Connect to a peer (connected mode: recv/send work without addresses). */
  xErrno connect(SocketAddr addr) {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return xErrno_InvalidState;
    struct sockaddr_storage ss;
    socklen_t               slen;
    addr.to_sockaddr(&ss, &slen);
    if (::connect(lease.fd(), reinterpret_cast<struct sockaddr *>(&ss), slen) != 0)
      return xErrno_SysError;
    return xErrno_Ok;
  }

  /** @brief Peer address set by connect(). */
  Option<SocketAddr> peer_addr() const {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return none;
    return peername(lease.fd());
  }

  /** @brief Connected-mode recv. */
  Promise<io::Result<size_t>> recv(void *buf, size_t len) {
    return m_async.perform(xEvent_Read, buf, len, [](int sock, void *data, size_t size) {
      return io::_::fd_result(::recv(sock, data, size, 0));
    });
  }

  /** @brief Connected-mode send. */
  Promise<io::Result<size_t>> send(const void *buf, size_t len) {
    return m_async.perform(xEvent_Write, buf, len, [](int sock, const void *data, size_t size) {
      return io::_::fd_result(::send(sock, data, size, 0));
    });
  }

  /** @brief Sync non-blocking recv. Returns -1/EAGAIN if no data. */
  ssize_t try_recv(void *buf, size_t len) {
    _::OwnedSocket::Lease lease(m_async, xEvent_Read);
    if (!lease) return -1;
    return ::recv(lease.fd(), buf, len, 0);
  }

  /** @brief Sync non-blocking send. Returns -1/EAGAIN if buffer full. */
  ssize_t try_send(const void *buf, size_t len) {
    _::OwnedSocket::Lease lease(m_async, xEvent_Write);
    if (!lease) return -1;
    return ::send(lease.fd(), buf, len, 0);
  }

  /** @brief Sync non-blocking recv_from. Returns -1/EAGAIN if no data. */
  std::pair<ssize_t, Option<SocketAddr>> try_recv_from(void *buf, size_t len) {
    _::OwnedSocket::Lease lease(m_async, xEvent_Read);
    if (!lease) return std::make_pair(static_cast<ssize_t>(-1), none);
    struct sockaddr_storage ss;
    socklen_t               slen = sizeof(ss);
    ssize_t                 n =
      ::recvfrom(lease.fd(), buf, len, 0, reinterpret_cast<struct sockaddr *>(&ss), &slen);
    if (n < 0) return std::make_pair(static_cast<ssize_t>(-1), none);
    return std::make_pair(
      n, SocketAddr::from_sockaddr(reinterpret_cast<struct sockaddr *>(&ss), slen));
  }

  /** @brief Sync non-blocking send_to. Returns -1/EAGAIN if buffer full. */
  ssize_t try_send_to(const void *buf, size_t len, SocketAddr target) {
    _::OwnedSocket::Lease lease(m_async, xEvent_Write);
    if (!lease) return -1;
    return send_datagram(lease.fd(), buf, len, target);
  }

  Promise<io::Result<std::pair<size_t, SocketAddr>>> peek_from(void *buf, size_t len) {
    return receive_from(buf, len, MSG_PEEK);
  }

  /** @brief Read without consuming (connected mode). */
  Promise<io::Result<size_t>> peek(void *buf, size_t len) {
    return m_async.perform(xEvent_Read, buf, len, [](int sock, void *data, size_t size) {
      return io::_::fd_result(::recv(sock, data, size, MSG_PEEK));
    });
  }

  Promise<io::Result<void>> readable() {
    return m_async.readable();
  }
  Promise<io::Result<void>> writable() {
    return m_async.writable();
  }

  /** @brief Get and clear SO_ERROR. */
  int take_error() {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return -1;
    int       err = 0;
    socklen_t len = sizeof(err);
    getsockopt(lease.fd(), SOL_SOCKET, SO_ERROR, &err, &len);
    return err;
  }

  io::Result<bool> broadcast() const {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return io::Result<bool>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    int       val = 0;
    socklen_t len = sizeof(val);
    if (getsockopt(lease.fd(), SOL_SOCKET, SO_BROADCAST, &val, &len) != 0)
      return io::Result<bool>(xpp::err, io::Error::from_errno(errno));
    return io::Result<bool>(xpp::ok, val != 0);
  }

  io::Result<bool> set_broadcast(bool enable) {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return io::Result<bool>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    int val = enable ? 1 : 0;
    if (setsockopt(lease.fd(), SOL_SOCKET, SO_BROADCAST, &val, sizeof(val)) != 0)
      return io::Result<bool>(xpp::err, io::Error::from_errno(errno));
    return io::Result<bool>(xpp::ok, true);
  }

  io::Result<uint32_t> ttl() const {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return io::Result<uint32_t>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    uint32_t  val = 0;
    socklen_t len = sizeof(val);
    if (getsockopt(lease.fd(), IPPROTO_IP, IP_TTL, &val, &len) != 0)
      return io::Result<uint32_t>(xpp::err, io::Error::from_errno(errno));
    return io::Result<uint32_t>(xpp::ok, val);
  }

  io::Result<bool> set_ttl(uint32_t ttl) {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return io::Result<bool>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    if (setsockopt(lease.fd(), IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl)) != 0)
      return io::Result<bool>(xpp::err, io::Error::from_errno(errno));
    return io::Result<bool>(xpp::ok, true);
  }

private:
  _::OwnedSocket m_async;

  explicit UdpSocket(int fd) : m_async(fd) {}

  static ssize_t send_datagram(int sock, const void *buf, size_t len, const SocketAddr &target) {
    struct sockaddr_storage ss;
    socklen_t               slen;
    target.to_sockaddr(&ss, &slen);
    return ::sendto(sock, buf, len, 0, reinterpret_cast<struct sockaddr *>(&ss), slen);
  }

  Promise<io::Result<std::pair<size_t, SocketAddr>>> receive_from(void *buf, size_t len,
                                                                  int flags) {
    using Datagram = std::pair<size_t, SocketAddr>;
    auto receive   = [flags](int sock, void *data, size_t size) -> io::Result<Datagram> {
      struct sockaddr_storage ss {};
      socklen_t               slen = sizeof(ss);
      auto                   *sa   = reinterpret_cast<struct sockaddr *>(&ss);
      ssize_t                 n    = ::recvfrom(sock, data, size, flags, sa, &slen);
      if (n < 0) return err(io::Error::from_errno(errno));
      auto address = SocketAddr::from_sockaddr(sa, slen);
      if (!address) return err(io::Error::from_errno(EAFNOSUPPORT));
      return ok(std::make_pair(static_cast<size_t>(n), std::move(address).unwrap()));
    };
    return m_async.perform<Datagram>(xEvent_Read, buf, len, receive);
  }
};

} // namespace net
} // namespace xpp

#endif // XPP_NET_UDP_H
