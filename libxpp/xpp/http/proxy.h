/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_HTTP_PROXY_H
#define XPP_HTTP_PROXY_H

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/http/client.h>
#include <xpp/http/error.h>
#include <xpp/http/header.h>
#include <xpp/http/method.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/status.h>
#include <xpp/http/version.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/select.h>
#include <xpp/string.h>
#include <xpp/vec.h>

#include <x/http/client_pool.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

namespace xpp {
namespace http {

/// LeastRequests samples two distinct origins and chooses the less busy one.
enum class Balance {
  RoundRobin,
  WeightedRoundRobin,
  LeastRequests
};

namespace _ {

struct ProxyOrigin {
  ProxyOrigin(String url, size_t weight) : url(std::move(url)), weight(weight) {}
  // Only the builder copies or relocates elements. Each built pool owns
  // its own counters and never resizes the origin array once published.
  ProxyOrigin(const ProxyOrigin &other) : ProxyOrigin(other.url, other.weight) {}
  ProxyOrigin(ProxyOrigin &&other) noexcept : ProxyOrigin(std::move(other.url), other.weight) {}
  String              url;
  size_t              weight;
  std::atomic<size_t> active{0};
};

struct ProxyPool {
  ProxyPool(Client client, Balance balance, Vec<ProxyOrigin> origins)
      : client(std::move(client)), balance(balance), origins(std::move(origins)) {}

  size_t choose() {
    const size_t n = origins.len();
    if (n == 1) return 0;
    if (balance == Balance::LeastRequests) {
      size_t first, second;
#if X_SIMULATION
      if (auto sim = xSimCurrent()) {
        first  = xSimChoose(sim, xSimDomain_Balance, 0, n);
        second = xSimChoose(sim, xSimDomain_Balance, 1, n - 1);
      } else
#endif
      {
        auto &seed = xpp::_::select_seed();
        first      = xpp::_::select_index(seed, n);
        second     = xpp::_::select_index(seed, n - 1);
      }
      if (second >= first) ++second;
      // A load sample is only a hint. The immutable array owns both candidates.
      auto a = origins[first].active.load(std::memory_order_relaxed);
      auto b = origins[second].active.load(std::memory_order_relaxed);
      return a <= b ? first : second;
    }
    auto ticket = cursor.fetch_add(1, std::memory_order_relaxed);
    return schedule.empty() ? ticket % n : schedule[ticket % schedule.len()];
  }

  bool prepare_schedule() {
    // Normalize before allocating, so even 1000000:2000000 costs three slots.
    size_t divisor = 0;
    for (const auto &origin : origins) {
      size_t weight = origin.weight;
      while (weight) {
        size_t remainder = divisor % weight;
        divisor          = weight;
        weight           = remainder;
      }
    }
    size_t total = 0;
    for (const auto &origin : origins) {
      size_t slots = origin.weight / divisor;
      if (slots > 65536 - total) return false;
      total += slots;
    }
    if (total == origins.len()) return true;

    // Interleave equally spaced turns at the midpoint of each interval.
    // Exact integer comparisons keep ties deterministic. Selection stays O(1).
    struct Turn {
      uint32_t origin;
      uint32_t position;
      uint32_t weight;
    };
    Vec<Turn> turns(total);
    for (size_t i = 0; i < origins.len(); ++i) {
      auto slots = static_cast<uint32_t>(origins[i].weight / divisor);
      for (uint32_t j = 0; j < slots; ++j)
        turns.push(Turn{static_cast<uint32_t>(i), 2 * j + 1, slots});
    }
    std::sort(turns.begin(), turns.end(), [](const Turn &a, const Turn &b) {
      auto left  = static_cast<uint64_t>(a.position) * b.weight;
      auto right = static_cast<uint64_t>(b.position) * a.weight;
      return left == right ? a.origin < b.origin : left < right;
    });
    schedule.reserve(total);
    for (const auto &turn : turns)
      schedule.push(static_cast<uint16_t>(turn.origin));
    return true;
  }

  Client              client;
  Balance             balance;
  Vec<ProxyOrigin>    origins;
  Vec<uint16_t>       schedule;
  std::atomic<size_t> cursor{0};
};

// Keep the shared Client alive even if a temporary proxy issues the request.
// The same lease moves from the pending send to the downstream body.
struct ProxyLease {
  ProxyLease(const Arc<ProxyPool> &pool, size_t index) : pool(pool), index(index) {
    if (tracked()) pool->origins[index].active.fetch_add(1, std::memory_order_relaxed);
  }
  ProxyLease(ProxyLease &&) noexcept = default;
  ~ProxyLease() {
    if (pool && tracked()) pool->origins[index].active.fetch_sub(1, std::memory_order_relaxed);
  }
  bool tracked() const {
    return pool->balance == Balance::LeastRequests && pool->origins.len() > 1;
  }

  Arc<ProxyPool> pool;
  size_t         index;
};

inline bool connection_names_field(const String &value, const String &name) {
  auto   list = value.as_bytes(), key = name.as_bytes();
  size_t pos = 0;
  while (pos < list.size()) {
    while (pos < list.size() && (list[pos] == ' ' || list[pos] == '\t' || list[pos] == ','))
      ++pos;
    size_t start = pos;
    while (pos < list.size() && list[pos] != ',' && list[pos] != ' ' && list[pos] != '\t')
      ++pos;
    if (pos - start != key.size()) continue;
    size_t i = 0;
    for (; i < key.size(); ++i) {
      auto ch = list[start + i];
      if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
      if (ch != key[i]) break;
    }
    if (i == key.size()) return true;
  }
  return false;
}

inline void strip_response_headers(HeaderMap &fields) {
  // A Connection option can name an earlier field. Save its values before
  // compacting in place so repeated end-to-end fields retain their order.
  Vec<String> options;
  for (const auto &value : fields.get_all("connection"))
    if (value != "keep-alive") options.push(value);
  fields.retain([&](const String &key, const String &) {
    if (key == "host" || key == "connection" || key == "keep-alive" || key == "proxy-connection" ||
        key == "proxy-authorization" || key == "proxy-authenticate" || key == "te" ||
        key == "trailer" || key == "transfer-encoding" || key == "upgrade" ||
        key == "http2-settings" || key == "content-length" || key == "alt-svc")
      return false;
    for (const auto &value : options)
      if (connection_names_field(value, key)) return false;
    return true;
  });
}

} // namespace _

class ReverseProxyBuilder;

/// A copyable streaming HTTP handler. Calling it starts a single upstream
/// submission on the current loop. Copies share selection state and one
/// Client. Dropping the result or an unread body cancels the transfer.
class ReverseProxy {
public:
  static ReverseProxyBuilder builder();

  Promise<Result<Response>> operator()(Request request) const {
    if (request.method() == Method::Connect) return reject(StatusCode::MethodNotAllowed);
    if (!request.url().starts_with("/") || request.url().contains("#"))
      return reject(StatusCode::BadRequest);
    auto          index = m_pool->choose();
    _::ProxyLease lease(m_pool, index);
    const auto   &origin = m_pool->origins[index].url;
    String        url(origin.len() + request.url().len());
    url.push_str(origin);
    url.push_str(request.url());
    request.m_url = std::move(url);
    request.body().prefer_buffered();
    const bool forward_trailers = request.version() == Version::H2;
    return m_pool->client.submit(std::move(request), Client::Mode::Proxy)
      .then(Forward{std::move(lease), forward_trailers});
  }

private:
  friend class ReverseProxyBuilder;
  explicit ReverseProxy(Arc<_::ProxyPool> pool) : m_pool(std::move(pool)) {}

  static Promise<Result<Response>> reject(StatusCode::Value status) {
    return xpp::resolve(Result<Response>(ok, Response::builder().status(status).body()));
  }

  struct Forward {
    _::ProxyLease    lease;
    bool             forward_trailers;
    Result<Response> operator()(Result<Response> result) {
      if (!result) {
        auto status =
          result.unwrap_err().is_timeout() ? StatusCode::GatewayTimeout : StatusCode::BadGateway;
        return ok(Response::builder().status(status).body());
      }
      auto &response = result.unwrap();
      _::strip_response_headers(response.m_headers);
      // Only the HTTP/2 writer supports a trailing field block. The upstream
      // producer can still publish it after we hand the body to the server.
      if (!forward_trailers) response.m_trailers = none;
      response.body().prefer_buffered();
      if (lease.tracked() || response.body().is_channel()) response.body().hold(std::move(lease));
      return result;
    }
  };

  Arc<_::ProxyPool> m_pool;
};

class ReverseProxyBuilder {
public:
  /// Supply an HTTP(S) origin. The incoming request supplies the path and query.
  ReverseProxyBuilder &upstream(String origin, size_t weight = 1) {
    auto raw = CString::from_bytes(origin.as_bytes());
    if (!raw || !xHttpClientValidOrigin(raw->c_str()) || !weight) {
      m_invalid = true;
      return *this;
    }
    if (origin.ends_with("/")) origin.pop();
    m_origins.push(_::ProxyOrigin(std::move(origin), weight));
    return *this;
  }

  ReverseProxyBuilder &upstream(const char *origin, size_t weight = 1) {
    if (!origin) {
      m_invalid = true;
      return *this;
    }
    return upstream(String::from_utf8(origin).unwrap_or(String()), weight);
  }

  /// Reuse the supplied connection pool and TLS settings. Redirects and
  /// HTTP error statuses are always forwarded unchanged for proxy calls.
  ReverseProxyBuilder &client(Client client) {
    m_client = std::move(client);
    return *this;
  }

  ReverseProxyBuilder &balance(Balance balance) {
    m_balance = balance;
    return *this;
  }

  Result<ReverseProxy> build() {
    if (m_invalid || m_origins.empty())
      return err(Error(Error::Kind::InvalidUrl,
                       String::from_utf8("invalid upstream origin or weight").unwrap()));
    if (!m_client) {
      auto client = Client::builder().proxy("").build();
      if (!client) return err(std::move(client).unwrap_err());
      m_client = std::move(client).unwrap();
    }
    if (!m_client.unwrap().m_client)
      return err(Error(Error::Kind::Io, String::from_utf8("empty proxy client").unwrap()));
    auto pool = Arc<_::ProxyPool>::make(m_client.unwrap(), m_balance, std::move(m_origins));
    if (m_balance == Balance::WeightedRoundRobin && !pool->prepare_schedule())
      return err(
        Error(Error::Kind::Protocol, String::from_utf8("too many weighted slots").unwrap()));
    return ok(ReverseProxy(std::move(pool)));
  }

private:
  Vec<_::ProxyOrigin> m_origins;
  Option<Client>      m_client;
  Balance             m_balance = Balance::LeastRequests;
  bool                m_invalid = false;
};

inline ReverseProxyBuilder ReverseProxy::builder() {
  return ReverseProxyBuilder();
}

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_PROXY_H
