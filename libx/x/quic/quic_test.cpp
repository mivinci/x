/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "test_cert.h"

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <string>

#include <gtest/gtest.h>

#include <x/base/event.h>
#include <x/base/socket.h>
#include <x/base/time.h>
#include <x/quic/quic.h>

namespace {

const char *kAlpn[] = {"xquic-test", nullptr};

void notify(void *arg, unsigned events) {
  *static_cast<unsigned *>(arg) |= events;
}

class QuicTest : public ::testing::Test {
protected:
  struct Pair {
    xQuicConn client        = nullptr;
    xQuicConn server        = nullptr;
    unsigned  client_events = 0;
    unsigned  server_events = 0;

    Pair()                        = default;
    Pair(const Pair &)            = delete;
    Pair &operator=(const Pair &) = delete;
    ~Pair() {
      xQuicConnDestroy(client);
      xQuicConnDestroy(server);
    }
  };

  quic_test::Certificate certificate;
  xEventLoop             loop   = nullptr;
  xQuicEndpoint          server = nullptr;
  xQuicEndpoint          client = nullptr;
  const char            *host   = "127.0.0.1";

  void SetUp() override {
    ASSERT_TRUE(certificate.create());
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
  }

  void TearDown() override {
    if (client) xQuicEndpointDestroy(client);
    if (server) xQuicEndpointDestroy(server);
    if (loop) {
      xEventLoopLeave();
      xEventLoopDestroy(loop);
    }
  }

  template <class Predicate> bool wait(Predicate predicate, uint64_t timeout_ms = 4000) {
    bool expired = false;
    struct Observer {
      static void expire(void *arg) {
        *static_cast<bool *>(arg) = true;
      }
    };
    xTimer timer = xTimerStart(Observer::expire, &expired, nullptr, timeout_ms, 0);
    EXPECT_NE(timer, nullptr);
    if (!timer) return false;
    while (!predicate() && !expired)
      xEventLoopRun(loop, X_RUN_ONCE);
    xTimerStop(timer);
    return !expired;
  }

  void bind_server(const xQuicOptions *options = nullptr) {
    xTlsConf tls = {};
    tls.cert     = certificate.cert;
    tls.key      = certificate.key;
    tls.alpn     = kAlpn;
    ASSERT_EQ(xQuicEndpointBind(host, 0, xQuicRole_Server, &tls, options, &server), xErrno_Ok);
    ASSERT_NE(server, nullptr);
    ASSERT_NE(xQuicEndpointPort(server), 0);
  }

  void bind_client(const xTlsConf &tls, const xQuicOptions *options = nullptr) {
    ASSERT_EQ(xQuicEndpointBind(host, 0, xQuicRole_Client, &tls, options, &client), xErrno_Ok);
    ASSERT_NE(client, nullptr);
  }

  void bind_trusted_client(const xQuicOptions *options = nullptr, const char **alpn = kAlpn) {
    xTlsConf tls = {};
    tls.ca       = certificate.cert;
    tls.alpn     = alpn;
    bind_client(tls, options);
  }

  xQuicConn connect(const char *server_name = "localhost") {
    xQuicConn conn = nullptr;
    EXPECT_EQ(xQuicEndpointConnect(client, host, xQuicEndpointPort(server), server_name, &conn),
              xErrno_Ok);
    return conn;
  }

  void connect_pair(Pair &pair, const char *server_name = "localhost") {
    pair.client = connect(server_name);
    if (!pair.client) return;
    xQuicConnSetNotify(pair.client, notify, &pair.client_events);
    xQuicEndpointSetNotify(server, notify, &pair.server_events);
    EXPECT_TRUE(wait([&]() {
      auto status = xQuicConnStatus(pair.client);
      if (status != xErrno_Ok && status != xErrno_Again) return true;
      if (!pair.server && (pair.server_events & xQuicEvent_Readable))
        EXPECT_EQ(xQuicEndpointAccept(server, &pair.server), xErrno_Ok);
      return pair.server && status == xErrno_Ok;
    }));
    xQuicConnSetNotify(pair.client, nullptr, nullptr);
    xQuicEndpointSetNotify(server, nullptr, nullptr);
  }

  void mutual_tls(bool client_certificate) {
    const char *server_alpn[] = {"preferred", "fallback", nullptr};
    const char *client_alpn[] = {"fallback", "preferred", nullptr};
    xTlsConf    tls           = {};
    tls.cert                  = certificate.cert;
    tls.key                   = certificate.key;
    tls.ca                    = certificate.cert;
    tls.alpn                  = server_alpn;
    ASSERT_EQ(xQuicEndpointBind(host, 0, xQuicRole_Server, &tls, nullptr, &server), xErrno_Ok);
    if (!client_certificate) tls.cert = tls.key = nullptr;
    tls.alpn = client_alpn;
    bind_client(tls);
    Pair pair;
    connect_pair(pair, nullptr);
    ASSERT_NE(pair.client, nullptr);
    if (client_certificate) {
      ASSERT_NE(pair.server, nullptr);
      EXPECT_STREQ(xQuicConnAlpn(pair.client), "preferred");
      EXPECT_STREQ(xQuicConnAlpn(pair.server), "preferred");
    } else {
      // The TLS 1.3 client can see Connected before the server authenticates it.
      EXPECT_EQ(xQuicConnError(pair.client).kind, xQuicError_Tls);
      EXPECT_TRUE(xQuicConnError(pair.client).remote);
      ASSERT_EQ(pair.server, nullptr);
      EXPECT_EQ(xQuicEndpointAccept(server, &pair.server), xErrno_Again);
    }
  }

  bool write_all(xQuicStream stream, const void *data, size_t len) {
    const char *next = static_cast<const char *>(data);
    size_t      left = len;
    return wait([&]() {
             size_t written = 0;
             auto   err     = xQuicStreamWrite(stream, next, left, &written);
             if (err == xErrno_Again) return false;
             EXPECT_EQ(err, xErrno_Ok);
             if (err != xErrno_Ok) return true;
             next += written;
             left -= written;
             return !left;
           }) &&
           !left;
  }

  std::string read_exact(xQuicStream stream, size_t len) {
    std::string result;
    bool        failed = false;
    EXPECT_TRUE(wait([&]() {
      char   buffer[256];
      size_t want  = std::min(sizeof(buffer), len - result.size());
      size_t nread = 0;
      xErrno err   = xQuicStreamRead(stream, buffer, want, &nread);
      EXPECT_LE(nread, want);
      if (err != xErrno_Ok && err != xErrno_Again) {
        failed = true;
        return true;
      }
      result.append(buffer, nread);
      return result.size() == len || (err == xErrno_Ok && nread == 0);
    }));
    EXPECT_FALSE(failed);
    return result;
  }
};

bool failed(xQuicConn conn) {
  xErrno status = xQuicConnStatus(conn);
  return status != xErrno_Ok && status != xErrno_Again;
}

TEST_F(QuicTest, InvalidConfigurationAndBindingFailureLeaveNoEndpoint) {
  xTlsConf    tls     = {};
  const char *empty[] = {"", nullptr};
  EXPECT_EQ(xQuicEndpointBind(host, 0, xQuicRole_Client, &tls, nullptr, &client),
            xErrno_InvalidArg);
  tls.alpn = empty;
  EXPECT_EQ(xQuicEndpointBind(host, 0, xQuicRole_Client, &tls, nullptr, &client),
            xErrno_InvalidArg);
  tls.alpn = kAlpn;
  EXPECT_EQ(xQuicEndpointBind(host, 0, xQuicRole_Server, &tls, nullptr, &client),
            xErrno_InvalidArg);
  xQuicOptions options    = {};
  options.idle_timeout_ms = UINT64_MAX;
  EXPECT_EQ(xQuicEndpointBind(host, 0, xQuicRole_Client, &tls, &options, &client),
            xErrno_InvalidArg);
  EXPECT_EQ(client, nullptr);
  bind_server();
  ASSERT_NE(server, nullptr);
  EXPECT_EQ(
    xQuicEndpointBind(host, xQuicEndpointPort(server), xQuicRole_Client, &tls, nullptr, &client),
    xErrno_SysError);
  EXPECT_EQ(client, nullptr);
  bind_trusted_client();
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);
}

TEST_F(QuicTest, PinnedClientSharesOnlyItsSelectedDestination) {
  bind_server();
  bind_trusted_client();
  const auto     port  = xQuicEndpointPort(server);
  const uint16_t other = port == 1 ? 2 : 1;
  EXPECT_EQ(xQuicEndpointPinPeer(server, host, port), xErrno_InvalidState);
  EXPECT_EQ(xQuicEndpointPinPeer(client, host, 0), xErrno_InvalidArg);
  EXPECT_EQ(xQuicEndpointPinPeer(client, "::1", port), xErrno_InvalidArg);
  ASSERT_EQ(xQuicEndpointPinPeer(client, host, port), xErrno_Ok);

  Pair first;
  connect_pair(first);
  ASSERT_NE(first.server, nullptr);
  EXPECT_EQ(xQuicEndpointPinPeer(client, host, port), xErrno_Ok);
  EXPECT_EQ(xQuicEndpointPinPeer(client, host, other), xErrno_Busy);
  xQuicConn rejected = nullptr;
  EXPECT_EQ(xQuicEndpointConnect(client, host, other, "localhost", &rejected), xErrno_Busy);
  EXPECT_EQ(rejected, nullptr);

  Pair second;
  connect_pair(second);
  ASSERT_NE(second.server, nullptr);
  xQuicEndpointDestroy(client);
  client = nullptr;
  EXPECT_EQ(xQuicConnStatus(first.client), xErrno_Ok);
  EXPECT_EQ(xQuicConnStatus(second.client), xErrno_Ok);
}

TEST_F(QuicTest, CustomAlpnAuthenticatesAndSupportsMultipleConnections) {
  bind_server();
  bind_trusted_client();
  Pair first;
  connect_pair(first);
  ASSERT_NE(first.client, nullptr);
  ASSERT_NE(first.server, nullptr);
  EXPECT_NE(first.client_events & xQuicEvent_Connected, 0u);
  EXPECT_STREQ(xQuicConnAlpn(first.client), "xquic-test");
  EXPECT_STREQ(xQuicConnAlpn(first.server), "xquic-test");
  EXPECT_EQ(xQuicEndpointPinPeer(client, host, xQuicEndpointPort(server)), xErrno_Busy);

  Pair second;
  connect_pair(second);
  ASSERT_NE(second.client, nullptr);
  ASSERT_NE(second.server, nullptr);
  EXPECT_NE(second.client_events & xQuicEvent_Connected, 0u);
  EXPECT_EQ(xQuicConnStatus(first.client), xErrno_Ok);
  EXPECT_NE(first.client, second.client);

  xQuicStream first_stream = nullptr;
  ASSERT_EQ(xQuicConnOpen(first.client, xQuicDirection_Bidi, &first_stream), xErrno_Ok);
  const char first_message[]  = "first connection remains usable";
  const char second_message[] = "second connection also works";
  ASSERT_TRUE(write_all(first_stream, first_message, sizeof(first_message) - 1));
  xQuicStream second_stream = nullptr;
  ASSERT_EQ(xQuicConnOpen(second.client, xQuicDirection_Bidi, &second_stream), xErrno_Ok);
  ASSERT_TRUE(write_all(second_stream, second_message, sizeof(second_message) - 1));
  xQuicStream accepted_first = nullptr;
  ASSERT_TRUE(wait([&]() {
    return xQuicConnAccept(first.server, xQuicDirection_Bidi, &accepted_first) == xErrno_Ok;
  }));
  xQuicStream accepted_second = nullptr;
  ASSERT_TRUE(wait([&]() {
    return xQuicConnAccept(second.server, xQuicDirection_Bidi, &accepted_second) == xErrno_Ok;
  }));
  EXPECT_EQ(read_exact(accepted_first, sizeof(first_message) - 1), first_message);
  EXPECT_EQ(read_exact(accepted_second, sizeof(second_message) - 1), second_message);
  ASSERT_EQ(xQuicStreamFinish(first_stream), xErrno_Ok);
  ASSERT_EQ(xQuicStreamFinish(second_stream), xErrno_Ok);
  xQuicStreamDestroy(accepted_second);
  xQuicStreamDestroy(second_stream);
  xQuicStreamDestroy(accepted_first);
  xQuicStreamDestroy(first_stream);
}

TEST_F(QuicTest, BidiAndUniStreamsDeliverPayloadAndHalfClose) {
  bind_server();
  bind_trusted_client();
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);

  xQuicStream client_bidi = nullptr;
  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Bidi, &client_bidi), xErrno_Ok);
  ASSERT_TRUE(write_all(client_bidi, "request", 7));
  ASSERT_EQ(xQuicStreamFinish(client_bidi), xErrno_Ok);
  xQuicStream server_bidi = nullptr;
  ASSERT_TRUE(wait([&]() {
    return xQuicConnAccept(pair.server, xQuicDirection_Bidi, &server_bidi) == xErrno_Ok;
  }));
  EXPECT_EQ(read_exact(server_bidi, 8), "request");

  ASSERT_TRUE(write_all(server_bidi, "response", 8));
  ASSERT_EQ(xQuicStreamFinish(server_bidi), xErrno_Ok);
  EXPECT_EQ(read_exact(client_bidi, 9), "response");

  xQuicStream send = nullptr;
  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Uni, &send), xErrno_Ok);
  ASSERT_TRUE(write_all(send, "one way", 7));
  ASSERT_EQ(xQuicStreamFinish(send), xErrno_Ok);
  xQuicStream recv = nullptr;
  ASSERT_TRUE(
    wait([&]() { return xQuicConnAccept(pair.server, xQuicDirection_Uni, &recv) == xErrno_Ok; }));
  size_t count = 99;
  char   byte;
  EXPECT_EQ(xQuicStreamRead(send, &byte, 1, &count), xErrno_InvalidArg);
  EXPECT_EQ(count, 0u);
  EXPECT_EQ(xQuicStreamWrite(recv, &byte, 1, &count), xErrno_InvalidArg);
  EXPECT_EQ(xQuicStreamConsume(recv, 8), xErrno_InvalidArg);
  EXPECT_EQ(xQuicStreamStop(recv, UINT64_MAX), xErrno_InvalidArg);
  EXPECT_EQ(read_exact(recv, 8), "one way");

  xQuicStreamDestroy(send);
  xQuicStreamDestroy(recv);
  xQuicStreamDestroy(server_bidi);
  xQuicStreamDestroy(client_bidi);
}

TEST_F(QuicTest, AuthenticationAndAlpnFailuresAreNotAccepted) {
  const char *wrong_alpn[] = {"other-protocol", nullptr};
  const char *names[]      = {nullptr, "wrong.example", "localhost"};
  for (size_t index = 0; index < 3; ++index) {
    SCOPED_TRACE(index);
    bind_server();
    if (index == 0) {
      xTlsConf untrusted = {};
      untrusted.alpn     = kAlpn;
      bind_client(untrusted);
    } else if (index == 1)
      bind_trusted_client();
    else
      bind_trusted_client(nullptr, wrong_alpn);
    Pair pair;
    connect_pair(pair, names[index]);
    ASSERT_NE(pair.client, nullptr);
    EXPECT_TRUE(failed(pair.client));
    EXPECT_EQ(xQuicConnError(pair.client).kind, xQuicError_Tls);
    EXPECT_EQ(pair.server, nullptr);
    xQuicConn pending = nullptr;
    EXPECT_EQ(xQuicEndpointAccept(server, &pending), xErrno_Again);
    EXPECT_EQ(pending, nullptr);
    xQuicEndpointDestroy(client);
    xQuicEndpointDestroy(server);
    client = nullptr;
    server = nullptr;
  }
}

TEST_F(QuicTest, MutualTlsUsesServerAlpnPreference) {
  mutual_tls(true);
}

TEST_F(QuicTest, MissingClientCertificateIsNotAccepted) {
  mutual_tls(false);
}

TEST_F(QuicTest, MutualTlsVerifiesNumericIpv6Address) {
  int fd = socket(AF_INET6, SOCK_DGRAM, 0);
  if (fd < 0) GTEST_SKIP() << "IPv6 is unavailable";
  sockaddr_in6 address = {};
  address.sin6_family  = AF_INET6;
  address.sin6_addr    = in6addr_loopback;
  int result           = bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address));
  close(fd);
  if (result) GTEST_SKIP() << "IPv6 loopback is unavailable";
  host = "::1";
  mutual_tls(true);
}

struct ClosingContext {
  xQuicEndpoint endpoint = nullptr;
  xQuicConn     conn     = nullptr;
  xQuicConn     server   = nullptr;
  bool          closed   = false;
};

void close_pair_when_ready(ClosingContext *context) {
  if (!context->conn || !context->server || context->closed ||
      xQuicConnStatus(context->conn) != xErrno_Ok)
    return;
  xQuicConnSetNotify(context->conn, nullptr, nullptr);
  xQuicEndpointSetNotify(context->endpoint, nullptr, nullptr);
  ASSERT_EQ(xQuicConnClose(context->conn, 7, "callback close"), xErrno_Ok);
  ASSERT_EQ(xQuicConnClose(context->server, 7, "callback close"), xErrno_Ok);
  xQuicConnDestroy(context->conn);
  xQuicConnDestroy(context->server);
  context->conn   = nullptr;
  context->server = nullptr;
  context->closed = true;
}

void close_in_notify(void *arg, unsigned events) {
  if (!(events & xQuicEvent_Connected)) return;
  close_pair_when_ready(static_cast<ClosingContext *>(arg));
}

void close_accepted_in_notify(void *arg, unsigned events) {
  if (!(events & xQuicEvent_Readable)) return;
  ClosingContext *context = static_cast<ClosingContext *>(arg);
  if (xQuicEndpointAccept(context->endpoint, &context->server) != xErrno_Ok) return;
  close_pair_when_ready(context);
}

TEST_F(QuicTest, NotifyMayDestroyConnectionWithoutBreakingPeerSessions) {
  bind_server();
  bind_trusted_client();
  Pair survivor;
  connect_pair(survivor);
  ASSERT_NE(survivor.server, nullptr);

  ClosingContext closing;
  closing.endpoint = server;
  closing.conn     = connect();
  ASSERT_NE(closing.conn, nullptr);
  xQuicConnSetNotify(closing.conn, close_in_notify, &closing);
  xQuicEndpointSetNotify(server, close_accepted_in_notify, &closing);
  ASSERT_TRUE(wait([&]() { return closing.closed; }));
  ASSERT_NE(survivor.client, nullptr);
  EXPECT_EQ(xQuicConnStatus(survivor.client), xErrno_Ok);

  xQuicStream stream = nullptr;
  ASSERT_EQ(xQuicConnOpen(survivor.client, xQuicDirection_Bidi, &stream), xErrno_Ok);
  ASSERT_TRUE(write_all(stream, "alive", 5));
  xQuicStream peer = nullptr;
  ASSERT_TRUE(wait(
    [&]() { return xQuicConnAccept(survivor.server, xQuicDirection_Bidi, &peer) == xErrno_Ok; }));
  EXPECT_EQ(read_exact(peer, 5), "alive");
  xQuicStreamDestroy(peer);
  xQuicStreamDestroy(stream);
}

TEST_F(QuicTest, SmallWindowsRetryRefWritesAckAndReturnConsumedCredit) {
  xQuicOptions options          = {};
  options.stream_receive_window = 96;
  options.receive_window        = 256;
  options.stream_send_buffer    = 32;
  options.send_buffer           = 64;
  bind_server(&options);
  bind_trusted_client(&options);
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);
  xQuicStream send = nullptr;
  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Bidi, &send), xErrno_Ok);
  const char probe[] = "open";
  ASSERT_TRUE(write_all(send, probe, sizeof(probe) - 1));
  xQuicStream recv = nullptr;
  ASSERT_TRUE(
    wait([&]() { return xQuicConnAccept(pair.server, xQuicDirection_Bidi, &recv) == xErrno_Ok; }));
  std::string received = read_exact(recv, sizeof(probe) - 1);
  ASSERT_EQ(received, probe);

  ASSERT_TRUE(wait([&] { return xQuicStreamAcked(send) == received.size(); }));
  const std::string body(512, 'q');
  const std::string payload  = received + body;
  size_t            offset   = 0;
  unsigned          commits  = 0;
  unsigned          releases = 0;
  unsigned          events   = 0;
  bool              fin      = false;
  xQuicStreamSetNotify(send, notify, &events);
  bool completed = wait([&] {
    if (failed(pair.client) || failed(pair.server)) return true;
    if (offset < body.size()) {
      size_t written = 0;
      auto   err     = xQuicStreamWriteRef(
        send, body.data() + offset, body.size() - offset,
        [](void *arg) { ++*static_cast<unsigned *>(arg); }, &releases, &written);
      EXPECT_TRUE(err == xErrno_Ok || err == xErrno_Again);
      if (written) {
        ++commits;
        offset += written;
        if (offset == body.size()) EXPECT_EQ(xQuicStreamFinish(send), xErrno_Ok);
      }
      EXPECT_LE(xQuicStreamBuffered(send), options.stream_send_buffer);
      EXPECT_LE(xQuicConnBuffered(pair.client), options.send_buffer);
    }
    while (!fin) {
      const uint8_t *data = nullptr;
      size_t         size = 0;
      auto           err  = xQuicStreamPeek(recv, &data, &size);
      if (err == xErrno_Again) break;
      EXPECT_EQ(err, xErrno_Ok);
      if (err != xErrno_Ok) return true;
      if (size == 0) {
        fin = true;
        break;
      }
      received.append(reinterpret_cast<const char *>(data), size);
      if (xQuicStreamConsume(recv, size) != xErrno_Ok) return true;
    }
    return fin && xQuicStreamAcked(send) == payload.size();
  });
  xQuicStreamSetNotify(send, nullptr, nullptr);
  EXPECT_TRUE(completed);
  EXPECT_TRUE(fin);
  EXPECT_EQ(received, payload);
  EXPECT_GT(commits, 1u);
  EXPECT_EQ(releases, commits);
  EXPECT_NE(events & xQuicEvent_Acked, 0u);
  EXPECT_EQ(xQuicStreamAcked(send), payload.size());
  EXPECT_EQ(xQuicStreamBuffered(send), 0u);
  // If the transfer failed, release every borrowed span before leaving this scope.
  xQuicConnClose(pair.client, 0, nullptr);
  EXPECT_EQ(releases, commits);
  xQuicStreamDestroy(send);
  xQuicStreamDestroy(recv);
}

TEST_F(QuicTest, ParserDefersCreditAndReleasesItOnceAcrossStreams) {
  xQuicOptions options          = {};
  options.stream_receive_window = 64;
  options.receive_window        = 64;
  bind_server(&options);
  bind_trusted_client();
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);

  xQuicStream send = nullptr;
  xQuicStream recv = nullptr;
  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Bidi, &send), xErrno_Ok);
  const std::string body(128, 'x');
  ASSERT_TRUE(write_all(send, body.data(), body.size()));
  ASSERT_TRUE(
    wait([&] { return xQuicConnAccept(pair.server, xQuicDirection_Bidi, &recv) == xErrno_Ok; }));
  const uint8_t *data = nullptr;
  size_t         len  = 0;
  ASSERT_TRUE(wait([&] { return xQuicStreamPeek(recv, &data, &len) == xErrno_Ok && len == 64; }));
  EXPECT_EQ(xQuicStreamAdvance(recv, 65, 0), xErrno_InvalidArg);
  EXPECT_EQ(xQuicStreamAdvance(recv, 64, 65), xErrno_InvalidArg);
  ASSERT_EQ(xQuicStreamAdvance(recv, 64, 4), xErrno_Ok);
  EXPECT_EQ(xQuicStreamPeek(recv, &data, &len), xErrno_Again);
  EXPECT_EQ(xQuicStreamAdvance(recv, 0, 61), xErrno_InvalidArg);
  ASSERT_EQ(xQuicStreamAdvance(recv, 0, 60), xErrno_Ok);
  EXPECT_EQ(xQuicStreamAdvance(recv, 0, 1), xErrno_InvalidArg);
  ASSERT_TRUE(wait([&] { return xQuicStreamPeek(recv, &data, &len) == xErrno_Ok && len == 64; }));
  ASSERT_EQ(xQuicStreamAdvance(recv, 64, 0), xErrno_Ok);
  xQuicStreamDestroy(recv);
  xQuicStreamDestroy(send);

  // Dropping the parser returns its outstanding connection credit.
  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Uni, &send), xErrno_Ok);
  ASSERT_TRUE(write_all(send, "next", 4));
  ASSERT_TRUE(
    wait([&] { return xQuicConnAccept(pair.server, xQuicDirection_Uni, &recv) == xErrno_Ok; }));
  EXPECT_EQ(read_exact(recv, 4), "next");
  xQuicStreamDestroy(recv);
  xQuicStreamDestroy(send);
}

TEST_F(QuicTest, SnapshotsAndCancelledHandshakesDoNotConsumeAdmissionSlots) {
  xQuicOptions options    = {};
  options.max_connections = 1;
  bind_server(&options);
  bind_trusted_client(&options);
  for (int i = 0; i < 4; ++i)
    xQuicConnDestroy(connect());
  Pair first;
  connect_pair(first, nullptr);
  ASSERT_NE(first.server, nullptr);
  xQuicConn busy = nullptr;
  EXPECT_EQ(
    xQuicEndpointConnect(client, "127.0.0.1", xQuicEndpointPort(server), "localhost", &busy),
    xErrno_Busy);
  EXPECT_EQ(busy, nullptr);
  const uint64_t code = (UINT64_C(1) << 61) + 123;
  ASSERT_EQ(xQuicConnClose(first.client, code, "finished"), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return failed(first.server); }));
  Pair second;
  connect_pair(second);
  ASSERT_NE(second.server, nullptr);
  xQuicError error = xQuicConnError(first.server);
  EXPECT_TRUE(error.remote);
  EXPECT_EQ(error.kind, xQuicError_Application);
  EXPECT_EQ(error.code, code);
  EXPECT_EQ(error.reason_len, 8u);
  EXPECT_STREQ(error.reason, "finished");
}

TEST_F(QuicTest, ResetAndStopReleaseBorrowedCapacityWhileReverseSideRemainsOpen) {
  xQuicOptions options          = {};
  options.stream_receive_window = 16;
  options.receive_window        = 64;
  options.stream_send_buffer = options.send_buffer = 128;
  bind_server(&options);
  bind_trusted_client(&options);
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);

  for (bool remote : {false, true}) {
    SCOPED_TRACE(remote);
    xQuicStream sender = nullptr;
    xQuicStream other  = nullptr;
    ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Bidi, &sender), xErrno_Ok);
    ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Uni, &other), xErrno_Ok);
    unsigned releases     = 0;
    unsigned events       = 0;
    char     payload[128] = {};
    size_t   written      = 0;
    auto     release      = [](void *arg) { ++*static_cast<unsigned *>(arg); };
    ASSERT_EQ(xQuicStreamWriteRef(sender, payload, sizeof(payload), release, &releases, &written),
              xErrno_Ok);
    EXPECT_EQ(written, sizeof(payload));
    xQuicStreamSetNotify(other, notify, &events);
    EXPECT_EQ(xQuicStreamWriteRef(other, payload, 1, release, &releases, &written), xErrno_Again);
    EXPECT_EQ(written, 0u);
    xQuicStream peer = nullptr;
    ASSERT_TRUE(
      wait([&] { return xQuicConnAccept(pair.server, xQuicDirection_Bidi, &peer) == xErrno_Ok; }));
    EXPECT_EQ(releases, 0u);
    const uint64_t code = (UINT64_C(1) << 61) + 17;
    ASSERT_EQ(remote ? xQuicStreamStop(peer, code) : xQuicStreamReset(sender, code), xErrno_Ok);
    EXPECT_TRUE(wait(
      [&] {
        return xQuicStreamWriteError(sender).status && xQuicStreamReadError(peer).status &&
               (events & xQuicEvent_Writable);
      },
      1000));
    auto write_error = xQuicStreamWriteError(sender);
    auto read_error  = xQuicStreamReadError(peer);
    EXPECT_EQ(write_error.kind, remote ? xQuicError_Stopped : xQuicError_Reset);
    EXPECT_EQ(read_error.kind, write_error.kind);
    EXPECT_EQ(write_error.code, code);
    EXPECT_EQ(read_error.code, code);
    EXPECT_EQ(write_error.remote, remote);
    EXPECT_EQ(read_error.remote, !remote);
    EXPECT_EQ(releases, 1u);
    EXPECT_EQ(xQuicStreamBuffered(sender), 0u);
    EXPECT_EQ(xQuicConnBuffered(pair.client), 0u);
    EXPECT_EQ(xQuicStreamWriteCapacity(other), sizeof(payload));
    EXPECT_EQ(xQuicStreamWrite(other, "ok", 2, &written), xErrno_Ok);
    EXPECT_EQ(written, 2u);
    EXPECT_EQ(xQuicStreamFinish(other), xErrno_Ok);
    EXPECT_TRUE(write_all(peer, "still open", 10));
    EXPECT_EQ(xQuicStreamFinish(peer), xErrno_Ok);
    EXPECT_EQ(read_exact(sender, 11), "still open");
    EXPECT_TRUE(wait([&] { return xQuicConnBuffered(pair.client) == 0; }));
    xQuicStreamDestroy(peer);
    xQuicStreamDestroy(other);
    xQuicStreamDestroy(sender);
    EXPECT_EQ(releases, 1u);
  }
}

TEST_F(QuicTest, LastSenderKeepsItsTailAndFinAcrossScopeExit) {
  xQuicOptions options          = {};
  options.stream_receive_window = 64;
  options.receive_window        = 128;
  bind_server(&options);
  bind_trusted_client();
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);
  xQuicStream sender = nullptr;
  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Uni, &sender), xErrno_Ok);
  const std::string body(4096, 's');
  ASSERT_TRUE(write_all(sender, body.data(), body.size()));
  // The send queue still contains the entire payload. Destroying the owners
  // on this thread must restore the binding and keep the UDP socket alive.
  xEventLoopLeave();
  xQuicEndpointDestroy(client);
  client = nullptr;
  xQuicConnDestroy(pair.client);
  pair.client = nullptr;
  xQuicStreamDestroy(sender);
  EXPECT_EQ(xEventLoopCurrent(), nullptr);
  xEventLoopEnter(loop);
  xQuicStream receiver = nullptr;
  ASSERT_TRUE(
    wait([&] { return xQuicConnAccept(pair.server, xQuicDirection_Uni, &receiver) == xErrno_Ok; }));
  EXPECT_EQ(read_exact(receiver, body.size() + 1), body);
  ASSERT_TRUE(wait([&] { return failed(pair.server); }));
  EXPECT_EQ(xQuicConnError(pair.server).kind, xQuicError_Application);
  size_t n = 1;
  char   byte;
  EXPECT_EQ(xQuicStreamRead(receiver, &byte, 1, &n), xErrno_Ok);
  EXPECT_EQ(n, 0u);
  EXPECT_EQ(xQuicStreamStop(receiver, 1), xErrno_InvalidState);
  xQuicStreamDestroy(receiver);
}

TEST_F(QuicTest, HandshakeTimeoutAndNegotiatedIdleTimeoutExpire) {
  xQuicOptions options         = {};
  options.handshake_timeout_ms = 60;
  int fd                       = socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(fd, 0);
  sockaddr_in address     = {};
  address.sin_family      = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
  socklen_t address_len = sizeof(address);
  ASSERT_EQ(getsockname(fd, reinterpret_cast<sockaddr *>(&address), &address_len), 0);
  xTlsConf tls = {};
  tls.ca       = certificate.cert;
  tls.alpn     = kAlpn;
  bind_client(tls, &options);
  xQuicConn silent = nullptr;
  ASSERT_EQ(
    xQuicEndpointConnect(client, "127.0.0.1", ntohs(address.sin_port), "localhost", &silent),
    xErrno_Ok);
  EXPECT_TRUE(wait([&] { return failed(silent); }));
  EXPECT_EQ(xQuicConnError(silent).status, xErrno_Timeout);
  xQuicConnDestroy(silent);
  close(fd);
  xQuicEndpointDestroy(client);
  client = nullptr;

  options.handshake_timeout_ms = 2000;
  options.idle_timeout_ms      = 80;
  bind_server();
  bind_trusted_client(&options);
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);
  ASSERT_TRUE(wait([&] { return failed(pair.client); }));
  EXPECT_EQ(xQuicConnError(pair.client).status, xErrno_Timeout);
}

class DispatcherTest : public QuicTest {
protected:
  xQuicDispatcher dispatcher = nullptr;
  xQuicEndpoint   other      = nullptr;
  xEventLoop      paused     = nullptr;
  int             sender     = -1;
  int             alternate  = -1;

  void TearDown() override {
    if (sender >= 0) close(sender);
    if (alternate >= 0) close(alternate);
    xQuicEndpointDestroy(other);
    xQuicEndpointDestroy(server);
    server = nullptr;
    if (paused) xEventLoopDestroy(paused);
    xQuicDispatcherDestroy(dispatcher);
    QuicTest::TearDown();
  }

  xErrno join(size_t index, xQuicEndpoint *endpoint, const xQuicOptions *options = nullptr) {
    xTlsConf tls = {};
    tls.cert     = certificate.cert;
    tls.key      = certificate.key;
    tls.alpn     = kAlpn;
    return xQuicEndpointJoin(dispatcher, index, &tls, options, endpoint);
  }

  xQuicWorkerStats stats(size_t index) {
    xQuicWorkerStats value = {};
    EXPECT_EQ(xQuicDispatcherGetStats(dispatcher, index, &value), xErrno_Ok);
    return value;
  }
};

TEST_F(DispatcherTest, StartRequiresEveryWorkerAndRollsBackBadJoins) {
  EXPECT_EQ(xQuicDispatcherBind(host, 0, 0, 1, &dispatcher), xErrno_InvalidArg);
  EXPECT_EQ(xQuicDispatcherBind(host, 0, 1, 0, &dispatcher), xErrno_InvalidArg);
  EXPECT_EQ(xQuicDispatcherBind(host, 0, 2, SIZE_MAX, &dispatcher), xErrno_InvalidArg);
  ASSERT_EQ(xQuicDispatcherBind(host, 0, 2, 2, &dispatcher), xErrno_Ok);
  EXPECT_EQ(xQuicDispatcherStart(dispatcher), xErrno_InvalidState);
  EXPECT_EQ(join(2, &other), xErrno_InvalidArg);
  EXPECT_EQ(other, nullptr);
  ASSERT_EQ(join(0, &server), xErrno_Ok);
  EXPECT_EQ(join(0, &other), xErrno_InvalidState);
  EXPECT_EQ(other, nullptr);
  EXPECT_EQ(xQuicDispatcherStart(dispatcher), xErrno_InvalidState);
  ASSERT_EQ(join(1, &other), xErrno_Ok);
  EXPECT_EQ(xQuicEndpointPort(server), xQuicDispatcherPort(dispatcher));
  EXPECT_EQ(xQuicEndpointPort(other), xQuicEndpointPort(server));
  EXPECT_EQ(xQuicDispatcherStart(dispatcher), xErrno_Ok);
  EXPECT_EQ(xQuicDispatcherStart(dispatcher), xErrno_InvalidState);
}

TEST_F(DispatcherTest, IssuedCidsStayRoutableUntilTheSessionRetires) {
  ASSERT_EQ(xQuicDispatcherBind(host, 0, 2, 32, &dispatcher), xErrno_Ok);
  xQuicOptions options            = {};
  options.max_pending_connections = 1;
  options.max_connections         = 1;
  ASSERT_EQ(join(0, &server, &options), xErrno_Ok);
  ASSERT_EQ(join(1, &other, &options), xErrno_Ok);
  ASSERT_EQ(xQuicDispatcherStart(dispatcher), xErrno_Ok);
  bind_trusted_client();
  Pair a, b;
  connect_pair(a);
  ASSERT_NE(a.server, nullptr);
  std::swap(server, other);
  connect_pair(b);
  ASSERT_NE(b.server, nullptr);
  // The original DCID, the server's initial CID and new CIDs issued by
  // the handshake must all remain routable after admission stops.
  ASSERT_TRUE(wait([&] { return stats(0).routes > 2 && stats(1).routes > 2; }));
  xQuicDispatcherDrain(dispatcher);
  for (size_t i = 0; i < 2; ++i) {
    const auto s = stats(i);
    EXPECT_EQ(s.assignments, 1u);
    EXPECT_EQ(s.active, 1u);
    EXPECT_EQ(s.pending, 0u);
    EXPECT_EQ(s.dropped, 0u);
  }
  xQuicStream send = nullptr, recv = nullptr;
  ASSERT_EQ(xQuicConnOpen(a.client, xQuicDirection_Uni, &send), xErrno_Ok);
  EXPECT_TRUE(write_all(send, "drain", 5));
  EXPECT_TRUE(
    wait([&] { return xQuicConnAccept(a.server, xQuicDirection_Uni, &recv) == xErrno_Ok; }));
  if (recv) EXPECT_EQ(read_exact(recv, 5), "drain");
  xQuicStreamDestroy(recv);
  xQuicStreamDestroy(send);
  xQuicEndpointClose(other);
  EXPECT_EQ(stats(0).active, 0u);
  EXPECT_EQ(stats(0).routes, 0u);
  EXPECT_EQ(stats(1).active, 1u);
  EXPECT_EQ(xQuicConnStatus(b.server), xErrno_Ok);
  xQuicEndpointClose(server);
  EXPECT_EQ(stats(1).routes, 0u);
}

// Model a NAT rebinding with a pair of loopback sockets. The client sees
// one address throughout. The server sees the sender's source port change.
struct RebindingPeer {
  xSocket     front   = nullptr;
  xSocket     back    = nullptr;
  sockaddr_in client  = {};
  sockaddr_in server  = {};
  bool        rebound = false;

  ~RebindingPeer() {
    xSocketDestroy(front);
    xSocketDestroy(back);
  }

  static void forward(xSocket socket, xEventMask, void *arg) {
    auto       &peer = *static_cast<RebindingPeer *>(arg);
    uint8_t     bytes[2048];
    sockaddr_in source = {};
    socklen_t   len    = sizeof(source);
    auto        n =
      xSocketRecvFrom(socket, bytes, sizeof(bytes), reinterpret_cast<sockaddr *>(&source), &len);
    if (n <= 0) return;
    const bool reply       = source.sin_port == peer.server.sin_port;
    auto      &destination = reply ? peer.client : peer.server;
    xSocket    out         = reply || !peer.rebound ? peer.front : peer.back;
    EXPECT_EQ(xSocketSendTo(out, bytes, static_cast<size_t>(n),
                            reinterpret_cast<sockaddr *>(&destination), sizeof(destination)),
              n);
  }

  uint16_t open(uint16_t from, uint16_t to) {
    client.sin_family      = AF_INET;
    client.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    server                 = client;
    client.sin_port        = htons(from);
    server.sin_port        = htons(to);
    front =
      xSocketCreate(AF_INET, SOCK_DGRAM, 0, xEvent_Read | xEvent_LevelTriggered, forward, this);
    back =
      xSocketCreate(AF_INET, SOCK_DGRAM, 0, xEvent_Read | xEvent_LevelTriggered, forward, this);
    if (!front || !back) return 0;
    sockaddr_in local = client;
    local.sin_port    = 0;
    socklen_t len     = sizeof(local);
    auto     *addr    = reinterpret_cast<sockaddr *>(&local);
    if (bind(xSocketFd(front), addr, len) || bind(xSocketFd(back), addr, len) ||
        getsockname(xSocketFd(front), addr, &len))
      return 0;
    return ntohs(local.sin_port);
  }
};

TEST_F(DispatcherTest, EstablishedSessionKeepsItsOwnerWhenThePeerPortChanges) {
  ASSERT_EQ(xQuicDispatcherBind(host, 0, 2, 32, &dispatcher), xErrno_Ok);
  ASSERT_EQ(join(0, &server), xErrno_Ok);
  ASSERT_EQ(join(1, &other), xErrno_Ok);
  ASSERT_EQ(xQuicDispatcherStart(dispatcher), xErrno_Ok);
  bind_trusted_client();
  RebindingPeer peer;
  auto          port = peer.open(xQuicEndpointPort(client), xQuicDispatcherPort(dispatcher));
  ASSERT_NE(port, 0);
  Pair pair;
  ASSERT_EQ(xQuicEndpointConnect(client, host, port, "localhost", &pair.client), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return xQuicEndpointAccept(server, &pair.server) == xErrno_Ok; }));
  ASSERT_EQ(xQuicConnStatus(pair.client), xErrno_Ok);
  xQuicStream send = nullptr, recv = nullptr;
  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Uni, &send), xErrno_Ok);
  EXPECT_TRUE(write_all(send, "before", 6));
  EXPECT_TRUE(
    wait([&] { return xQuicConnAccept(pair.server, xQuicDirection_Uni, &recv) == xErrno_Ok; }));
  if (recv) {
    EXPECT_EQ(read_exact(recv, 6), "before");
    peer.rebound = true;
    xQuicDispatcherDrain(dispatcher);
    EXPECT_TRUE(write_all(send, "after", 5));
    EXPECT_EQ(read_exact(recv, 5), "after");
    EXPECT_TRUE(wait([&] { return xQuicStreamAcked(send) == 11; }));
    EXPECT_EQ(stats(0).assignments, 1u);
    EXPECT_EQ(stats(1).delivered, 0u);
  }
  xQuicStreamDestroy(recv);
  xQuicStreamDestroy(send);
}

TEST_F(DispatcherTest, OneSlotWriterResumesAndSurvivesDispatcherShutdown) {
  ASSERT_EQ(xQuicDispatcherBind(host, 0, 1, 1, &dispatcher), xErrno_Ok);
  paused = xEventLoopCreate();
  ASSERT_NE(paused, nullptr);
  xEventLoopEnter(paused);
  const auto joined = join(0, &server);
  xEventLoopLeave();
  ASSERT_EQ(joined, xErrno_Ok);
  ASSERT_EQ(xQuicDispatcherStart(dispatcher), xErrno_Ok);
  bind_trusted_client();
  Pair pair;
  pair.client = connect();
  ASSERT_NE(pair.client, nullptr);
  // Alternate the loops explicitly. A full one-slot send queue must not
  // block the protocol worker that is trying to send the next packet.
  const uint64_t deadline = xMonoMs() + 5000;
  while (!pair.server && xMonoMs() < deadline) {
    xEventLoopRun(loop, X_RUN_NOWAIT);
    xEventLoopEnter(paused);
    xEventLoopRun(paused, X_RUN_NOWAIT);
    auto accepted = xQuicEndpointAccept(server, &pair.server);
    xEventLoopLeave();
    ASSERT_TRUE(accepted == xErrno_Again || accepted == xErrno_Ok);
  }
  ASSERT_NE(pair.server, nullptr);
  EXPECT_EQ(xQuicConnStatus(pair.client), xErrno_Ok);
  EXPECT_EQ(stats(0).peak_outgoing, 1u);
  EXPECT_EQ(stats(0).send_errors, 0u);
  xQuicDispatcherDestroy(dispatcher);
  dispatcher = nullptr;
  xEventLoopEnter(paused);
  xEventLoopRun(paused, X_RUN_NOWAIT);
  EXPECT_EQ(xQuicConnStatus(pair.server), xErrno_InvalidState);
  xEventLoopLeave();
}

TEST_F(DispatcherTest, RetransmissionsRespectReservationsAndCancelledPostsFreeTheRing) {
  // Capture a genuine client Initial before the dispatcher sees it.
  sender    = socket(AF_INET, SOCK_DGRAM, 0);
  alternate = socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(sender, 0);
  ASSERT_GE(alternate, 0);
  sockaddr_in addr     = {};
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  auto     *peer       = reinterpret_cast<sockaddr *>(&addr);
  socklen_t len        = sizeof(addr);
  ASSERT_EQ(bind(sender, peer, len), 0);
  ASSERT_EQ(getsockname(sender, peer, &len), 0);
  bind_trusted_client();
  Pair pair;
  ASSERT_EQ(xQuicEndpointConnect(client, host, ntohs(addr.sin_port), "localhost", &pair.client),
            xErrno_Ok);
  uint8_t initial[2048];
  ssize_t size = 0;
  ASSERT_TRUE(wait([&] {
    size = recv(sender, initial, sizeof(initial), MSG_DONTWAIT);
    return size > 0;
  }));
  ASSERT_GE(size, 1200);

  constexpr size_t kCapacity = 2;
  ASSERT_EQ(xQuicDispatcherBind(host, 0, 2, kCapacity, &dispatcher), xErrno_Ok);
  paused = xEventLoopCreate();
  ASSERT_NE(paused, nullptr);
  xEventLoopEnter(paused);
  auto rc = join(0, &server);
  xEventLoopLeave();
  ASSERT_EQ(rc, xErrno_Ok);
  ASSERT_EQ(join(1, &other), xErrno_Ok);
  ASSERT_EQ(xQuicDispatcherStart(dispatcher), xErrno_Ok);
  addr.sin_port = htons(xQuicDispatcherPort(dispatcher));

  // A changed source port must not change the CID owner. The paused
  // worker cannot claim its reservation or make queue space yet.
  for (size_t i = 0; i <= kCapacity; ++i) {
    int fd = i == 0 ? sender : alternate;
    ASSERT_EQ(sendto(fd, initial, static_cast<size_t>(size), 0, peer, len), size);
  }
  ASSERT_TRUE(wait([&] { return stats(0).dropped == 1; }));
  auto s = stats(0);
  EXPECT_EQ(s.assignments, 1u);
  EXPECT_EQ(s.active, 1u);
  EXPECT_EQ(s.pending, 1u);
  EXPECT_EQ(s.routes, 1u);
  EXPECT_EQ(s.queued, kCapacity);
  EXPECT_EQ(s.peak_queued, kCapacity);
  EXPECT_EQ(s.posts, 1u);
  EXPECT_EQ(stats(1).assignments, 0u);

  xEventLoopDestroy(paused);
  paused = nullptr;
  s      = stats(0);
  EXPECT_EQ(s.dropped, kCapacity + 1);
  EXPECT_EQ(s.delivered, 0u);
  EXPECT_EQ(s.queued, 0u);
  EXPECT_EQ(s.routes, 0u);
  EXPECT_EQ(s.pending, 0u);
  EXPECT_EQ(s.active, 0u);
  // The rolled-back DCID is eligible for admission on the surviving worker.
  ASSERT_EQ(sendto(sender, initial, static_cast<size_t>(size), 0, peer, len), size);
  ASSERT_TRUE(wait([&] { return stats(1).delivered == 1; }));
  EXPECT_EQ(stats(1).assignments, 1u);
}

} // namespace
