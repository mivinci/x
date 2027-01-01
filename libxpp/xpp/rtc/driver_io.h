/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RTC_DRIVER_IO_H
#define XPP_RTC_DRIVER_IO_H

#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/option.h>
#include <xpp/rtc/types.h>
#include <xpp/vec.h>

#include <x/base/event.h>
#include <x/base/net_io.h>
#include <x/base/socket.h>
#include <x/net/dns.h>
#include <x/net/tcp.h>
#include <x/net/tls.h>
#include <x/net/transport.h>

namespace xpp {
namespace rtc {
namespace _ {

struct Server {
  IceUrl  url;
  CString host;
  size_t  index;
};

inline Result<Vec<Server>> servers(const IceOptions &options) {
  Vec<Server> result;
  bool        relay = false;
  for (size_t i = 0; i < options.servers.len(); ++i) {
    const auto &entry = options.servers[i];
    if (entry.urls.empty() || entry.username.empty() != entry.password.empty() ||
        !fits(entry.username, XRTC_ICE_CREDENTIAL_MAX) ||
        !fits(entry.password, XRTC_ICE_CREDENTIAL_MAX))
      return err(error(ErrorKind::InvalidArgument));
    for (const auto &text : entry.urls) {
      auto parsed = parse_ice_url(text);
      if (!parsed) return err(parsed.unwrap_err());
      auto url = std::move(parsed).unwrap();
      if (url.scheme == IceUrl::Scheme::Turn) {
        if (entry.username.empty()) return err(error(ErrorKind::InvalidArgument));
        relay = true;
        if (options.policy == IcePolicy::DirectOnly) continue;
      } else if (options.policy == IcePolicy::RelayOnly) {
        continue;
      }
#if !defined(X_HAS_OPENSSL) && !defined(X_HAS_MBEDTLS)
      if (url.tls) return err(from_xerrno(xErrno_NotSupported));
#endif
      auto name = CString::from_string(url.host);
      if (!name) return err(error(ErrorKind::InvalidArgument));
      if (!result.try_push(Server{std::move(url), std::move(name).unwrap(), i}))
        return err(error(ErrorKind::NoMemory));
    }
  }
  if (!relay && options.policy == IcePolicy::RelayOnly)
    return err(error(ErrorKind::InvalidArgument));
  return ok(std::move(result));
}

// sin6_scope_id is in host byte order on the socket boundary.
inline xRtcAddress read_address(const sockaddr *sa, socklen_t len) {
  xRtcAddress out = {};
  if (sa->sa_family == AF_INET && len >= sizeof(sockaddr_in)) {
    auto *addr = reinterpret_cast<const sockaddr_in *>(sa);
    out.family = 4;
    out.port   = ntohs(addr->sin_port);
    std::memcpy(out.ip, &addr->sin_addr, 4);
  } else if (sa->sa_family == AF_INET6 && len >= sizeof(sockaddr_in6)) {
    auto *addr = reinterpret_cast<const sockaddr_in6 *>(sa);
    out.family = 6;
    out.port   = ntohs(addr->sin6_port);
    out.scope  = addr->sin6_scope_id;
    std::memcpy(out.ip, &addr->sin6_addr, 16);
  }
  return out;
}

inline socklen_t write_address(const xRtcAddress &address, sockaddr_storage &storage) {
  socklen_t len;
  socket_address(address).to_sockaddr(&storage, &len);
  if (address.family == 6)
    reinterpret_cast<sockaddr_in6 *>(&storage)->sin6_scope_id = address.scope;
  return len;
}

inline bool is_loopback(const xRtcAddress &address) {
  static const uint8_t localhost[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
  return address.family == 4 ? address.ip[0] == 127 : std::memcmp(address.ip, localhost, 16) == 0;
}

// One loop-owned request per interface scan or URL. The callback owns a
// separate reference: xDnsCancel and xWorkCancel can finish after shutdown.
struct GatherRequest {
  GatherRequest(const Server *server, void (*wake)(void *), void *arg)
      : server(server), wake(wake), arg(arg) {}
  ~GatherRequest() {
    if (interfaces) freeifaddrs(interfaces);
    xDnsResultFree(addresses);
    xTcpConnClose(connection);
  }

  void start(const Arc<GatherRequest> &self, const IceOptions &options) {
    pending = self;
    if (!server) {
      scan = xWorkSubmit(nullptr, enumerate, scanned, scan_cancelled, this);
      if (!scan) finish(xErrno_SysError);
    } else if (server->url.stream) {
      const auto &entry = options.servers[server->index];
      xTlsConf    tls   = {};
      if (!entry.ca_file.empty()) tls.ca = entry.ca_file.c_str();
      xTcpConnectConf config = {};
      config.nodelay         = 1;
      config.timeout_ms =
        options.gather_timeout_ms > INT_MAX ? INT_MAX : static_cast<int>(options.gather_timeout_ms);
      if (server->url.tls) config.tls = &tls;
      // xnet resolves and verifies the original host, including numeric IPs.
      auto rc = xTcpConnectStart(server->host.c_str(), server->url.port, &config, connected,
                                 cancelled, this, &connect);
      if (rc) finish(rc);
    } else {
      char port[6];
      std::snprintf(port, sizeof(port), "%u", static_cast<unsigned>(server->url.port));
      addrinfo hints    = {};
      hints.ai_family   = options.enable_ipv6 ? AF_UNSPEC : AF_INET;
      hints.ai_socktype = SOCK_DGRAM;
      dns = xDnsResolveManaged(server->host.c_str(), port, &hints, resolved, cancelled, this);
      if (!dns) finish(xErrno_SysError);
    }
  }

  void cancel() {
    arg = nullptr;
    if (!pending) return;
    if (scan) xWorkCancel(scan);
    if (dns) xDnsCancel(dns);
    if (connect) xTcpConnectCancel(connect);
  }

  const Server *server;
  ifaddrs      *interfaces = nullptr;
  xDnsResult   *addresses  = nullptr;
  xTcpConn      connection = nullptr;
  xErrno        status     = xErrno_Pending;

private:
  static void *enumerate(void *) {
    ifaddrs *list = nullptr;
    return getifaddrs(&list) == 0 ? list : nullptr;
  }
  static void scanned(void *arg, void *list) {
    auto &job      = *static_cast<GatherRequest *>(arg);
    job.interfaces = static_cast<ifaddrs *>(list);
    job.finish(list ? xErrno_Ok : xErrno_SysError);
  }
  static void scan_cancelled(void *arg, void *list) {
    if (list) freeifaddrs(static_cast<ifaddrs *>(list));
    cancelled(arg);
  }
  static void cancelled(void *arg) {
    static_cast<GatherRequest *>(arg)->finish(xErrno_Cancelled);
  }
  static void resolved(xDnsResult *result, void *arg) {
    auto &job     = *static_cast<GatherRequest *>(arg);
    job.addresses = result;
    job.finish(result ? result->error : xErrno_NoMemory);
  }
  static void connected(xTcpConn conn, xErrno rc, void *arg) {
    auto &job      = *static_cast<GatherRequest *>(arg);
    job.connection = conn;
    job.finish(rc);
  }

  void finish(xErrno rc) {
    if (!pending) return;
    auto keep = pending.take();
    status    = rc;
    if (arg && rc != xErrno_Cancelled) wake(arg);
  }

  void (*wake)(void *);
  void                      *arg;
  Option<Arc<GatherRequest>> pending;
  xWork                      scan    = nullptr;
  xDnsQuery                  dns     = nullptr;
  xTcpConnectOp              connect = nullptr;
};

inline bool would_block() {
  return errno == EAGAIN || errno == EWOULDBLOCK;
}

// A logical endpoint owns either a UDP socket or a connected TURN stream.
// The stream owns its socket. A partial send retains exactly one entire
// frame and uses the same buffer and offset for each TLS retry.
struct Endpoint {
  Endpoint(uint64_t generation, uint32_t id) : generation(generation), id(id) {}
  ~Endpoint() {
    if (connection)
      xTcpConnClose(connection);
    else
      xSocketDestroy(socket);
  }
  Endpoint(const Endpoint &)            = delete;
  Endpoint &operator=(const Endpoint &) = delete;

  bool bind_udp(xRtcAddress local, xSocketFunc callback, void *arg) {
    sockaddr_storage storage;
    local.port = 0;
    auto  len  = write_address(local, storage);
    auto *addr = reinterpret_cast<sockaddr *>(&storage);
    socket     = xSocketCreate(addr->sa_family, SOCK_DGRAM, 0, xEvent_Read, callback, arg);
    if (!socket) return false;
    auto fd = xSocketFd(socket);
    if (xNetBind(fd, addr, len) < 0) return false;
    len = sizeof(storage);
    if (xNetGetSockName(fd, addr, &len) < 0) return false;
    address = read_address(addr, len);
    return address.port != 0;
  }

  bool adopt(xTcpConn conn, xSocketFunc callback, void *arg) {
    connection = conn;
    socket     = xTcpConnSocket(conn);
    int fd     = xSocketFd(socket);
#ifdef SO_NOSIGPIPE
    int enabled = 1;
    if (xNetSetSockOpt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled))) return false;
#endif
    sockaddr_storage storage;
    auto            *addr = reinterpret_cast<sockaddr *>(&storage);
    socklen_t        len  = sizeof(storage);
    if (xNetGetPeerName(fd, addr, &len) != 0) return false;
    address = read_address(addr, len);
    ready   = xEvent_Read;
    return valid_address(address) && !xSocketSetCallback(socket, callback, arg) && arm();
  }

  bool arm() {
    xEventMask mask = read_mask | write_mask;
    return mask == xSocketMask(socket) || xSocketSetMask(socket, mask) == xErrno_Ok;
  }

  xErrno submit(const xRtcIceWrite &packet) {
    if (failed) return xErrno_SysError;
    if (!connection) {
      sockaddr_storage storage;
      auto             len = write_address(packet.destination, storage);
      ssize_t          n;
      do {
        n = xSocketSendTo(socket, packet.data, packet.size, reinterpret_cast<sockaddr *>(&storage),
                          len);
      } while (n < 0 && errno == EINTR);
      if (n >= 0) return static_cast<size_t>(n) == packet.size ? xErrno_Ok : xErrno_SysError;
      if (!would_block()) return xErrno_SysError;
      blocked    = true;
      write_mask = xEvent_Write;
      if (!arm()) failed = true;
      return failed ? xErrno_SysError : xErrno_Again;
    }
    if (!output.empty()) {
      blocked = true;
      return xErrno_Again;
    }
    if (!output.try_extend_from_slice({packet.data, packet.size})) return xErrno_NoMemory;
    if (!flush()) {
      failed = true;
      return xErrno_SysError;
    }
    return xErrno_Ok;
  }

  bool flush() {
    while (sent < output.len()) {
      const auto  *data = reinterpret_cast<const char *>(output.data() + sent);
      const size_t size = output.len() - sent;
      ssize_t      n;
      do {
#ifdef MSG_NOSIGNAL
        if (!xTcpConnTransport(connection)->handshake)
          n = xNetSend(xSocketFd(socket), data, size, MSG_NOSIGNAL);
        else
#endif
          n = xTcpConnSend(connection, data, size);
      } while (n < 0 && errno == EINTR);
      if (n < 0 && would_block()) {
        write_mask = want(xEvent_Write);
        return arm();
      }
      if (n <= 0) return false;
      sent += static_cast<size_t>(n);
    }
    sent = 0;
    output.clear();
    write_mask = 0;
    return arm();
  }

  // After TURN releases the endpoint, finish any accepted bytes and send
  // FIN. Keep the read half alive for a final Refresh response or TLS alert.
  // Closing with unread input can reset TCP before the server sees the release.
  bool drain_stream(uint8_t *buffer, size_t capacity) {
    if (write_mask) {
      read_mask = 0;
      return arm();
    }
    if (connection) {
      socket = xTcpConnTakeSocket(connection);
      xTcpConnClose(connection);
      connection = nullptr;
      read_mask  = xEvent_Read;
      if (xNetShutdown(xSocketFd(socket), SHUT_WR) || !arm()) return false;
    }
    // The protocol has detached. Bound even a continuously readable peer.
    for (unsigned i = 0; i < 16; ++i) {
      ssize_t n;
      do {
        n = xNetRecv(xSocketFd(socket), buffer, capacity, 0);
      } while (n < 0 && errno == EINTR);
      if (n <= 0) return n < 0 && would_block();
    }
    return false;
  }

  xErrno receive(uint8_t *buffer, size_t capacity, xRtcAddress &source, size_t &size) {
    sockaddr_storage storage;
    socklen_t        len  = sizeof(storage);
    auto            *addr = reinterpret_cast<sockaddr *>(&storage);
    ssize_t          n;
    do {
      n = connection ? xTcpConnRecv(connection, buffer, capacity)
                     : xSocketRecvFrom(socket, buffer, capacity, addr, &len);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && would_block()) {
      read_mask = want(xEvent_Read);
      return arm() ? xErrno_Again : xErrno_SysError;
    }
    if (n < 0 || (connection && !n)) return xErrno_SysError;
    source    = connection ? address : read_address(addr, len);
    size      = static_cast<size_t>(n);
    read_mask = xEvent_Read;
    return xErrno_Ok;
  }

  const uint64_t generation;
  const uint32_t id;
  xRtcAddress    address    = {};
  xSocket        socket     = nullptr;
  xTcpConn       connection = nullptr;
  xEventMask     ready      = 0;
  xEventMask     read_mask  = xEvent_Read;
  xEventMask     write_mask = 0;
  bool           relay      = false;
  uint64_t       drain_by   = 0;
  bool           blocked    = false;
  bool           failed     = false;

private:
  xEventMask want(xEventMask direction) const {
    if (connection) {
      int next = xTransportWant(xTcpConnTransport(connection));
      if (next == xTransportResult_WantRead) return xEvent_Read;
      if (next == xTransportResult_WantWrite) return xEvent_Write;
    }
    return direction;
  }

  Vec<uint8_t> output;
  size_t       sent = 0;
};

} // namespace _

} // namespace rtc
} // namespace xpp

#endif // XPP_RTC_DRIVER_IO_H
