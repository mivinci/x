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

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/compiler.h>
#include <xpp/handle.h>
#include <xpp/io/error.h>
#include <xpp/net/addr.h>
#include <xpp/option.h>
#include <xpp/pair.h>
#include <xpp/promise.h>
#include <xpp/promise/error.h>
#include <xpp/result.h>
#include <xpp/sys/mutex.h>
#include <xpp/vec.h>

#include <x/net/dns.h>

namespace xpp {
namespace net {

/** @brief Own the original hostname bytes and their terminator alongside the port. */
using HostPort = Pair<CString, uint16_t>;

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
  auto port = _::parse_port(colon + 1, std::strlen(colon + 1), true);
  if (port.is_err()) {
    return io::Result<HostPort>(xpp::err, io::Error::from_kind(io::ErrorKind::InvalidInput));
  }
  // strrchr found the separator before the terminator, so the prefix is NUL-free.
  auto host = CString::from_bytes(addr, static_cast<size_t>(colon - addr));
  return ok(HostPort{std::move(host).unwrap(), port.unwrap()});
}

/**
 * @brief Async DNS resolution.
 *
 * @param hostname NUL-terminated hostname. The resolver copies it during submission.
 * @return A nonempty list of addresses with port zero, or the lookup error.
 */
Promise<io::Result<Vec<SocketAddr>>> lookup_host(const char *hostname);

/* ── Internal adapter ─────────────────────────────────────────────── */

namespace _ {

class LookupHostAdapter {
  using Lookup = io::Result<Vec<SocketAddr>>;

  struct FreeResult {
    void deallocate(void *ptr, Layout) const noexcept {
      xDnsResultFree(static_cast<xDnsResult *>(ptr));
    }
  };

  struct Request {
    explicit Request(PromiseResolver<Lookup> r) : resolver(std::move(r)) {}

    PromiseResolver<Lookup> resolver;
    sys::Mutex<xDnsQuery>   query{nullptr};
    Option<Arc<Request>>    pending;
  };

public:
  LookupHostAdapter(PromiseResolver<Lookup> r, const char *hostname)
      : m_request(Arc<Request>::make(std::move(r))) {
    auto query =
      xDnsResolveManaged(hostname, nullptr, nullptr, on_resolve, on_cancel, m_request.get());
    if (!query) {
      m_request->resolver.resolve(Lookup(err, io::Error::from_xerrno(xErrno_SysError)));
      return;
    }
    m_request->pending       = m_request;
    *m_request->query.lock() = query;
  }

  ~LookupHostAdapter() {
    // A different loop cannot cancel this request. In that case the
    // original loop still owns pending and the resolver is weak.
    auto query = m_request->query.lock();
    if (*query) xDnsCancel(*query);
  }

  LookupHostAdapter(const LookupHostAdapter &)            = delete;
  LookupHostAdapter &operator=(const LookupHostAdapter &) = delete;

private:
  // The loop invokes exactly one callback. Retire the borrowed handle
  // before the C dispatcher frees it, even if the consumer was dropped.
  static Arc<Request> finish(void *arg) {
    auto request           = static_cast<Request *>(arg)->pending.take();
    *request->query.lock() = nullptr;
    return request;
  }

  static void on_cancel(void *arg) {
    auto request = finish(arg);
    if (request->resolver.is_pending()) request->resolver.reject(AsyncError::Cancelled);
  }

  static void on_resolve(xDnsResult *result, void *arg) {
    OwnedHandle<FreeResult> owned(result);
    auto                    request = finish(arg);
    if (!request->resolver.is_pending()) return;
    if (!result || result->error != xErrno_Ok) {
      auto code = result ? result->error : xErrno_NoMemory;
      request->resolver.resolve(Lookup(err, io::Error::from_xerrno(code)));
      return;
    }
    XPP_TRY {
      Vec<SocketAddr> addrs;
      for (auto *a = result->addrs; a; a = a->next) {
        auto sa =
          SocketAddr::from_sockaddr(reinterpret_cast<struct sockaddr *>(&a->addr), a->addrlen);
        if (sa.is_some()) addrs.push(std::move(sa).unwrap());
      }
      if (addrs.empty())
        request->resolver.resolve(Lookup(err, io::Error(io::ErrorKind::HostNotFound)));
      else
        request->resolver.resolve(Lookup(ok, std::move(addrs)));
    }
    XPP_CATCH(...) {
      request->resolver.reject(xpp::_::current_failure());
    }
  }

  Arc<Request> m_request;
};

} // namespace _

/* ── Implementation ───────────────────────────────────────────────── */

inline Promise<io::Result<Vec<SocketAddr>>> lookup_host(const char *hostname) {
  using Lookup = io::Result<Vec<SocketAddr>>;
  if (!hostname || !*hostname)
    return xpp::resolve(Lookup(err, io::Error(io::ErrorKind::InvalidInput)));
  if (!xEventLoopCurrent())
    return xpp::resolve(Lookup(err, io::Error::from_xerrno(xErrno_InvalidContext)));
  return xpp::_::adapt_on_loop<Lookup, _::LookupHostAdapter>(hostname);
}

namespace _ {

// getaddrinfo() without a service returns port zero. Pass the caller's
// port to every candidate, including fallback addresses.
inline Promise<io::Result<Vec<SocketAddr>>> lookup_host_port(const HostPort &host) {
  const uint16_t port = host.second;
  return lookup_host(host.first.c_str()).map_ok([port](Vec<SocketAddr> addrs) {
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
