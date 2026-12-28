/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tcp.h - xpp::net::TcpStream and TcpListener: Promise-based async TCP.
 *
 * A listener and its single pending accept follow the owner event loop.
 * Managed connects resolve synchronous failures and reclaim their resolver
 * on completion or shutdown.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_NET_TCP_H
#define XPP_NET_TCP_H

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstddef>
#include <new>
#include <utility>

#include <xpp/compiler.h>
#include <xpp/io/async_fd.h>
#include <xpp/io/error.h>
#include <xpp/net/addr.h>
#include <xpp/net/dns.h>
#include <xpp/net/socket.h>
#include <xpp/net/tls.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/pair.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/promise/error.h>
#include <xpp/result.h>
#include <xpp/stream/core.h>

#include <x/base/error.h>
#include <x/base/event.h>
#include <x/base/net_io.h>
#include <x/net/tcp.h>

namespace xpp {
namespace io {
namespace _ {
struct LengthDelimited;
} // namespace _
} // namespace io

namespace net {

/* ── TcpStream ───────────────────────────────────────────────────────── */

/**
 * @brief RAII async TCP connection.
 *
 * The connection can move between workers. One loop owns the registration
 * and TLS driver. Each direction permits one pending operation. The caller
 * keeps its buffer alive until completion or cancellation.
 */
class TcpStream {
public:
  /**
   * @brief Async connect to an address string.
   *
   * Accepts an IP literal or a hostname with a port. The connector resolves
   * the original host once and uses it for TLS throughout the operation.
   *
   * Returns Err(InvalidInput) on malformed input, Err(HostNotFound)
   * if the hostname can't be resolved, or Err(io::Error) on connect failure.
   *
   * Aligned with TcpListener::bind(const char *addr).
   */
  static Promise<io::Result<TcpStream>> connect(const char                *addr,
                                                Option<const TlsContext &> tls = none);

  /** @brief Async connect to a SocketAddr. */
  static Promise<io::Result<TcpStream>> connect(SocketAddr                 addr,
                                                Option<const TlsContext &> tls = none);

  TcpStream()                                 = default;
  TcpStream(TcpStream &&) noexcept            = default;
  TcpStream &operator=(TcpStream &&) noexcept = default;
  TcpStream(const TcpStream &)                = delete;
  TcpStream &operator=(const TcpStream &)     = delete;

  /** @brief Read from the active transport, waiting for readiness on EAGAIN. */
  Promise<io::Result<size_t>> read(void *buf, size_t len) {
    return m_async.tcp_io(xEvent_Read, buf, nullptr, len);
  }

  /** @brief Write a prefix and report the bytes accepted by the transport. */
  Promise<io::Result<size_t>> write(const void *buf, size_t len) {
    return m_async.tcp_io(xEvent_Write, nullptr, buf, len);
  }

  /** @brief Direct nonblocking read. TLS requires the owner loop. */
  ssize_t try_read(void *buf, size_t len) {
    return m_async.try_tcp(xEvent_Read, buf, nullptr, len);
  }

  /** @brief Direct nonblocking write. TLS requires the owner loop. */
  ssize_t try_write(const void *buf, size_t len) {
    return m_async.try_tcp(xEvent_Write, nullptr, buf, len);
  }

  /** @brief Wait for readability. */
  Promise<io::Result<void>> readable() {
    return m_async.readable();
  }

  /** @brief Wait for writability. */
  Promise<io::Result<void>> writable() {
    return m_async.writable();
  }

  /** @brief Peek at plain TCP bytes. TLS transports have no peek operation. */
  Promise<io::Result<size_t>> peek(void *buf, size_t len) {
    bool encrypted = state() && state()->tls;
    return m_async.perform(xEvent_Read, buf, len, [encrypted](int fd, void *data, size_t size) {
      if (encrypted) return io::Result<size_t>(err, io::Error::from_errno(EOPNOTSUPP));
      return io::_::fd_result(xNetRecv(fd, data, size, MSG_PEEK));
    });
  }

  /** @brief Get and clear the pending socket error (SO_ERROR). Returns 0 if no error. */
  int take_error() {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return -1;
    int       err = 0;
    socklen_t len = sizeof(err);
    if (xNetGetSockOpt(lease.fd(), SOL_SOCKET, SO_ERROR, &err, &len) != 0) return -1;
    return err;
  }

  /** @brief Get TCP_NODELAY. */
  io::Result<bool> nodelay() const {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return io::Result<bool>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    int       val = 0;
    socklen_t len = sizeof(val);
    if (xNetGetSockOpt(lease.fd(), IPPROTO_TCP, TCP_NODELAY, &val, &len) != 0)
      return io::Result<bool>(xpp::err, io::Error::from_errno(errno));
    return io::Result<bool>(xpp::ok, val != 0);
  }

  /** @brief Set TCP_NODELAY. Returns Ok(true) on success. */
  io::Result<bool> set_nodelay(bool enable) {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return io::Result<bool>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    int val = enable ? 1 : 0;
    if (xNetSetSockOpt(lease.fd(), IPPROTO_TCP, TCP_NODELAY, &val, sizeof(val)) != 0)
      return io::Result<bool>(xpp::err, io::Error::from_errno(errno));
    return io::Result<bool>(xpp::ok, true);
  }

  /** @brief Get IP_TTL. */
  io::Result<uint32_t> ttl() const {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return io::Result<uint32_t>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    uint32_t  val = 0;
    socklen_t len = sizeof(val);
    if (xNetGetSockOpt(lease.fd(), IPPROTO_IP, IP_TTL, &val, &len) != 0)
      return io::Result<uint32_t>(xpp::err, io::Error::from_errno(errno));
    return io::Result<uint32_t>(xpp::ok, val);
  }

  /** @brief Set IP_TTL. Returns Ok(true) on success. */
  io::Result<bool> set_ttl(uint32_t ttl) {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return io::Result<bool>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    if (xNetSetSockOpt(lease.fd(), IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl)) != 0)
      return io::Result<bool>(xpp::err, io::Error::from_errno(errno));
    return io::Result<bool>(xpp::ok, true);
  }

  /** @brief Get SO_LINGER seconds, or -1 if disabled. */
  io::Result<int32_t> linger() const {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return io::Result<int32_t>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    struct linger lng = {};
    socklen_t     len = sizeof(lng);
    if (xNetGetSockOpt(lease.fd(), SOL_SOCKET, SO_LINGER, &lng, &len) != 0)
      return io::Result<int32_t>(xpp::err, io::Error::from_errno(errno));
    return io::Result<int32_t>(xpp::ok, lng.l_onoff ? lng.l_linger : -1);
  }

  /** @brief Set SO_LINGER seconds. Pass -1 to disable. */
  io::Result<bool> set_linger(int32_t seconds) {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return io::Result<bool>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    struct linger lng;
    lng.l_onoff  = seconds >= 0 ? 1 : 0;
    lng.l_linger = seconds >= 0 ? seconds : 0;
    if (xNetSetSockOpt(lease.fd(), SOL_SOCKET, SO_LINGER, &lng, sizeof(lng)) != 0)
      return io::Result<bool>(xpp::err, io::Error::from_errno(errno));
    return io::Result<bool>(xpp::ok, true);
  }

  /** @brief Close and release resources. */
  void close() {
    m_async.close();
  }

  int fd() const {
    return m_async.fd();
  }
  bool is_open() const {
    return !m_async.is_closed();
  }

  /** @brief Get peer address. */
  Option<SocketAddr> peer_addr() const {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return none;
    return peername(lease.fd());
  }

  /** @brief Get local address. */
  Option<SocketAddr> local_addr() const {
    _::OwnedSocket::Lease lease(m_async);
    if (!lease) return none;
    return sockname(lease.fd());
  }

private:
  friend class TcpListener;
  friend struct io::_::LengthDelimited;

  _::OwnedSocket m_async;

  _::SocketState *state() const {
    return m_async.state();
  }

  static Promise<io::Result<TcpStream>> connect_host(const char *host, uint16_t port,
                                                     Option<const TlsContext &> tls);

  static io::Result<TcpStream> adopt(xTcpConn conn) {
    TcpStream stream(conn);
    auto      rc = stream.state()->registration_error;
    if (rc != xErrno_Ok) return err(io::Error::from_xerrno(rc));
    return ok(std::move(stream));
  }

  explicit TcpStream(xTcpConn conn) : m_async(conn) {}
};

/* ── TcpListener ──────────────────────────────────────────────────── */

/**
 * @brief Move-only IPv4 listener with one outstanding accept.
 *
 * Moves preserve the pending accept. Dropping the accept pauses the listener
 * until the next call. Destroying the listener or closing its owner loop
 * cancels the request. A second pending accept is a contract violation.
 */
class TcpListener {
public:
  /**
   * @brief Bind to a SocketAddr.
   *
   * Sync bind wrapped in a Promise (resolves immediately).
   * Returns Err(io::Error) on failure.
   */
  static Promise<io::Result<TcpListener>> bind(SocketAddr addr) {
    auto loop = xEventLoopCurrent();
    if (!loop)
      return xpp::resolve(
        io::Result<TcpListener>(xpp::err, io::Error::from_xerrno(xErrno_InvalidContext)));
    if (!addr.is_ipv4())
      return xpp::resolve(
        io::Result<TcpListener>(xpp::err, io::Error::from_kind(io::ErrorKind::InvalidInput)));
    const auto &owner = xpp::_::LoopState::get(loop);
    if (owner->stopping())
      return xpp::resolve(
        io::Result<TcpListener>(xpp::err, io::Error::from_kind(io::ErrorKind::Other)));
    Own<Impl> impl(new (std::nothrow) Impl(loop));
    if (!impl)
      return xpp::resolve(
        io::Result<TcpListener>(xpp::err, io::Error::from_xerrno(xErrno_NoMemory)));
    _::IpText   text;
    const char *ip = _::format_ip(text, addr.ip());
    impl->listener = xTcpListenerCreate(ip, addr.port(), nullptr, on_accept, impl.get());
    if (!impl->listener) {
      return xpp::resolve(io::Result<TcpListener>(xpp::err, io::Error::from_errno(errno)));
    }
    owner->track(impl.get());
    // Leave connections in the kernel backlog until an accept is requested.
    auto rc = xTcpListenerSetCallback(impl->listener, nullptr, nullptr);
    if (rc != xErrno_Ok)
      return xpp::resolve(io::Result<TcpListener>(xpp::err, io::Error::from_xerrno(rc)));
    return xpp::resolve(io::Result<TcpListener>(xpp::ok, TcpListener(std::move(impl))));
  }

  /** @brief Bind an IPv4 literal or the first IPv4 address of a hostname. */
  static Promise<io::Result<TcpListener>> bind(const char *addr) {
    if (!addr || *addr == '\0') {
      return xpp::resolve(
        io::Result<TcpListener>(xpp::err, io::Error::from_kind(io::ErrorKind::InvalidInput)));
    }

    auto parsed = SocketAddr::parse(addr);
    if (parsed.is_ok()) {
      return bind(parsed.unwrap());
    }

    auto hp_r = parse_host_port(addr);
    if (hp_r.is_err()) {
      return xpp::resolve(io::Result<TcpListener>(xpp::err, hp_r.unwrap_err()));
    }
    return _::lookup_host_port(hp_r.unwrap()).and_then([](Vec<SocketAddr> addrs) {
      for (const auto &addr : addrs) {
        if (addr.is_ipv4()) return bind(addr);
      }
      return xpp::resolve(
        io::Result<TcpListener>(xpp::err, io::Error::from_kind(io::ErrorKind::HostNotFound)));
    });
  }

  TcpListener()                                   = default;
  TcpListener(TcpListener &&) noexcept            = default;
  TcpListener &operator=(TcpListener &&) noexcept = default;
  TcpListener(const TcpListener &)                = delete;
  TcpListener &operator=(const TcpListener &)     = delete;

  ~TcpListener() = default;

  /** @brief Accept next connection. Resolves to {TcpStream, SocketAddr} when a peer connects. */
  Promise<io::Result<Pair<TcpStream, SocketAddr>>> accept() {
    if (!is_open()) return xpp::resolve(io::Result<Accepted>(err, io::Error::from_errno(EBADF)));
    if (m_impl->loop != xEventLoopCurrent())
      return io::_::fd_logic_error<Accepted>("accept requires the listener's event loop");
    if (m_impl->pending) return io::_::fd_logic_error<Accepted>("a TCP accept is already pending");
    return xpp::_::adapt_on_loop<io::Result<Accepted>, AcceptAdapter>(*m_impl);
  }

  /**
   * @brief Transfer a paused listener to libx on its owning loop.
   *
   * Returns null and retains ownership if closed, on another loop or while
   * an accept is pending. On success the recipient must install a callback
   * and ultimately destroy the listener or transfer it to another owner.
   */
  xTcpListener into_raw() && {
    if (!is_open() || m_impl->loop != xEventLoopCurrent() || m_impl->pending) return nullptr;
    auto listener = m_impl->listener;
    xListDel(m_impl.get());
    m_impl->listener = nullptr;
    m_impl.reset();
    return listener;
  }

  bool is_open() const {
    return m_impl && m_impl->listener;
  }

  /** @brief Get the address this listener is bound to. */
  Option<SocketAddr> local_addr() const {
    if (!is_open()) return none;
    xSocket sock = xTcpListenerSocket(m_impl->listener);
    if (!sock) return none;
    return sockname(xSocketFd(sock));
  }

private:
  using Accepted = Pair<TcpStream, SocketAddr>;
  friend Stream<io::Result<Accepted>> incoming(TcpListener &&listener);

  struct AcceptAdapter;

  // Both the C callback and the scheduler borrow this stable address.
  struct Impl : xpp::_::LoopTask {
    explicit Impl(xEventLoop owner) : loop(owner) {
      cancel = [](LoopTask *task) { static_cast<Impl *>(task)->close(); };
    }
    ~Impl() {
      close();
    }

    void close() {
      if (!listener) return;
      xListDel(this);
      const bool rebind = loop != xEventLoopCurrent();
      if (rebind) xEventLoopEnter(loop);
      xTcpListenerDestroy(listener);
      if (rebind) xEventLoopLeave();
      listener = nullptr;
      if (pending) {
        pending->owner = nullptr;
        pending->resolver.reject(AsyncError::Cancelled);
        pending = nullptr;
      }
    }

    xEventLoop     loop;
    xTcpListener   listener = nullptr;
    AcceptAdapter *pending  = nullptr;
  };

  // Only the outstanding operation arms the listener. Either side can go
  // away first, including when a timeout wins a race against accept().
  struct AcceptAdapter {
    AcceptAdapter(PromiseResolver<io::Result<Accepted>> result, Impl &impl)
        : resolver(std::move(result)) {
      auto rc = xTcpListenerSetCallback(impl.listener, on_accept, &impl);
      if (rc != xErrno_Ok) {
        resolver.resolve(io::Result<Accepted>(err, io::Error::from_xerrno(rc)));
        return;
      }
      owner        = &impl;
      impl.pending = this;
    }

    ~AcceptAdapter() {
      if (owner) disarm();
    }

    void disarm() {
      auto *impl        = owner;
      owner             = nullptr;
      impl->pending     = nullptr;
      const bool rebind = impl->loop != xEventLoopCurrent();
      if (rebind) xEventLoopEnter(impl->loop);
      if (xTcpListenerSetCallback(impl->listener, nullptr, nullptr) != xErrno_Ok) impl->close();
      if (rebind) xEventLoopLeave();
    }

    Impl                                 *owner = nullptr;
    PromiseResolver<io::Result<Accepted>> resolver;
  };

  Own<Impl> m_impl;
  explicit TcpListener(Own<Impl> impl) : m_impl(std::move(impl)) {}

  static void on_accept(xTcpListener, xTcpConn conn, const struct sockaddr *sa, socklen_t slen,
                        void *arg) {
    auto *accept = static_cast<Impl *>(arg)->pending;
    accept->disarm();
    auto &resolver = accept->resolver;
    XPP_TRY {
      auto stream = TcpStream::adopt(conn);
      if (stream.is_err()) {
        resolver.resolve(io::Result<Accepted>(err, stream.unwrap_err()));
        return;
      }
      auto addr = SocketAddr::from_sockaddr(sa, slen);
      if (!addr) {
        resolver.resolve(io::Result<Accepted>(err, io::Error::from_errno(EAFNOSUPPORT)));
        return;
      }
      resolver.resolve(io::Result<Accepted>(
        ok, xpp::make_pair(std::move(stream).unwrap(), std::move(addr).unwrap())));
    }
    XPP_CATCH(...) {
      resolver.reject(xpp::_::current_failure());
    }
  }
};

/**
 * @brief Consume an idle listener and accept one connection per pull.
 *
 * Construct and drive the stream on the listener's loop. An accept error
 * is delivered once, followed by EOF. Dropping a pending next() pauses
 * acceptance or preserves the connection already delivered by the callback.
 */
inline Stream<io::Result<Pair<TcpStream, SocketAddr>>> incoming(TcpListener &&listener) {
  using Item = io::Result<TcpListener::Accepted>;
  if (listener.is_open()) {
    if (listener.m_impl->loop != xEventLoopCurrent())
      XPP_THROW_AS(std::logic_error, "incoming requires the listener's event loop");
    if (listener.m_impl->pending)
      XPP_THROW_AS(std::logic_error, "finish the pending accept before calling incoming");
  }

  struct Incoming final : xpp::_::StreamSource<Item> {
    explicit Incoming(TcpListener &&input) : listener(std::move(input)) {
      if (listener.is_open()) owner = xpp::_::LoopState::get(listener.m_impl->loop);
    }

    xpp::_::StreamStep<Item> poll_next(const PromiseContext &cx,
                                       xpp::_::StreamBudget &budget) override {
      if (finished) return Option<Item>(none);
      if (auto *loop = owner.as_deref()) {
        if (loop->stopping()) return cx.cancel();
        if (!cx.require_loop(listener.m_impl->loop)) return none;
      }
      if (!budget.allow(cx)) return none;
      if (!pending) pending = xpp::_::_extract_node(listener.accept());
      auto result = pending->poll(cx);
      if (!result) return none;
      pending.reset();
      budget.consumed(cx);
      if (result.unwrap().is_err()) {
        listener = TcpListener();
        finished = true;
      }
      return xpp::_::StreamStep<Item>(std::move(result));
    }

    void detach() noexcept override {
      // on_accept disarms before publishing. Once disarmed, the promise
      // owns a connection that cannot be put back in the kernel backlog.
      if (listener.is_open() && listener.m_impl->pending) pending.reset();
    }

    TcpListener                  listener;
    Option<xpp::_::LoopRef>      owner;
    xpp::_::OwnPromiseNode<Item> pending;
    bool                         finished = false;
  };
  return xpp::_::make_stream<Item, Incoming>(std::move(listener));
}

inline Promise<io::Result<TcpStream>> TcpStream::connect_host(const char *host, uint16_t port,
                                                              Option<const TlsContext &> tls) {
  using Result   = io::Result<TcpStream>;
  using Resolver = PromiseResolver<Result>;
  xTcpConnectConf conf{};
  if (tls.is_some()) {
    conf.tls_ctx = tls.unwrap().raw();
    if (!conf.tls_ctx)
      return xpp::resolve(Result(xpp::err, io::Error::from_kind(io::ErrorKind::InvalidInput)));
  }
  auto loop = xEventLoopCurrent();
  if (!loop) return xpp::resolve(Result(xpp::err, io::Error::from_xerrno(xErrno_InvalidContext)));
  const auto &owner = xpp::_::LoopState::get(loop);
  if (owner->stopping())
    return xpp::resolve(Result(xpp::err, io::Error::from_xerrno(xErrno_Cancelled)));

  // Reserve the promise first, then transfer resolver ownership only when
  // xTcpConnectManaged accepts submission. On a synchronous error the
  // caller resolves the original promise and reclaims the resolver.
  auto pair     = xpp::_::manual_promise<Result>(&owner);
  auto complete = [](xTcpConn conn, xErrno err, void *arg) {
    const int     os_error = err == xErrno_SysError ? errno : 0;
    Own<Resolver> resolver(static_cast<Resolver *>(arg));
    if (!resolver->is_pending()) {
      xTcpConnClose(conn);
      return;
    }
    XPP_TRY {
      if (conn)
        resolver->resolve(TcpStream::adopt(conn));
      else
        resolver->resolve(Result(xpp::err, os_error ? io::Error::from_errno(os_error)
                                                    : io::Error::from_xerrno(err)));
    }
    XPP_CATCH(...) {
      resolver->reject(xpp::_::current_failure());
    }
  };
  auto cancel = [](void *arg) {
    Own<Resolver> resolver(static_cast<Resolver *>(arg));
    resolver->reject(AsyncError::Cancelled);
  };
  Own<Resolver> resolver(new (std::nothrow) Resolver(std::move(pair.second)));
  if (!resolver) {
    pair.second.resolve(Result(xpp::err, io::Error::from_xerrno(xErrno_NoMemory)));
    return std::move(pair.first);
  }
  auto          err = xTcpConnectManaged(host, port, &conf, complete, cancel, resolver.get());
  if (err == xErrno_Ok)
    resolver.release();
  else
    resolver->resolve(Result(xpp::err, io::Error::from_xerrno(err)));
  return std::move(pair.first);
}

inline Promise<io::Result<TcpStream>> TcpStream::connect(const char                *addr,
                                                         Option<const TlsContext &> tls) {
  if (!addr || *addr == '\0') {
    return xpp::resolve(
      io::Result<TcpStream>(xpp::err, io::Error::from_kind(io::ErrorKind::InvalidInput)));
  }

  auto parsed = SocketAddr::parse(addr);
  if (parsed.is_ok()) {
    return connect(parsed.unwrap(), tls);
  }

  auto hp_r = parse_host_port(addr);
  if (hp_r.is_err()) {
    return xpp::resolve(io::Result<TcpStream>(xpp::err, hp_r.unwrap_err()));
  }
  const auto &hp = hp_r.unwrap();
  return connect_host(hp.first.c_str(), hp.second, tls);
}

inline Promise<io::Result<TcpStream>> TcpStream::connect(SocketAddr                 addr,
                                                         Option<const TlsContext &> tls) {
  _::IpText   text;
  const char *ip = _::format_ip(text, addr.ip());
  return connect_host(ip, addr.port(), tls);
}

} // namespace net
} // namespace xpp

#endif // XPP_NET_TCP_H
