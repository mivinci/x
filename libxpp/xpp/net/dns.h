/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * dns.h - xpp::net::lookup_host: async DNS resolution.
 *
 * The loop retains the resolver until completion or cancellation.
 * The returned promise can be dropped independently of the loop.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_NET_DNS_H
#define XPP_NET_DNS_H

#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <xpp/arc.h>
#include <xpp/io/error.h>
#include <xpp/net/addr.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/vec.h>

#include <x/net/dns.h>

namespace xpp {
namespace net {

/** @brief A hostname/port pair: (hostname, port_number). */
using HostPort = std::pair<std::string, uint16_t>;

/**
 * @brief Parse a "hostname:port" string.
 *
 * Callers should try SocketAddr::parse() first (for literal IPs).
 * If that fails, this splits on the last ':' and validates the port.
 *
 * Returns Err(InvalidInput) on bad format or port range.
 */
inline io::Result<HostPort> parse_host_port(const char *addr) {
  if (!addr || *addr == '\0') {
    return io::Result<HostPort>(xpp::err, io::Error::from_kind(io::ErrorKind::InvalidInput));
  }
  const char *colon = std::strrchr(addr, ':');
  if (!colon || colon == addr || !colon[1]) {
    return io::Result<HostPort>(xpp::err, io::Error::from_kind(io::ErrorKind::InvalidInput));
  }
  std::string host(addr, static_cast<size_t>(colon - addr));
  const char *port_str = colon + 1;
  for (const char *digit = port_str; *digit; ++digit) {
    if (*digit < '0' || *digit > '9')
      return io::Result<HostPort>(xpp::err, io::Error::from_kind(io::ErrorKind::InvalidInput));
  }
  long port = std::strtol(port_str, nullptr, 10);
  if (port > 65535) {
    return io::Result<HostPort>(xpp::err, io::Error::from_kind(io::ErrorKind::InvalidInput));
  }
  return io::Result<HostPort>(xpp::ok,
                              std::make_pair(std::move(host), static_cast<uint16_t>(port)));
}

/**
 * @brief Async DNS resolution.
 *
 * @param hostname Hostname to resolve.
 * @return Promise resolving to a vector of SocketAddr (empty on error).
 */
Promise<Vec<SocketAddr>> lookup_host(const char *hostname);

/* ── Internal adapter ─────────────────────────────────────────────── */

namespace _ {

class LookupHostAdapter {
  struct Request {
    explicit Request(PromiseResolver<Vec<SocketAddr>> r) : resolver(std::move(r)) {}

    PromiseResolver<Vec<SocketAddr>> resolver;
    std::mutex                       mutex;
    xDnsQuery                        query = nullptr;
    Option<Arc<Request>>             pending;
  };

public:
  LookupHostAdapter(PromiseResolver<Vec<SocketAddr>> r, const char *hostname)
      : m_request(Arc<Request>::make(std::move(r))) {
    m_request->pending = m_request;
    m_request->query =
      xDnsResolveManaged(hostname, nullptr, nullptr, on_resolve, on_cancel, m_request.get());
    if (!m_request->query) on_cancel(m_request.get());
  }

  ~LookupHostAdapter() {
    // A different loop cannot cancel this request. In that case the
    // original loop still owns pending and the resolver is weak.
    std::lock_guard<std::mutex> lock(m_request->mutex);
    if (m_request->query) xDnsCancel(m_request->query);
  }

  LookupHostAdapter(const LookupHostAdapter &)            = delete;
  LookupHostAdapter &operator=(const LookupHostAdapter &) = delete;

private:
  static void on_cancel(void *arg) {
    on_resolve(nullptr, arg);
  }

  static void on_resolve(xDnsResult *result, void *arg) {
    auto request = static_cast<Request *>(arg)->pending.take();
    {
      // Retire the borrowed handle before the C dispatcher frees it.
      std::lock_guard<std::mutex> lock(request->mutex);
      request->query = nullptr;
    }
    std::unique_ptr<xDnsResult, decltype(&xDnsResultFree)> owned(result, xDnsResultFree);
    if (!request->resolver.is_pending()) return;
    try {
      Vec<SocketAddr> addrs;
      if (result && result->error == xErrno_Ok) {
        for (auto *a = result->addrs; a; a = a->next) {
          auto sa =
            SocketAddr::from_sockaddr(reinterpret_cast<struct sockaddr *>(&a->addr), a->addrlen);
          if (sa.is_some()) addrs.push(std::move(sa).unwrap());
        }
      }
      request->resolver.resolve(std::move(addrs));
    } catch (...) {
      request->resolver.reject(std::current_exception());
    }
  }

  Arc<Request> m_request;
};

} // namespace _

/* ── Implementation ───────────────────────────────────────────────── */

inline Promise<Vec<SocketAddr>> lookup_host(const char *hostname) {
  return xpp::_::adapt_on_loop<Vec<SocketAddr>, _::LookupHostAdapter>(hostname);
}

namespace _ {

// getaddrinfo() without a service returns port zero. Pass the caller's
// port to every candidate, including fallback addresses.
inline Promise<Vec<SocketAddr>> lookup_host_port(const HostPort &host) {
  const uint16_t port = host.second;
  return lookup_host(host.first.c_str()).then([port](Vec<SocketAddr> addrs) {
    for (auto &addr : addrs) {
      if (addr.is_ipv4())
        addr.as_v4().set_port(port);
      else
        addr.as_v6().set_port(port);
    }
    return addrs;
  });
}

} // namespace _

} // namespace net
} // namespace xpp

#endif // XPP_NET_DNS_H
