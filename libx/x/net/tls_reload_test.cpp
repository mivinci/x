/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "tls.h"

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)

#include "tls_private.h"
#include "transport_private.h"

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <x/net/transport.h>
#include <x/quic/test_cert.h>

namespace {

class TlsPair {
public:
  TlsPair()                           = default;
  TlsPair(const TlsPair &)            = delete;
  TlsPair &operator=(const TlsPair &) = delete;

  ~TlsPair() {
    if (m_server.destroy) m_server.destroy(m_server.ctx);
    if (m_client.destroy) m_client.destroy(m_client.ctx);
    for (int fd : m_fds)
      if (fd >= 0) close(fd);
  }

  bool init(xTlsCtx server, xTlsCtx client) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, m_fds)) return false;
    for (int fd : m_fds)
      if (fcntl(fd, F_SETFL, O_NONBLOCK)) return false;
    xTransportTlsServerInit(&m_server, server, m_fds[0]);
    return m_server.handshake &&
           xTransportTlsClientInit(&m_client, client, "localhost", m_fds[1]) == 0;
  }

  bool handshake() {
    // Both endpoints run here. Each flight is immediately available to the peer.
    int client = xTransportResult_WantWrite;
    int server = xTransportResult_WantRead;
    for (int i = 0; i < 32; ++i) {
      if (client != xTransportResult_Done) client = m_client.handshake(m_client.ctx);
      if (client == xTransportResult_Error) return false;
      if (server != xTransportResult_Done) server = m_server.handshake(m_server.ctx);
      if (server == xTransportResult_Error) return false;
      if (client == xTransportResult_Done && server == xTransportResult_Done) return true;
    }
    ADD_FAILURE() << "TLS handshake stalled";
    return false;
  }

  void check_io(const char *alpn) {
    EXPECT_STREQ(m_server.alpn(m_server.ctx), alpn);
    EXPECT_STREQ(m_client.alpn(m_client.ctx), alpn);
    char  message = 'x';
    iovec part{&message, 1};
    ASSERT_EQ(m_server.writev(m_server.ctx, &part, 1), 1);
    char received = 0;
    ASSERT_EQ(m_client.read(m_client.ctx, &received, 1), 1);
    EXPECT_EQ(received, message);
  }

private:
  int        m_fds[2] = {-1, -1};
  xTransport m_server{};
  xTransport m_client{};
};

class TlsReloadTest : public ::testing::Test {
protected:
  quic_test::Certificate first;
  quic_test::Certificate second;
  xTlsCtx                server = nullptr;
  xTlsCtx                client = nullptr;

  static xTlsConf identity(const quic_test::Certificate &cert) {
    xTlsConf conf{};
    conf.cert        = cert.cert;
    conf.key         = cert.key;
    conf.skip_verify = 1;
    return conf;
  }

  void SetUp() override {
    ASSERT_TRUE(first.create());
    ASSERT_TRUE(second.create());
    char        protocol[]  = "h2";
    const char *protocols[] = {protocol, nullptr};
    xTlsConf    conf        = identity(first);
    conf.alpn               = protocols;
    server                  = xTlsCtxCreate(&conf);
    ASSERT_NE(server, nullptr);
    protocol[0] = 'x';

    const char *offers[] = {"h2", "http/1.1", nullptr};
    xTlsConf    trust{};
    trust.ca   = first.cert;
    trust.alpn = offers;
    client     = xTlsClientCtxCreate(&trust);
    ASSERT_NE(client, nullptr);
  }

  void TearDown() override {
    xTlsCtxDestroy(server);
    xTlsCtxDestroy(client);
  }

  void check_original() {
    TlsPair pair;
    ASSERT_TRUE(pair.init(server, client));
    ASSERT_TRUE(pair.handshake());
    pair.check_io("h2");
  }
};

TEST_F(TlsReloadTest, RejectsMismatchedKeyAtCreationAndReload) {
  xTlsConf conf = identity(second);
  conf.key      = first.key;
  xTlsCtx bad   = xTlsCtxCreate(&conf);
  EXPECT_EQ(bad, nullptr);
  xTlsCtxDestroy(bad);
  EXPECT_EQ(xTlsCtxReload(server, &conf), -1);
  check_original();
}

TEST_F(TlsReloadTest, FailedReloadKeepsServingTheOriginalIdentity) {
  xTlsConf conf = identity(second);
  conf.key      = "/nonexistent/key.pem";
  EXPECT_EQ(xTlsCtxReload(server, &conf), -1);
  ASSERT_NO_FATAL_FAILURE(check_original());
  conf.key = second.key;
  conf.ca  = "/nonexistent/ca.pem";
  EXPECT_EQ(xTlsCtxReload(server, &conf), -1);
  ASSERT_NO_FATAL_FAILURE(check_original());
  const char *invalid[] = {"", nullptr};
  conf.ca               = second.cert;
  conf.alpn             = invalid;
  EXPECT_EQ(xTlsCtxReload(server, &conf), -1);
  check_original();
}

TEST_F(TlsReloadTest, CertificateOnlyReloadPreservesTrustAndExplicitCaReplacesIt) {
  xTlsConf credentials    = identity(second);
  credentials.skip_verify = 0;
  ASSERT_EQ(xTlsCtxReload(client, &credentials), 0);
  xTlsConf policy    = identity(first);
  policy.ca          = second.cert;
  policy.skip_verify = 0;
  ASSERT_EQ(xTlsCtxReload(server, &policy), 0);
  ASSERT_NO_FATAL_FAILURE(check_original());

  policy.ca = nullptr;
  ASSERT_EQ(xTlsCtxReload(server, &policy), 0);
  ASSERT_NO_FATAL_FAILURE(check_original());

  policy.ca = first.cert;
  ASSERT_EQ(xTlsCtxReload(server, &policy), 0);
  TlsPair untrusted;
  ASSERT_TRUE(untrusted.init(server, client));
  EXPECT_FALSE(untrusted.handshake());
}

TEST_F(TlsReloadTest, NewConnectionsUseReplacementWhileExistingTransportsFinish) {
  TlsPair established;
  ASSERT_TRUE(established.init(server, client));
  ASSERT_TRUE(established.handshake());
  TlsPair pending;
  ASSERT_TRUE(pending.init(server, client));

  char        protocol[]  = "http/1.1";
  const char *protocols[] = {protocol, nullptr};
  xTlsConf    conf        = identity(second);
  conf.alpn               = protocols;
  ASSERT_EQ(xTlsCtxReload(server, &conf), 0);
  protocol[0] = 'x';
  TlsPair untrusted;
  ASSERT_TRUE(untrusted.init(server, client));
  EXPECT_FALSE(untrusted.handshake());

  // A client reload with a certificate must keep its role and its ALPN offers.
  xTlsConf trust    = identity(first);
  trust.ca          = second.cert;
  trust.skip_verify = 0;
  ASSERT_EQ(xTlsCtxReload(client, &trust), 0);
  EXPECT_EQ(xTlsCtxIsServer(client), 0);
  TlsPair updated;
  ASSERT_TRUE(updated.init(server, client));
  xTlsCtxDestroy(server);
  xTlsCtxDestroy(client);
  server = client = nullptr;

  ASSERT_TRUE(updated.handshake());
  updated.check_io("http/1.1");
  ASSERT_TRUE(pending.handshake());
  pending.check_io("h2");
  established.check_io("h2");
}

} // namespace

#endif
