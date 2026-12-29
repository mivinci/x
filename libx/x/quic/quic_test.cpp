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

    void observe() {
      client_events = server_events = 0;
      xQuicConnSetNotify(client, notify, &client_events);
      xQuicConnSetNotify(server, notify, &server_events);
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
  options.idle_timeout_ms = 0;
  options.datagram_queue  = SIZE_MAX;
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

TEST_F(QuicTest, DatagramsRequireLocalEnablementAndPeerReceiveSupport) {
  bind_server();
  xQuicOptions options   = {};
  options.datagram_queue = 1;
  bind_trusted_client(&options);
  Pair pair;
  pair.client = connect();
  ASSERT_NE(pair.client, nullptr);
  EXPECT_EQ(xQuicConnMaxDatagramSize(pair.client), 0u);
  EXPECT_EQ(xQuicConnSendDatagram(pair.client, nullptr, 0), xErrno_Again);
  ASSERT_TRUE(wait([&] { return xQuicEndpointAccept(server, &pair.server) == xErrno_Ok; }));
  ASSERT_EQ(xQuicConnStatus(pair.client), xErrno_Ok);
  EXPECT_EQ(xQuicConnMaxDatagramSize(pair.client), 0u);
  EXPECT_EQ(xQuicConnMaxDatagramSize(pair.server), 0u);
  EXPECT_EQ(xQuicConnSendDatagram(pair.client, "a", 1), xErrno_NotSupported);
  EXPECT_EQ(xQuicConnSendDatagram(pair.server, nullptr, 0), xErrno_NotSupported);
  size_t size = 99;
  EXPECT_EQ(xQuicConnRecvDatagram(pair.server, nullptr, 0, &size), xErrno_NotSupported);
  EXPECT_EQ(size, 0u);
  EXPECT_EQ(xQuicConnRecvDatagram(pair.client, nullptr, 0, &size), xErrno_Again);
  EXPECT_EQ(xQuicConnStatus(pair.server), xErrno_Ok);
}

TEST_F(QuicTest, DatagramsAreAtomicAndSignalSpaceAndArrivalIndependently) {
  xQuicOptions options   = {};
  options.datagram_queue = 1;
  bind_server(&options);
  bind_trusted_client(&options);
  ASSERT_EQ(xQuicEndpointPinPeer(client, host, xQuicEndpointPort(server)), xErrno_Ok);
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);
  pair.observe();

  const size_t limit = xQuicConnMaxDatagramSize(pair.client);
  ASSERT_GT(limit, 1u);
  ASSERT_GT(xQuicConnMaxDatagramSize(pair.server), 0u);
  std::string payload(limit + 1, 'd');
  payload[0] = '\0';
  EXPECT_EQ(xQuicConnSendDatagram(pair.client, nullptr, 1), xErrno_InvalidArg);
  EXPECT_EQ(xQuicConnSendDatagram(pair.client, payload.data(), limit + 1), xErrno_InvalidArg);
  ASSERT_EQ(xQuicConnSendDatagram(pair.client, payload.data(), limit), xErrno_Ok);
  payload[1] = 'x';
  EXPECT_EQ(xQuicConnSendDatagram(pair.client, nullptr, 0), xErrno_Again);
  EXPECT_EQ(xQuicConnBuffered(pair.client), 0u);
  ASSERT_EQ(xQuicConnSendDatagram(pair.server, nullptr, 0), xErrno_Ok);
  EXPECT_EQ(xQuicConnSendDatagram(pair.server, "x", 1), xErrno_Again);
  const unsigned ready = xQuicEvent_Datagram | xQuicEvent_Writable;
  ASSERT_TRUE(wait([&] { return (pair.client_events & pair.server_events & ready) == ready; }));
  EXPECT_EQ((pair.client_events | pair.server_events) & xQuicEvent_Readable, 0u);

  size_t         size = 99;
  const uint8_t *view = nullptr;
  ASSERT_EQ(xQuicConnPeekDatagram(pair.client, &view, &size), xErrno_Ok);
  EXPECT_EQ(size, 0u);
  EXPECT_EQ(xQuicConnRecvDatagram(pair.client, nullptr, 0, &size), xErrno_Ok);
  EXPECT_EQ(size, 0u);
  EXPECT_EQ(xQuicConnRecvDatagram(pair.client, nullptr, 0, &size), xErrno_Again);
  std::string received(limit, '?');
  EXPECT_EQ(xQuicConnRecvDatagram(pair.server, nullptr, 0, &size), xErrno_InvalidArg);
  EXPECT_EQ(size, limit);
  EXPECT_EQ(xQuicConnRecvDatagram(pair.server, &received[0], limit - 1, &size), xErrno_InvalidArg);
  EXPECT_EQ(size, limit);
  EXPECT_EQ(received, std::string(limit, '?'));
  ASSERT_EQ(xQuicConnPeekDatagram(pair.server, &view, &size), xErrno_Ok);
  ASSERT_EQ(size, limit);
  EXPECT_EQ(view[1], 'd');
  ASSERT_EQ(xQuicConnRecvDatagram(pair.server, &received[0], limit, &size), xErrno_Ok);
  EXPECT_EQ(size, limit);
  payload[1] = 'd';
  EXPECT_EQ(received, payload.substr(0, limit));
  EXPECT_EQ(xQuicConnRecvDatagram(pair.server, nullptr, 0, &size), xErrno_Again);
  EXPECT_EQ(size, 0u);

  pair.server_events = 0;
  ASSERT_EQ(xQuicConnSendDatagram(pair.client, nullptr, 0), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return pair.server_events & xQuicEvent_Datagram; }));
  EXPECT_EQ(xQuicConnConsumeDatagram(pair.server), xErrno_Ok);
  EXPECT_EQ(xQuicConnConsumeDatagram(pair.server), xErrno_Again);
  EXPECT_EQ(xQuicConnPeekDatagram(pair.server, &view, &size), xErrno_Again);
  EXPECT_EQ(view, nullptr);
  EXPECT_EQ(size, 0u);
}

TEST_F(QuicTest, DatagramOverflowKeepsHeadAndBusySenderAllowsStreamProgress) {
  xQuicOptions options   = {};
  options.datagram_queue = 2;
  bind_server(&options);
  options.datagram_queue = 16;
  bind_trusted_client(&options);
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);
  pair.observe();
  ASSERT_EQ(xQuicConnSendDatagram(pair.client, "a", 1), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return pair.server_events & xQuicEvent_Datagram; }));
  pair.server_events = 0;
  ASSERT_EQ(xQuicConnSendDatagram(pair.client, "b", 1), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return pair.server_events & xQuicEvent_Datagram; }));

  // Keep both receive slots occupied and replenish the send ring every turn.
  // The reliable write must reach its ACK while DATAGRAMs are still queued.
  for (size_t i = 0; i < options.datagram_queue; ++i)
    ASSERT_EQ(xQuicConnSendDatagram(pair.client, "c", 1), xErrno_Ok);
  ASSERT_EQ(xQuicConnSendDatagram(pair.client, "c", 1), xErrno_Again);
  xQuicStream stream = nullptr;
  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Uni, &stream), xErrno_Ok);
  const std::string body(4096, 's');
  ASSERT_TRUE(write_all(stream, body.data(), body.size()));
  size_t refilled = 0;
  EXPECT_TRUE(wait([&] {
    for (size_t i = 0; i < options.datagram_queue; ++i) {
      auto err = xQuicConnSendDatagram(pair.client, "c", 1);
      if (err == xErrno_Again) break;
      EXPECT_EQ(err, xErrno_Ok);
      if (err) return true;
      ++refilled;
    }
    return xQuicStreamAcked(stream) == body.size();
  }));
  EXPECT_GT(refilled, 0u);
  EXPECT_EQ(xQuicStreamAcked(stream), body.size());
  xQuicStreamDestroy(stream);
  char   byte = 0;
  size_t size = 0;
  ASSERT_EQ(xQuicConnRecvDatagram(pair.server, &byte, 1, &size), xErrno_Ok);
  EXPECT_EQ(byte, 'a');
  EXPECT_EQ(size, 1u);
  ASSERT_EQ(xQuicConnRecvDatagram(pair.server, &byte, 1, &size), xErrno_Ok);
  EXPECT_EQ(byte, 'b');
  EXPECT_EQ(size, 1u);
  EXPECT_EQ(xQuicConnRecvDatagram(pair.server, &byte, 1, &size), xErrno_Again);
  EXPECT_EQ(xQuicConnStatus(pair.server), xErrno_Ok);
}

TEST_F(QuicTest, DroppingDatagramsLeavesRetainedStreamUsable) {
  xQuicOptions options   = {};
  options.datagram_queue = 1;
  bind_server(&options);
  bind_trusted_client(&options);
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);
  pair.observe();
  xQuicStream stream = nullptr;
  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Uni, &stream), xErrno_Ok);
  ASSERT_EQ(xQuicConnSendDatagram(pair.server, "unread", 6), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return pair.client_events & xQuicEvent_Datagram; }));
  ASSERT_EQ(xQuicConnSendDatagram(pair.client, "unsent", 6), xErrno_Ok);
  xQuicConnDestroy(pair.client);
  pair.client = nullptr;
  ASSERT_EQ(xQuicConnSendDatagram(pair.server, "late", 4), xErrno_Ok);
  ASSERT_TRUE(write_all(stream, "alive", 5));
  ASSERT_TRUE(wait([&] { return xQuicStreamAcked(stream) == 5; }));
  size_t size = 0;
  EXPECT_EQ(xQuicConnRecvDatagram(pair.server, nullptr, 0, &size), xErrno_Again);
  xQuicStreamDestroy(stream);
  ASSERT_EQ(xQuicConnClose(pair.server, 0, nullptr), xErrno_Ok);
  EXPECT_EQ(xQuicConnMaxDatagramSize(pair.server), 0u);
  EXPECT_EQ(xQuicConnSendDatagram(pair.server, nullptr, 0), xErrno_InvalidState);
  EXPECT_EQ(xQuicConnRecvDatagram(pair.server, nullptr, 0, &size), xErrno_InvalidState);
}

TEST_F(QuicTest, LoopCancellationDiscardsQueuedDatagrams) {
  xQuicOptions options   = {};
  options.datagram_queue = 1;
  bind_server(&options);
  bind_trusted_client(&options);
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);
  pair.observe();
  ASSERT_EQ(xQuicConnSendDatagram(pair.client, "unread", 6), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return pair.server_events & xQuicEvent_Datagram; }));
  ASSERT_EQ(xQuicConnSendDatagram(pair.server, "unsent", 6), xErrno_Ok);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  loop = nullptr;
  EXPECT_NE(pair.server_events & xQuicEvent_Closed, 0u);
  EXPECT_EQ(xQuicConnMaxDatagramSize(pair.server), 0u);
  EXPECT_EQ(xQuicConnSendDatagram(pair.server, nullptr, 0), xErrno_Cancelled);
  size_t size = 99;
  EXPECT_EQ(xQuicConnRecvDatagram(pair.server, nullptr, 0, &size), xErrno_Cancelled);
  EXPECT_EQ(size, 0u);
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

TEST_F(QuicTest, WritableCallbackDropsLastSenderAndClosesSibling) {
  xQuicOptions options       = {};
  options.stream_send_buffer = 1;
  bind_server(&options);
  bind_trusted_client();
  Pair pair, sibling;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);
  connect_pair(sibling);
  ASSERT_NE(sibling.server, nullptr);

  struct Exchange {
    xQuicStream request;
    xQuicStream reply;
    xQuicConn  &other;

    ~Exchange() {
      xQuicStreamDestroy(reply);
      xQuicStreamDestroy(request);
    }

    static void writable(void *arg, unsigned events) {
      if (!(events & xQuicEvent_Writable)) return;
      auto  &self    = *static_cast<Exchange *>(arg);
      size_t written = 0;
      EXPECT_EQ(xQuicStreamWrite(self.reply, "b", 1, &written), xErrno_Ok);
      EXPECT_EQ(written, 1u);
      // Both connections have pending writes when the sibling closes.
      xQuicStream pending = nullptr;
      ASSERT_EQ(xQuicConnOpen(self.other, xQuicDirection_Uni, &pending), xErrno_Ok);
      EXPECT_EQ(xQuicStreamWrite(pending, "x", 1, &written), xErrno_Ok);
      EXPECT_EQ(written, 1u);
      xQuicStreamDestroy(pending);
      EXPECT_EQ(xQuicConnClose(self.other, 17, "sibling"), xErrno_Ok);
      xQuicConnDestroy(self.other);
      self.other = nullptr;
      xQuicStreamDestroy(self.reply);
      self.reply = nullptr;
    }
  } exchange{nullptr, nullptr, sibling.server};

  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Bidi, &exchange.request), xErrno_Ok);
  ASSERT_EQ(xQuicStreamFinish(exchange.request), xErrno_Ok);
  ASSERT_TRUE(wait([&] {
    return xQuicConnAccept(pair.server, xQuicDirection_Bidi, &exchange.reply) == xErrno_Ok;
  }));
  // Only the stream retains this connection when the first ACK restores credit.
  xQuicConnDestroy(pair.server);
  pair.server = nullptr;
  xQuicStreamSetNotify(exchange.reply, Exchange::writable, &exchange);
  size_t written = 0;
  ASSERT_EQ(xQuicStreamWrite(exchange.reply, "a", 1, &written), xErrno_Ok);
  ASSERT_EQ(written, 1u);
  ASSERT_EQ(xQuicStreamWrite(exchange.reply, "b", 1, &written), xErrno_Again);
  EXPECT_EQ(written, 0u);

  EXPECT_EQ(read_exact(exchange.request, 3), "ab");
  ASSERT_TRUE(wait([&] { return failed(pair.client) && failed(sibling.client); }));
  EXPECT_EQ(exchange.reply, nullptr);
  EXPECT_EQ(sibling.server, nullptr);
  const auto finished = xQuicConnError(pair.client);
  const auto closed   = xQuicConnError(sibling.client);
  EXPECT_TRUE(finished.remote);
  EXPECT_EQ(finished.kind, xQuicError_Application);
  EXPECT_EQ(finished.code, 0u);
  EXPECT_TRUE(closed.remote);
  EXPECT_EQ(closed.kind, xQuicError_Application);
  EXPECT_EQ(closed.code, 17u);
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

TEST_F(QuicTest, AbortGroupWakesBothHalvesAndLeavesOtherRequestsUsable) {
  xQuicOptions options       = {};
  options.stream_send_buffer = 8;
  bind_server(&options);
  bind_trusted_client();
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);

  constexpr uint64_t kGroup      = UINT64_MAX;
  constexpr uint64_t kCode       = (UINT64_C(1) << 62) - 1;
  xQuicStream        requests[2] = {};
  xQuicStream        replies[2]  = {};
  for (size_t i = 0; i < 2; ++i) {
    ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Bidi, &requests[i]), xErrno_Ok);
    ASSERT_TRUE(write_all(requests[i], "request", 7));
    ASSERT_TRUE(wait(
      [&] { return xQuicConnAccept(pair.server, xQuicDirection_Bidi, &replies[i]) == xErrno_Ok; }));
    EXPECT_EQ(read_exact(replies[i], 7), "request");
    ASSERT_EQ(xQuicStreamSetGroup(replies[i], kGroup), xErrno_Ok);
  }
  ASSERT_EQ(xQuicStreamSetGroup(replies[1], 0), xErrno_Ok);
  EXPECT_EQ(xQuicStreamSetGroup(nullptr, kGroup), xErrno_InvalidArg);
  EXPECT_EQ(xQuicConnAbortGroup(pair.server, 0, kCode), xErrno_InvalidArg);
  EXPECT_EQ(xQuicConnAbortGroup(pair.server, kGroup, kCode + 1), xErrno_InvalidArg);
  xEventLoopLeave();
  EXPECT_EQ(xQuicStreamSetGroup(replies[0], 0), xErrno_InvalidContext);
  EXPECT_EQ(xQuicConnAbortGroup(pair.server, kGroup, 0), xErrno_InvalidContext);
  xEventLoopEnter(loop);

  char     byte;
  size_t   count    = 0;
  unsigned releases = 0;
  unsigned events   = 0;
  xQuicStreamSetNotify(replies[0], notify, &events);
  EXPECT_EQ(xQuicStreamRead(replies[0], &byte, 1, &count), xErrno_Again);
  auto release = [](void *arg) { ++*static_cast<unsigned *>(arg); };
  ASSERT_EQ(xQuicStreamWriteRef(replies[0], "response", 8, release, &releases, &count), xErrno_Ok);
  EXPECT_EQ(count, 8u);
  EXPECT_EQ(xQuicStreamWrite(replies[0], "!", 1, &count), xErrno_Again);
  ASSERT_EQ(xQuicConnAbortGroup(pair.server, kGroup, kCode), xErrno_Ok);
  EXPECT_EQ(xQuicConnAbortGroup(pair.server, kGroup, 0), xErrno_Ok);
  EXPECT_EQ(events, 0u);
  EXPECT_EQ(releases, 1u);
  EXPECT_EQ(xQuicConnBuffered(pair.server), 0u);
  EXPECT_EQ(xQuicStreamRead(replies[0], &byte, 1, &count), xErrno_InvalidState);
  EXPECT_EQ(xQuicStreamWrite(replies[0], "!", 1, &count), xErrno_InvalidState);
  EXPECT_EQ(xQuicStreamReadError(replies[0]).kind, xQuicError_Stopped);
  EXPECT_EQ(xQuicStreamWriteError(replies[0]).kind, xQuicError_Reset);
  EXPECT_EQ(xQuicStreamReadError(replies[0]).code, kCode);
  EXPECT_EQ(xQuicStreamWriteError(replies[0]).code, kCode);
  const unsigned ready = xQuicEvent_Readable | xQuicEvent_Writable;
  EXPECT_TRUE(wait([&] {
    return (events & ready) == ready && xQuicStreamReadError(requests[0]).status &&
           xQuicStreamWriteError(requests[0]).status;
  }));
  const auto read  = xQuicStreamReadError(requests[0]);
  const auto write = xQuicStreamWriteError(requests[0]);
  EXPECT_EQ(read.kind, xQuicError_Reset);
  EXPECT_EQ(write.kind, xQuicError_Stopped);
  EXPECT_EQ(read.code, kCode);
  EXPECT_EQ(write.code, kCode);
  EXPECT_TRUE(read.remote);
  EXPECT_TRUE(write.remote);

  ASSERT_TRUE(write_all(replies[1], "ok", 2));
  ASSERT_EQ(xQuicStreamFinish(replies[1]), xErrno_Ok);
  EXPECT_EQ(read_exact(requests[1], 3), "ok");
  for (size_t i = 0; i < 2; ++i) {
    xQuicStreamDestroy(replies[i]);
    xQuicStreamDestroy(requests[i]);
  }
  EXPECT_EQ(releases, 1u);
}

TEST_F(QuicTest, AbortGroupPreservesReceivedFinAndCancelsUnidirectionalTails) {
  bind_server();
  xQuicOptions options          = {};
  options.stream_receive_window = 4;
  bind_trusted_client(&options);
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);

  // The peer has delivered the FIN, but the application still owns unread bytes.
  xQuicStream request = nullptr;
  xQuicStream reply   = nullptr;
  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Bidi, &request), xErrno_Ok);
  ASSERT_TRUE(write_all(request, "done", 4));
  ASSERT_EQ(xQuicStreamFinish(request), xErrno_Ok);
  ASSERT_TRUE(
    wait([&] { return xQuicConnAccept(pair.server, xQuicDirection_Bidi, &reply) == xErrno_Ok; }));
  ASSERT_TRUE(wait([&] { return xQuicStreamAcked(request) == 4; }));
  ASSERT_EQ(xQuicStreamSetGroup(reply, 1), xErrno_Ok);

  xQuicStream sender   = nullptr;
  xQuicStream receiver = nullptr;
  ASSERT_EQ(xQuicConnOpen(pair.server, xQuicDirection_Uni, &sender), xErrno_Ok);
  ASSERT_EQ(xQuicStreamSetGroup(sender, 1), xErrno_Ok);
  ASSERT_TRUE(write_all(sender, "blocked", 7));
  xQuicStreamDestroy(sender);
  ASSERT_TRUE(
    wait([&] { return xQuicConnAccept(pair.client, xQuicDirection_Uni, &receiver) == xErrno_Ok; }));
  ASSERT_GT(xQuicConnBuffered(pair.server), 0u);

  xQuicStream upload = nullptr;
  xQuicStream reader = nullptr;
  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Uni, &upload), xErrno_Ok);
  ASSERT_TRUE(write_all(upload, "data", 4));
  ASSERT_TRUE(
    wait([&] { return xQuicConnAccept(pair.server, xQuicDirection_Uni, &reader) == xErrno_Ok; }));
  ASSERT_EQ(xQuicStreamSetGroup(reader, 1), xErrno_Ok);
  ASSERT_EQ(xQuicConnAbortGroup(pair.server, 1, 42), xErrno_Ok);
  EXPECT_EQ(xQuicConnBuffered(pair.server), 0u);
  EXPECT_EQ(xQuicStreamReadError(reply).status, xErrno_Ok);
  EXPECT_EQ(xQuicStreamWriteError(reply).code, 42u);
  EXPECT_EQ(read_exact(reply, 5), "done");
  EXPECT_EQ(xQuicStreamReadError(reader).code, 42u);
  EXPECT_TRUE(wait([&] {
    return xQuicStreamReadError(receiver).code == 42 && xQuicStreamWriteError(upload).code == 42 &&
           xQuicStreamReadError(request).code == 42;
  }));
  EXPECT_EQ(xQuicStreamWriteError(request).status, xErrno_Ok);
  EXPECT_EQ(xQuicConnAbortGroup(pair.server, 1, 43), xErrno_Ok);
  EXPECT_EQ(xQuicConnStatus(pair.server), xErrno_Ok);
  xQuicStreamDestroy(reader);
  xQuicStreamDestroy(upload);
  xQuicStreamDestroy(receiver);
  xQuicStreamDestroy(reply);
  xQuicStreamDestroy(request);
}

TEST_F(QuicTest, GroupNotificationCanAbortAgainAndDestroyBothHandles) {
  bind_server();
  bind_trusted_client();
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);

  struct Observer {
    xQuicConn   conn;
    xQuicStream streams[2];
    unsigned    calls;

    static void ready(void *arg, unsigned events) {
      auto &self = *static_cast<Observer *>(arg);
      ++self.calls;
      EXPECT_NE(events & xQuicEvent_Readable, 0u);
      EXPECT_NE(events & xQuicEvent_Writable, 0u);
      EXPECT_EQ(xQuicConnAbortGroup(self.conn, 1, 8), xErrno_Ok);
      // The second stream's notification is still in the endpoint's ready list.
      for (auto &stream : self.streams) {
        EXPECT_EQ(xQuicStreamReadError(stream).code, 7u);
        EXPECT_EQ(xQuicStreamWriteError(stream).code, 7u);
        xQuicStreamDestroy(stream);
        stream = nullptr;
      }
    }
  };
  Observer observer = {};
  observer.conn     = pair.client;
  for (auto &stream : observer.streams) {
    ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Bidi, &stream), xErrno_Ok);
    ASSERT_EQ(xQuicStreamSetGroup(stream, 1), xErrno_Ok);
    xQuicStreamSetNotify(stream, Observer::ready, &observer);
  }
  ASSERT_EQ(xQuicConnAbortGroup(pair.client, 1, 7), xErrno_Ok);
  EXPECT_TRUE(wait([&] { return observer.calls != 0; }));
  EXPECT_EQ(observer.calls, 1u);
  EXPECT_EQ(xQuicConnStatus(pair.client), xErrno_Ok);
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

TEST_F(QuicTest, HandshakeUsesThePausedLoopDeadline) {
  // The bound server belongs to a different loop. Leave it idle so only
  // the client clock determines when the handshake can complete.
  bind_server();
  struct PausedLoop {
    xEventLoop handle = xEventLoopCreatePaused();
    ~PausedLoop() {
      if (handle) {
        xEventLoopLeave();
        xEventLoopDestroy(handle);
      }
    }
  } paused;
  ASSERT_NE(paused.handle, nullptr);
  xEventLoopEnter(paused.handle);
  auto clock = xEventLoopTestClock(paused.handle);
  xTestClockAdvanceNs(clock, 123456);
  xQuicOptions options         = {};
  options.handshake_timeout_ms = 2;
  bind_trusted_client(&options);
  Pair pair;
  pair.client = connect();
  ASSERT_NE(pair.client, nullptr);
  xEventLoopRun(paused.handle, X_RUN_NOWAIT);
  xTestClockAdvanceNs(clock, 1999999);
  xEventLoopRun(paused.handle, X_RUN_NOWAIT);
  EXPECT_EQ(xQuicConnStatus(pair.client), xErrno_Again);
  xTestClockAdvanceNs(clock, 1);
  xEventLoopRun(paused.handle, X_RUN_NOWAIT);
  EXPECT_EQ(xQuicConnStatus(pair.client), xErrno_Timeout);
}

TEST_F(QuicTest, BusySchedulerCannotHoldAnAckUntilTheApplicationReads) {
  // Simulate unrelated runnable tasks. The server observes the new stream
  // but leaves it in the accept queue until the sender recovers its credit.
  auto *scheduler  = xEventLoopGetScheduler(loop);
  scheduler->ready = [](void *) { return true; };
  scheduler->run   = [](void *, int) { return 1; };
  bind_server();
  xQuicOptions options       = {};
  options.stream_send_buffer = 1;
  bind_trusted_client(&options);
  Pair pair;
  connect_pair(pair);
  ASSERT_NE(pair.server, nullptr);
  pair.observe();

  struct Streams {
    xQuicStream sender   = nullptr;
    xQuicStream receiver = nullptr;
    ~Streams() {
      xQuicStreamDestroy(receiver);
      xQuicStreamDestroy(sender);
    }
  } streams;
  ASSERT_EQ(xQuicConnOpen(pair.client, xQuicDirection_Uni, &streams.sender), xErrno_Ok);
  ASSERT_TRUE(write_all(streams.sender, "a", 1));
  EXPECT_EQ(xQuicStreamWriteCapacity(streams.sender), 0u);
  ASSERT_TRUE(wait([&] { return xQuicStreamAcked(streams.sender) == 1; }));
  EXPECT_NE(pair.server_events & xQuicEvent_Readable, 0u);
  EXPECT_EQ(xQuicStreamWriteCapacity(streams.sender), 1u);
  ASSERT_EQ(xQuicConnAccept(pair.server, xQuicDirection_Uni, &streams.receiver), xErrno_Ok);
  EXPECT_EQ(read_exact(streams.receiver, 1), "a");
}

TEST_F(QuicTest, IdleDeadlineExpiresWhileOtherConnectionsKeepSending) {
  xQuicOptions options    = {};
  options.idle_timeout_ms = 200;
  bind_server();
  bind_trusted_client(&options);
  Pair pairs[3];
  for (auto &pair : pairs) {
    connect_pair(pair);
    ASSERT_NE(pair.server, nullptr);
  }
  auto &idle = pairs[1];
  idle.observe();

  struct Traffic {
    xQuicStream streams[2];
    size_t      sent;

    ~Traffic() {
      for (auto stream : streams)
        xQuicStreamDestroy(stream);
    }

    static void send(void *arg) {
      auto &self = *static_cast<Traffic *>(arg);
      for (auto stream : self.streams) {
        size_t written = 0;
        EXPECT_EQ(xQuicStreamWrite(stream, ".", 1, &written), xErrno_Ok);
        EXPECT_EQ(written, 1u);
      }
      ++self.sent;
    }
  } traffic = {};
  ASSERT_EQ(xQuicConnOpen(pairs[0].client, xQuicDirection_Uni, &traffic.streams[0]), xErrno_Ok);
  ASSERT_EQ(xQuicConnOpen(pairs[2].client, xQuicDirection_Uni, &traffic.streams[1]), xErrno_Ok);
  xTimer timer = xTimerStart(Traffic::send, &traffic, nullptr, 0, 20);
  ASSERT_NE(timer, nullptr);
  const bool expired =
    wait([&] { return idle.client_events & idle.server_events & xQuicEvent_Closed; });
  ASSERT_EQ(xTimerStop(timer), xErrno_Ok);
  ASSERT_TRUE(expired);
  EXPECT_EQ(xQuicConnStatus(idle.client), xErrno_Timeout);
  EXPECT_EQ(xQuicConnStatus(idle.server), xErrno_Timeout);
  EXPECT_GT(traffic.sent, 1u);
  for (auto stream : traffic.streams) {
    EXPECT_GT(xQuicStreamAcked(stream), 0u);
    ASSERT_TRUE(write_all(stream, "!", 1));
    EXPECT_TRUE(wait([&] { return xQuicStreamAcked(stream) == traffic.sent + 1; }));
  }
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

  void queue_reply(Pair &first, Pair &second);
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

TEST_F(DispatcherTest, CloseCallbackCanDetachBothWorkersInOneReceiveBatch) {
  ASSERT_EQ(xQuicDispatcherBind(host, 0, 2, 16, &dispatcher), xErrno_Ok);
  xQuicOptions options    = {};
  options.max_connections = 1;
  ASSERT_EQ(join(0, &server, &options), xErrno_Ok);
  ASSERT_EQ(join(1, &other, &options), xErrno_Ok);
  ASSERT_EQ(xQuicDispatcherStart(dispatcher), xErrno_Ok);
  bind_trusted_client();

  struct Shutdown {
    xQuicDispatcher &dispatcher;
    xQuicEndpoint   &first;
    xQuicEndpoint   &second;
    unsigned         closed;

    static void notify(void *arg, unsigned events) {
      if (!(events & xQuicEvent_Closed)) return;
      auto &self = *static_cast<Shutdown *>(arg);
      // Closing the other endpoint can synchronously notify its observer.
      if (++self.closed != 1) return;
      for (auto *endpoint : {&self.first, &self.second}) {
        xQuicEndpointClose(*endpoint);
        xQuicEndpointDestroy(*endpoint);
        *endpoint = nullptr;
      }
      xQuicDispatcherDestroy(self.dispatcher);
      self.dispatcher = nullptr;
    }
  } shutdown{dispatcher, server, other, 0};

  Pair pairs[2];
  for (auto &pair : pairs) {
    connect_pair(pair);
    ASSERT_NE(pair.server, nullptr);
    std::swap(server, other);
  }
  // Submit both closes before polling the shared socket. Either worker can run first.
  for (auto &pair : pairs) {
    xQuicConnSetNotify(pair.server, Shutdown::notify, &shutdown);
    ASSERT_EQ(xQuicConnClose(pair.client, 31, "stop"), xErrno_Ok);
  }
  ASSERT_TRUE(wait([&] { return shutdown.closed == 2; }));
  EXPECT_EQ(dispatcher, nullptr);
  for (auto &pair : pairs)
    EXPECT_EQ(xQuicConnStatus(pair.server), xErrno_InvalidState);
  EXPECT_TRUE(xQuicConnError(pairs[0].server).remote || xQuicConnError(pairs[1].server).remote);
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

void DispatcherTest::queue_reply(Pair &first, Pair &second) {
  paused = xEventLoopCreate();
  ASSERT_NE(paused, nullptr);
  xEventLoopEnter(paused);
  auto rc = xQuicDispatcherBind(host, 0, 1, 32, &dispatcher);
  xEventLoopLeave();
  ASSERT_EQ(rc, xErrno_Ok);

  // Run the listener on a separate loop, one turn per scheduler step.
  auto *scheduler    = xEventLoopGetScheduler(loop);
  scheduler->context = paused;
  scheduler->ready   = [](void *) { return true; };
  scheduler->run     = [](void *arg, int) {
    auto listener = static_cast<xEventLoop>(arg);
    xEventLoopEnter(listener);
    xEventLoopRun(listener, X_RUN_NOWAIT);
    xEventLoopLeave();
    return 1;
  };
  xQuicOptions options   = {};
  options.datagram_queue = 4;
  ASSERT_EQ(join(0, &server, &options), xErrno_Ok);
  xEventLoopEnter(paused);
  rc = xQuicDispatcherStart(dispatcher);
  xEventLoopLeave();
  ASSERT_EQ(rc, xErrno_Ok);
  bind_trusted_client(&options);
  connect_pair(first);
  ASSERT_NE(first.server, nullptr);
  connect_pair(second);
  ASSERT_NE(second.server, nullptr);

  first.observe();
  ASSERT_EQ(xQuicConnSendDatagram(first.client, "a", 1), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return first.server_events & xQuicEvent_Datagram; }));
  ASSERT_EQ(xQuicConnSendDatagram(first.server, "b", 1), xErrno_Ok);
  *scheduler = {};
}

TEST_F(DispatcherTest, StoppingListenerWhileReadersRunClosesBothConnections) {
  Pair first, second;
  ASSERT_NO_FATAL_FAILURE(queue_reply(first, second));
  xEventLoopEnter(paused);
  xQuicDispatcherDestroy(dispatcher);
  dispatcher = nullptr;
  xEventLoopLeave();
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(xQuicConnStatus(first.server), xErrno_InvalidState);
  EXPECT_EQ(xQuicConnStatus(second.server), xErrno_InvalidState);
}

TEST_F(DispatcherTest, PostingReplyDuringListenerTeardownObservesClosure) {
  Pair first, second;
  ASSERT_NO_FATAL_FAILURE(queue_reply(first, second));
  ASSERT_EQ(stats(0).outgoing, 0u);
  // The listener has stopped accepting posts but still owns the socket.
  // Let the worker try to publish its pending reply in that interval.
  auto *scheduler    = xEventLoopGetScheduler(paused);
  scheduler->context = loop;
  scheduler->destroy = [](void *arg) {
    auto worker = static_cast<xEventLoop>(arg);
    xEventLoopEnter(worker);
    xEventLoopRun(worker, X_RUN_NOWAIT);
    xEventLoopLeave();
  };
  xEventLoopDestroy(paused);
  paused = nullptr;
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(xQuicConnStatus(first.server), xErrno_InvalidState);
  EXPECT_EQ(xQuicConnStatus(second.server), xErrno_InvalidState);
}

TEST_F(DispatcherTest, FullOutputRingDeliversBlockedCloseAfterLastHandleDrops) {
  // Run the socket separately so the worker can fill more than one send batch.
  constexpr size_t kCapacity = 67;
  paused                     = xEventLoopCreate();
  ASSERT_NE(paused, nullptr);
  xEventLoopEnter(paused);
  auto rc = xQuicDispatcherBind(host, 0, 1, kCapacity, &dispatcher);
  xEventLoopLeave();
  ASSERT_EQ(rc, xErrno_Ok);
  struct Binding {
    xEventLoop       loop;
    xQuicDispatcher &dispatcher;

    ~Binding() {
      xEventLoopEnter(loop);
      xQuicDispatcherDestroy(dispatcher);
      dispatcher = nullptr;
      xEventLoopLeave();
    }

    static void poll(void *arg) {
      auto socket_loop = static_cast<xEventLoop>(arg);
      xEventLoopEnter(socket_loop);
      xEventLoopRun(socket_loop, X_RUN_NOWAIT);
      xEventLoopLeave();
    }
  } binding{paused, dispatcher};

  xQuicOptions options   = {};
  options.datagram_queue = kCapacity;
  ASSERT_EQ(join(0, &server, &options), xErrno_Ok);
  xEventLoopEnter(paused);
  rc = xQuicDispatcherStart(dispatcher);
  xEventLoopLeave();
  ASSERT_EQ(rc, xErrno_Ok);
  bind_trusted_client(&options);

  xTimer pump = xTimerStart(Binding::poll, paused, nullptr, 0, 1);
  ASSERT_NE(pump, nullptr);
  Pair pair;
  connect_pair(pair);
  ASSERT_EQ(xTimerStop(pump), xErrno_Ok);
  ASSERT_NE(pair.server, nullptr);
  for (size_t i = 0; i < kCapacity; ++i)
    ASSERT_EQ(xQuicConnSendDatagram(pair.server, ".", 1), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return stats(0).outgoing == kCapacity; }));

  // The close needs a returned slot. Its encoded bytes must outlive the worker.
  ASSERT_EQ(xQuicConnClose(pair.server, 23, "done"), xErrno_Ok);
  xQuicConnDestroy(pair.server);
  pair.server = nullptr;
  xQuicEndpointDestroy(server);
  server = nullptr;
  pump   = xTimerStart(Binding::poll, paused, nullptr, 0, 1);
  ASSERT_NE(pump, nullptr);
  const bool closed = wait([&] {
    const auto worker = stats(0);
    return failed(pair.client) && !worker.outgoing && !worker.routes;
  });
  ASSERT_EQ(xTimerStop(pump), xErrno_Ok);
  ASSERT_TRUE(closed);
  const auto error = xQuicConnError(pair.client);
  EXPECT_TRUE(error.remote);
  EXPECT_EQ(error.kind, xQuicError_Application);
  EXPECT_EQ(error.code, 23u);
  const auto worker = stats(0);
  EXPECT_EQ(worker.peak_outgoing, kCapacity);
  EXPECT_EQ(worker.send_errors, 0u);
  EXPECT_EQ(worker.active, 0u);
  EXPECT_EQ(worker.queued, 0u);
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
