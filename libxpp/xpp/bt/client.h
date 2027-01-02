/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_CLIENT_H
#define XPP_BT_CLIENT_H

#include <xpp/bt/driver.h>
#include <xpp/bt/torrent.h>

#include <x/base/random.h>
#include <x/crypto/provider.h>

namespace xpp {
namespace bt {

class ClientBuilder;

/// One session shared across torrents. Network operations and all mutable
/// protocol state stay on the building loop. Application promises can migrate.
class Client {
public:
  static ClientBuilder builder();

  Promise<Result<net::SocketAddr>> listening() const {
    auto call = Arc<_::Call>::make(_::Operation::Listening);
    return _::submit(m_lease, call).map_ok([call] { return call->address.unwrap(); });
  }

  Promise<Result<Torrent>> add_torrent(Bytes bytes, AddOptions options = {}) const {
    auto call  = Arc<_::Call>::make(_::Operation::Torrent);
    call->add  = std::move(options);
    auto lease = m_lease;
    return lazy([lease, bytes, call] {
      return work([bytes] { return Metainfo::parse(bytes); })
        .and_then([lease, call](Metainfo meta) {
          call->meta = std::move(meta);
          return add(lease, call);
        });
    });
  }

  Promise<Result<Torrent>> add_torrent(Metainfo meta, AddOptions options = {}) const {
    auto call  = Arc<_::Call>::make(_::Operation::Torrent);
    call->meta = std::move(meta);
    call->add  = std::move(options);
    return add(m_lease, call);
  }

  /// Resolves on identity registration. metadata() waits for BEP 9 verification.
  Promise<Result<Torrent>> add_magnet(String magnet, AddOptions options = {}) const {
    auto call    = Arc<_::Call>::make(_::Operation::Magnet);
    call->magnet = std::move(magnet);
    call->add    = std::move(options);
    return add(m_lease, call);
  }

  Option<Torrent> find(const InfoHash &hash) const {
    auto index = m_lease->state->index.lock();
    if (m_lease->state->closing) return none;
    XPP_IF_SOME(record, index->get(hash)) {
      return Torrent(m_lease, *record);
    }
    return none;
  }

  /// The last client, torrent, reader or active operation triggers close.
  void close() const {
    m_lease->state->close();
  }

  /// Wait for cleanup without keeping the session open or using a command slot.
  Promise<Result<void>> closed() const {
    auto state = m_lease->state;
    return state->closed.cancelled().then([state]() -> Result<void> {
      XPP_IF_SOME(error, state->error) {
        return err(*error);
      }
      return ok;
    });
  }

private:
  friend class ClientBuilder;
  explicit Client(Arc<_::Lease> lease) : m_lease(std::move(lease)) {}
  static Promise<Result<Torrent>> add(Arc<_::Lease> lease, Arc<_::Call> call) {
    return _::submit(lease, call).map_ok([lease, call] {
      return Torrent(lease, call->record.take());
    });
  }
  Arc<_::Lease> m_lease;
};

class ClientBuilder {
public:
  ClientBuilder &listen(net::SocketAddr addr) {
    m_options.listen = addr;
    return *this;
  }
  Limits &limits() {
    return m_options.limits;
  }
  /// Limit the client's dedicated workers for metadata, proof and piece
  /// verification. Runtime event loops and file I/O have separate pools.
  ClientBuilder &workers(size_t count) {
    m_options.workers = count;
    return *this;
  }
  ClientBuilder &tracker_client(http::Client client) {
    m_options.http = std::move(client);
    return *this;
  }
  ClientBuilder &bootstrap(net::SocketAddr node) {
    m_options.limits.enable_dht = true;
    m_options.bootstrap.push(node);
    return *this;
  }
  ClientBuilder &pex(bool enabled = true) {
    m_options.limits.enable_pex = enabled;
    return *this;
  }
  ClientBuilder &utp(Own<_::Adapter> adapter) {
    m_options.adapters.utp = std::move(adapter);
    return *this;
  }
  ClientBuilder &webtorrent(Own<_::Adapter> adapter) {
    m_options.adapters.webtorrent = std::move(adapter);
    return *this;
  }

  /// Schedule the driver on the current loop. listening() reports the
  /// concrete port or a bind error. The builder transfers its adapters.
  Result<Client> build() {
    if (!xEventLoopCurrent()) return err(Error(ErrorKind::Runtime, xErrno_InvalidContext));
    if (!m_options.workers || m_options.workers > 256 || !m_options.listen.is_ipv4())
      return err(Error(ErrorKind::InvalidArgument));
    auto &limits             = m_options.limits;
    limits.enable_utp        = bool(m_options.adapters.utp);
    limits.enable_webtorrent = bool(m_options.adapters.webtorrent);
    if (!m_options.http) {
      auto client = http::Client::builder().timeout(20000).build();
      if (!client) return err(Error(ErrorKind::Network, xErrno_SysError));
      m_options.http = std::move(*client);
    }
    auto rc = xCryptoProviderInit();
    if (!rc) rc = xRandomBytes(limits.seed, sizeof(limits.seed));
    if (rc) return err(_::from_status(rc));
    xBtSession native = nullptr;
    rc                = xBtCreate(&limits, &native);
    if (rc) return err(_::from_status(rc));
    auto state  = Arc<_::Shared>::make();
    auto client = std::move(m_options.http).unwrap();
    auto driver = xpp::_::make_pending<void, _::Driver>(nullptr, state, native,
                                                        std::move(m_options), std::move(client));
    xpp::_::spawn_detached(std::move(driver));
    return ok(Client(Arc<_::Lease>::make(std::move(state))));
  }

private:
  _::Settings m_options;
};

inline ClientBuilder Client::builder() {
  return ClientBuilder();
}

} // namespace bt
} // namespace xpp

#endif // XPP_BT_CLIENT_H
