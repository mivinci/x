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
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>

#include <xpp/io/async_fd.h>
#include <xpp/io/error.h>
#include <xpp/net/addr.h>
#include <xpp/net/dns.h>
#include <xpp/net/tls.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/stream/core.h>

#include <x/base/error.h>
#include <x/base/event.h>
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
 * Wraps xTcpConn. I/O via AsyncFd (non-blocking, event-driven).
 * Destructor closes the connection.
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
    auto conn = connection();
    return m_async.perform(xEvent_Read, buf, len, [conn](int, void *data, size_t size) {
      return io::_::fd_result(xTcpConnRecv(conn, data, size));
    });
  }

  /** @brief Write through the active transport, waiting for readiness on EAGAIN. */
  Promise<io::Result<size_t>> write(const void *buf, size_t len) {
    auto conn = connection();
    return m_async.perform(xEvent_Write, buf, len, [conn](int, const void *data, size_t size) {
      return io::_::fd_result(xTcpConnSend(conn, static_cast<const char *>(data), size));
    });
  }

  /** @brief Synchronous non-blocking read. Returns -1 with errno=EAGAIN if no data. */
  ssize_t try_read(void *buf, size_t len) {
    auto conn = connection();
    if (!conn) {
      errno = EBADF;
      return -1;
    }
    return xTcpConnRecv(conn, buf, len);
  }

  /** @brief Synchronous non-blocking write. Returns -1 with errno=EAGAIN if buffer full. */
  ssize_t try_write(const void *buf, size_t len) {
    auto conn = connection();
    if (!conn) {
      errno = EBADF;
      return -1;
    }
    return xTcpConnSend(conn, static_cast<const char *>(buf), len);
  }

  /** @brief Wait for readability (forward to AsyncFd). */
  Promise<io::Result<void>> readable() {
    return m_async.readable();
  }

  /** @brief Wait for writability (forward to AsyncFd). */
  Promise<io::Result<void>> writable() {
    return m_async.writable();
  }

  /** @brief Peek at plain TCP bytes. TLS transports have no peek operation. */
  Promise<io::Result<size_t>> peek(void *buf, size_t len) {
    auto conn = connection();
    return m_async.perform(xEvent_Read, buf, len, [conn](int fd, void *data, size_t size) {
      auto *transport = xTcpConnTransport(conn);
      if (transport && transport->handshake)
        return io::Result<size_t>(err, io::Error::from_errno(EOPNOTSUPP));
      return io::_::fd_result(::recv(fd, data, size, MSG_PEEK));
    });
  }

  /** @brief Get and clear the pending socket error (SO_ERROR). Returns 0 if no error. */
  int take_error() {
    if (m_async.is_closed()) return -1;
    int       err = 0;
    socklen_t len = sizeof(err);
    getsockopt(m_async.fd(), SOL_SOCKET, SO_ERROR, &err, &len);
    return err;
  }

  /** @brief Get TCP_NODELAY. */
  io::Result<bool> nodelay() const {
    if (m_async.is_closed())
      return io::Result<bool>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    int       val = 0;
    socklen_t len = sizeof(val);
    if (getsockopt(m_async.fd(), IPPROTO_TCP, TCP_NODELAY, &val, &len) != 0)
      return io::Result<bool>(xpp::err, io::Error::from_errno(errno));
    return io::Result<bool>(xpp::ok, val != 0);
  }

  /** @brief Set TCP_NODELAY. Returns Ok(true) on success. */
  io::Result<bool> set_nodelay(bool enable) {
    if (m_async.is_closed())
      return io::Result<bool>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    int val = enable ? 1 : 0;
    if (setsockopt(m_async.fd(), IPPROTO_TCP, TCP_NODELAY, &val, sizeof(val)) != 0)
      return io::Result<bool>(xpp::err, io::Error::from_errno(errno));
    return io::Result<bool>(xpp::ok, true);
  }

  /** @brief Get IP_TTL. */
  io::Result<uint32_t> ttl() const {
    if (m_async.is_closed())
      return io::Result<uint32_t>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    uint32_t  val = 0;
    socklen_t len = sizeof(val);
    if (getsockopt(m_async.fd(), IPPROTO_IP, IP_TTL, &val, &len) != 0)
      return io::Result<uint32_t>(xpp::err, io::Error::from_errno(errno));
    return io::Result<uint32_t>(xpp::ok, val);
  }

  /** @brief Set IP_TTL. Returns Ok(true) on success. */
  io::Result<bool> set_ttl(uint32_t ttl) {
    if (m_async.is_closed())
      return io::Result<bool>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    if (setsockopt(m_async.fd(), IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl)) != 0)
      return io::Result<bool>(xpp::err, io::Error::from_errno(errno));
    return io::Result<bool>(xpp::ok, true);
  }

  /** @brief Get SO_LINGER seconds, or -1 if disabled. */
  io::Result<int32_t> linger() const {
    if (m_async.is_closed())
      return io::Result<int32_t>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    struct linger lng = {};
    socklen_t     len = sizeof(lng);
    if (getsockopt(m_async.fd(), SOL_SOCKET, SO_LINGER, &lng, &len) != 0)
      return io::Result<int32_t>(xpp::err, io::Error::from_errno(errno));
    return io::Result<int32_t>(xpp::ok, lng.l_onoff ? lng.l_linger : -1);
  }

  /** @brief Set SO_LINGER seconds. Pass -1 to disable. */
  io::Result<bool> set_linger(int32_t seconds) {
    if (m_async.is_closed())
      return io::Result<bool>(xpp::err, io::Error::from_kind(io::ErrorKind::Other));
    struct linger lng;
    lng.l_onoff  = seconds >= 0 ? 1 : 0;
    lng.l_linger = seconds >= 0 ? seconds : 0;
    if (setsockopt(m_async.fd(), SOL_SOCKET, SO_LINGER, &lng, sizeof(lng)) != 0)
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
    if (!is_open()) return none;
    return peername(m_async.fd());
  }

  /** @brief Get local address. */
  Option<SocketAddr> local_addr() const {
    if (!is_open()) return none;
    return sockname(m_async.fd());
  }

private:
  friend class TcpListener;
  friend struct io::_::LengthDelimited;

  io::AsyncFd m_async{-1};

  io::_::AsyncFdState *state() const {
    return m_async.m_state ? m_async.m_state.get() : nullptr;
  }

  xTcpConn connection() const {
    return is_open() ? state()->resource() : nullptr;
  }

  static Promise<io::Result<TcpStream>> connect_host(const char *host, uint16_t port,
                                                     Option<const TlsContext &> tls);

  static io::Result<TcpStream> adopt(xTcpConn conn) {
    TcpStream stream(conn);
    auto      rc = stream.m_async.m_state->registration_error;
    if (rc != xErrno_Ok) return err(io::Error::from_xerrno(rc));
    return ok(std::move(stream));
  }

  explicit TcpStream(xTcpConn conn)
      : m_async(xTcpConnSocket(conn), io::_::AsyncFdState::SocketOwner(conn, {xTcpConnClose})) {}
};

/* ── TcpListener ──────────────────────────────────────────────────── */

/**
 * @brief Move-only IPv4 listener with one outstanding accept.
 *
 * Moves preserve the pending accept. Dropping the accept pauses the listener
 * until the next call. Destroying the listener or closing its owner loop
 * cancels the request. A second pending accept rejects with std::logic_error.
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
    Own<Impl>   impl(new Impl(loop));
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
  Promise<io::Result<std::pair<TcpStream, SocketAddr>>> accept() {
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
  using Accepted = std::pair<TcpStream, SocketAddr>;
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
        pending->resolver.reject(std::make_exception_ptr(TaskCancelled()));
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
    try {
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
        ok, std::make_pair(std::move(stream).unwrap(), std::move(addr).unwrap())));
    } catch (...) {
      resolver.reject(std::current_exception());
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
inline Stream<io::Result<std::pair<TcpStream, SocketAddr>>> incoming(TcpListener &&listener) {
  using Item = io::Result<TcpListener::Accepted>;
  if (listener.is_open()) {
    if (listener.m_impl->loop != xEventLoopCurrent())
      throw std::logic_error("incoming requires the listener's event loop");
    if (listener.m_impl->pending)
      throw std::logic_error("finish the pending accept before calling incoming");
  }

  struct Incoming final : xpp::_::StreamSource<Item> {
    explicit Incoming(TcpListener &&input) : listener(std::move(input)) {
      if (listener.is_open()) owner = xpp::_::LoopState::get(listener.m_impl->loop);
    }

    xpp::_::StreamStep<Item> poll_next(const PromiseContext &cx,
                                       xpp::_::StreamBudget &budget) override {
      if (finished) return Option<Item>(none);
      if (auto *loop = owner.as_deref()) {
        if (loop->stopping()) throw TaskCancelled();
        if (!cx.require_loop(listener.m_impl->loop)) return none;
      }
      if (!budget.allow(cx)) return none;
      if (!pending) pending = xpp::_::_extract_node(listener.accept());
      auto result = pending->poll(cx);
      if (!result) return none;
      pending.reset();
      budget.consumed();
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
    try {
      if (conn)
        resolver->resolve(TcpStream::adopt(conn));
      else
        resolver->resolve(Result(xpp::err, os_error ? io::Error::from_errno(os_error)
                                                    : io::Error::from_xerrno(err)));
    } catch (...) {
      resolver->reject(std::current_exception());
    }
  };
  auto cancel = [](void *arg) {
    Own<Resolver> resolver(static_cast<Resolver *>(arg));
    resolver->reject(std::make_exception_ptr(TaskCancelled()));
  };
  Own<Resolver> resolver(new Resolver(std::move(pair.second)));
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
