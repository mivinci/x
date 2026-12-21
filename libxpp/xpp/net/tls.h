/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tls.h - xpp::net::TlsConfig and TlsContext: RAII TLS configuration.
 *
 * TlsConfig is a thin builder around xTlsConf (POD with const char*
 * pointers; the caller owns the string storage). TlsContext is RAII
 * over xTlsCtx — created by xTlsCtxCreate, destroyed by xTlsCtxDestroy.
 *
 * Pass a TlsContext to TcpStream::connect() (in the TlsContext argument) to enable TLS — libx's
 * xTcpConnect does the handshake transparently.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_NET_TLS_H
#define XPP_NET_TLS_H

#include <cstddef>
#include <string>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/handle.h>
#include <xpp/string.h>
#include <xpp/vec.h>

#include <x/base/error.h>
#include <x/net/tls.h>

namespace xpp {
namespace net {

/* ── TlsConfig ────────────────────────────────────────────────────── */

/**
 * @brief Builder for xTlsConf.
 *
 * Owns the string storage (cert path, key path, CA path, key password,
 * ALPN protocols) so the resulting xTlsConf remains valid for the
 * lifetime of the TlsConfig. Use client() or server() factories, or
 * build manually via the setters.
 *
 * Zero-alloc on the libx side — xTlsConf is a POD of pointers.
 */
class TlsConfig {
public:
  /** @brief Client defaults: system CA bundle, peer verification on. */
  static TlsConfig client() {
    TlsConfig c;
    c.m_conf.skip_verify = 0;
    return c;
  }

  /**
   * @brief Client that skips peer certificate verification.
   *
   * @warning Insecure — the server's certificate is not verified.
   *          Use only for testing, development, or self-signed certs.
   *          Never use in production with untrusted networks.
   */
  static TlsConfig client_insecure() {
    TlsConfig c;
    c.m_conf.skip_verify = 1;
    return c;
  }

  /** @brief Server config with certificate and private key paths. */
  static TlsConfig server(const char *cert_path, const char *key_path) {
    TlsConfig c;
    c.with_cert(cert_path);
    c.with_key(key_path);
    return c;
  }

  /** @brief Server config with certificate, key, and an optional CA (mTLS). */
  static TlsConfig server(const char *cert_path, const char *key_path, const char *ca_path) {
    TlsConfig c = server(cert_path, key_path);
    if (ca_path) {
      c.with_ca(ca_path);
    }
    return c;
  }

  TlsConfig()  = default;
  ~TlsConfig() = default;

  TlsConfig(TlsConfig &&o) noexcept
      : m_cert(std::move(o.m_cert)), m_key(std::move(o.m_key)), m_ca(std::move(o.m_ca)),
        m_key_password(std::move(o.m_key_password)), m_alpn(std::move(o.m_alpn)),
        m_alpn_ptrs(std::move(o.m_alpn_ptrs)), m_conf(o.m_conf) {
    fixup_ptrs();
    o.m_conf = xTlsConf{};
  }

  TlsConfig &operator=(TlsConfig &&o) noexcept {
    if (this != &o) {
      m_cert         = std::move(o.m_cert);
      m_key          = std::move(o.m_key);
      m_ca           = std::move(o.m_ca);
      m_key_password = std::move(o.m_key_password);
      m_alpn         = std::move(o.m_alpn);
      m_alpn_ptrs    = std::move(o.m_alpn_ptrs);
      m_conf         = o.m_conf;
      fixup_ptrs();
      o.m_conf = xTlsConf{};
    }
    return *this;
  }

  TlsConfig(const TlsConfig &)            = delete;
  TlsConfig &operator=(const TlsConfig &) = delete;

  /* ── Setters (builder) ─────────────────────────────────────────── */

  /** @brief Set the certificate (PEM) file path. */
  TlsConfig &with_cert(const char *path) & {
    m_cert      = xpp::_::copy_c_string(path);
    m_conf.cert = c_str(m_cert);
    return *this;
  }
  TlsConfig &&with_cert(const char *path) && {
    with_cert(path);
    return std::move(*this);
  }
  /** @brief Set the private key (PEM) file path. */
  TlsConfig &with_key(const char *path) & {
    m_key      = xpp::_::copy_c_string(path);
    m_conf.key = c_str(m_key);
    return *this;
  }
  TlsConfig &&with_key(const char *path) && {
    with_key(path);
    return std::move(*this);
  }
  /** @brief Set the CA certificate (PEM) file path. */
  TlsConfig &with_ca(const char *path) & {
    m_ca      = xpp::_::copy_c_string(path);
    m_conf.ca = c_str(m_ca);
    return *this;
  }
  TlsConfig &&with_ca(const char *path) && {
    with_ca(path);
    return std::move(*this);
  }
  /** @brief Set the password for the private key. */
  TlsConfig &with_key_password(const char *password) & {
    m_key_password      = xpp::_::copy_c_string(password);
    m_conf.key_password = c_str(m_key_password);
    return *this;
  }
  TlsConfig &&with_key_password(const char *password) && {
    with_key_password(password);
    return std::move(*this);
  }
  /** @brief Set ALPN protocol list (e.g. {"h2", "http/1.1"}). */
  TlsConfig &with_alpn(const Vec<std::string> &protocols) & {
    set_alpn(protocols);
    return *this;
  }
  TlsConfig &&with_alpn(const Vec<std::string> &protocols) && {
    with_alpn(protocols);
    return std::move(*this);
  }
  /** @brief Set ALPN protocol list from xpp::String protocols. */
  TlsConfig &with_alpn(const Vec<String> &protocols) & {
    set_alpn(protocols);
    return *this;
  }
  TlsConfig &&with_alpn(const Vec<String> &protocols) && {
    with_alpn(protocols);
    return std::move(*this);
  }
  /** @brief Skip peer certificate verification (e.g. for self-signed certs). */
  TlsConfig &with_skip_verify(bool skip) & {
    m_conf.skip_verify = skip ? 1 : 0;
    return *this;
  }
  TlsConfig &&with_skip_verify(bool skip) && {
    with_skip_verify(skip);
    return std::move(*this);
  }

  /* ── Accessors ─────────────────────────────────────────────────── */

  /** @brief Raw xTlsConf pointer (valid for the lifetime of this TlsConfig). */
  const xTlsConf *raw() const {
    return &m_conf;
  }
  /** @brief Certificate file path (may be null). */
  const char *cert() const {
    return m_conf.cert;
  }
  /** @brief Private key file path (may be null). */
  const char *key() const {
    return m_conf.key;
  }
  /** @brief CA certificate file path (may be null). */
  const char *ca() const {
    return m_conf.ca;
  }
  /** @brief Key password (may be null). */
  const char *key_password() const {
    return m_conf.key_password;
  }
  /** @brief Whether verification is skipped. */
  bool skip_verify() const {
    return m_conf.skip_verify != 0;
  }

private:
  Vec<char>         m_cert;
  Vec<char>         m_key;
  Vec<char>         m_ca;
  Vec<char>         m_key_password;
  Vec<Vec<char>>    m_alpn;
  Vec<const char *> m_alpn_ptrs;
  xTlsConf          m_conf{};

  static const char *c_str(const Vec<char> &storage) noexcept {
    return storage.empty() ? nullptr : storage.data();
  }

  static Vec<char> copy_protocol(const std::string &protocol) {
    return xpp::_::copy_c_string(protocol.data(), protocol.size());
  }
  static Vec<char> copy_protocol(const String &protocol) {
    return xpp::_::copy_c_string(protocol);
  }

  template <class Protocol> void set_alpn(const Vec<Protocol> &protocols) {
    Vec<Vec<char>>    owned(protocols.len());
    Vec<const char *> pointers;
    if (!protocols.empty()) {
      pointers.reserve(protocols.len() + 1);
      for (const auto &protocol : protocols) {
        owned.push(copy_protocol(protocol));
        pointers.push(owned.last().unwrap().data());
      }
      pointers.push(nullptr);
    }
    m_alpn      = std::move(owned);
    m_alpn_ptrs = std::move(pointers);
    m_conf.alpn = m_alpn_ptrs.data();
  }

  void fixup_ptrs() noexcept {
    m_conf.cert         = c_str(m_cert);
    m_conf.key          = c_str(m_key);
    m_conf.ca           = c_str(m_ca);
    m_conf.key_password = c_str(m_key_password);
    m_conf.alpn         = m_alpn_ptrs.empty() ? nullptr : m_alpn_ptrs.data();
  }
};

/* ── TlsContext ───────────────────────────────────────────────────── */

/**
 * @brief RAII wrapper around xTlsCtx.
 *
 * Created from a TlsConfig or raw xTlsConf. Pass a client context to
 * TcpStream::connect(). For a TLS server, pass raw() in the tls_ctx
 * field of libx's xTcpListenerConf.
 *
 * Move-only. NULL on construction failure (check is_valid()).
 */
class TlsContext {
public:
  /** @brief Create a TLS context from a TlsConfig. NULL on failure. */
  explicit TlsContext(const TlsConfig &conf) : m_ctx(xTlsCtxCreate(conf.raw())) {}

  /** @brief Create a TLS context from a raw xTlsConf. NULL on failure. */
  explicit TlsContext(const xTlsConf *conf) : m_ctx(xTlsCtxCreate(conf)) {}

  TlsContext()                                  = default;
  ~TlsContext()                                 = default;
  TlsContext(TlsContext &&) noexcept            = default;
  TlsContext &operator=(TlsContext &&) noexcept = default;
  TlsContext(const TlsContext &)                = delete;
  TlsContext &operator=(const TlsContext &)     = delete;

  /** @brief Hot-reload certificates. Returns 0 on success, -1 on failure. */
  int reload(const TlsConfig &conf) {
    return xTlsCtxReload(raw(), conf.raw());
  }

  /** @brief Raw xTlsCtx handle (may be nullptr if construction failed). */
  xTlsCtx raw() const {
    return m_ctx.get();
  }
  /** @brief Returns true if the context was created successfully. */
  bool is_valid() const {
    return m_ctx.get() != nullptr;
  }
  /** @brief Same as is_valid(). */
  explicit operator bool() const {
    return is_valid();
  }

private:
  struct Destroy {
    void deallocate(void *p, xpp::Layout) const noexcept {
      xTlsCtxDestroy(static_cast<xTlsCtx>(p));
    }
  };

  OwnedHandle<Destroy> m_ctx;
};

} // namespace net
} // namespace xpp

#endif // XPP_NET_TLS_H
