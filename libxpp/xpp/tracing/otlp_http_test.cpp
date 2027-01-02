/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "otlp_http.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>

#include <xpp/event.h>
#include <xpp/http/test/server.h>
#include <xpp/io/error.h>
#include <xpp/net/addr.h>
#include <xpp/test.h>
#include <xpp/tracing/field.h>
#include <xpp/tracing/otlp.h>
#include <xpp/vec.h>

#include <x/base/error.h>
#include <x/base/event.h>
#include <x/base/socket.h>
#include <x/base/time.h>
#include <x/net/tcp.h>

namespace {

namespace tr = xpp::tracing;
using xpp::io::ErrorKind;

TEST(OtlpEndpointTest, RejectsMalformedOriginsAndEscapesBeforeExport) {
  for (const char *url :
       {"http://[bad]:4318", "http://[::1]junk", "http://::1:4318", "http://host:", "http://host:0",
        "http://[::1]:000", "http://host:65536", "http://127.0.0.1:4318/%zz", "http://host/%",
        "http://host/?q=%a", "http://host/path?q=%g0", "http://host/path#fragment",
        "http://host/path with space", "http://host/\r\n", "http://host/foo\\bar"}) {
    SCOPED_TRACE(url);
#if X_TRACING
    auto result = tr::otlp(url).open();
#else
    auto result = tr::_::otlp_endpoint(url);
#endif
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.unwrap_err().kind(), ErrorKind::InvalidInput);
  }
  const char embedded[] = "http://host/\0tail";
  EXPECT_TRUE(tr::_::otlp_endpoint(tr::Text(embedded, sizeof(embedded) - 1)).is_err());
}

TEST(OtlpEndpointTest, PreservesEscapedPathsAndQueries) {
  auto root = tr::_::otlp_endpoint("http://[::1]:4318/?q=%2f");
  ASSERT_TRUE(root);
  EXPECT_STREQ(root->c_str(), "http://[::1]:4318/v1/traces?q=%2f");
  auto custom = tr::_::otlp_endpoint("HTTP://collector:65535/foo%20bar?name=a%2Fb");
  ASSERT_TRUE(custom);
  EXPECT_STREQ(custom->c_str(), "HTTP://collector:65535/foo%20bar?name=a%2Fb");
  auto secure = tr::_::otlp_endpoint("https://collector?name=one?two");
#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
  ASSERT_TRUE(secure);
  EXPECT_STREQ(secure->c_str(), "https://collector/v1/traces?name=one?two");
#else
  ASSERT_TRUE(secure.is_err());
  EXPECT_EQ(secure.unwrap_err().raw_xerrno(), xErrno_NotSupported);
#endif
}

// The peer runs on the post's own loop. A full second request always gets a valid
// success, so an unwanted retry is visible in both the result and the POST count.
struct OtlpHttpTest : xpp::test::Fixture {
  xpp::EventLoop     loop;
  xpp::WaitScope     scope{loop};
  xTcpListener       listener = nullptr;
  xTcpConn           peer     = nullptr;
  tr::Text           reply;
  xpp::Vec<uint64_t> post_times;
  char               request[1024];
  size_t             used = 0;
  size_t             sent = 0;

  void set_up() override {
    listener = xTcpListenerCreate("127.0.0.1", 0, nullptr, accept_peer, this);
    ASSERT_TRUE(listener);
  }

  void tear_down() override {
    xTcpConnClose(peer);
    xTcpListenerDestroy(listener);
  }

  static void accept_peer(xTcpListener, xTcpConn conn, const sockaddr *, socklen_t, void *arg) {
    auto &test = *static_cast<OtlpHttpTest *>(arg);
    xTcpConnClose(test.peer);
    test.peer = conn;
    test.used = test.sent = 0;
    ASSERT_EQ(xSocketSetCallback(xTcpConnSocket(conn), exchange, arg), xErrno_Ok);
  }

  static void exchange(xSocket socket, xEventMask mask, void *arg) {
    auto &test = *static_cast<OtlpHttpTest *>(arg);
    if (mask & xEvent_Read) {
      const auto n =
        xTcpConnRecv(test.peer, test.request + test.used, sizeof(test.request) - test.used);
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
      ASSERT_GT(n, 0);
      test.used += static_cast<size_t>(n);
      // Wait for the entire two-byte POST payload, including when TCP splits it.
      const char   end[] = "\r\n\r\n\x0a\x00";
      const size_t len   = sizeof(end) - 1;
      if (test.used < len || std::memcmp(test.request + test.used - len, end, len)) return;
      const char method[] = "POST /v1/traces ";
      ASSERT_GE(test.used, sizeof(method) - 1);
      EXPECT_EQ(std::memcmp(test.request, method, sizeof(method) - 1), 0);
      test.post_times.push(xMonoMs());
      ASSERT_EQ(xSocketSetMask(socket, xEvent_Write | xEvent_LevelTriggered), xErrno_Ok);
    }
    const auto size = test.reply.size();
    if (test.sent < size) {
      const auto n = xTcpConnSend(test.peer, test.reply.data() + test.sent, size - test.sent);
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
      ASSERT_GT(n, 0);
      test.sent += static_cast<size_t>(n);
      if (test.sent < size) return;
    }
    xTcpConnClose(test.peer);
    test.peer  = nullptr;
    test.reply = "HTTP/1.1 200 OK\r\nContent-Type: application/x-protobuf\r\n"
                 "Content-Length: 0\r\n\r\n";
  }

  xpp::io::Result<void> post(tr::Text wire) {
    post_times.clear();
    reply               = wire;
    const auto address  = xpp::net::sockname(xSocketFd(xTcpListenerSocket(listener))).unwrap();
    auto       endpoint = tr::_::otlp_endpoint(xpp::http::test::url_for(address.port())).unwrap();
    tr::_::OtlpHttp   client(3000);
    xpp::Vec<uint8_t> body;
    body.push(0x0a);
    body.push(0);
    size_t rejected = 1;
    return client.post(endpoint, body, 3000, rejected);
  }
};

TEST_F(OtlpHttpTest, TruncatedPermanentErrorsAndThrottlesStopAfterOnePost) {
  for (const char *wire : {"HTTP/1.1 400 Bad Request\r\nContent-Length: 3\r\n\r\nab",
                           "HTTP/1.1 500 Server Error\r\nContent-Length: 3\r\n\r\nab",
                           "HTTP/1.1 429 Busy\r\nRetry-After: 60\r\nContent-Length: 3\r\n\r\nab",
                           "HTTP/1.1 503 Busy\r\nRetry-After: 60\r\nContent-Length: 3\r\n\r\nab",
                           "HTTP/1.1 400 Bad Request\r\nContent-Length: 3\r\n\r\n",
                           "HTTP/1.1 500 Server Error\r\nContent-Length: 3\r\n\r\n",
                           "HTTP/1.1 429 Busy\r\nRetry-After: 60\r\nContent-Length: 3\r\n\r\n",
                           "HTTP/1.1 503 Busy\r\nRetry-After: Fri, 01 Jan 2100 00:00:00 GMT\r\n"
                           "Content-Length: 3\r\n\r\n"}) {
    SCOPED_TRACE(wire);
    auto result = post(wire);
    EXPECT_EQ(post_times.len(), 1u);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.unwrap_err().kind(), ErrorKind::Other);
  }
}

TEST_F(OtlpHttpTest, RetriesDisconnectsAndTruncatedTransientErrors) {
  for (const char *wire : {"", "HTTP/1.1 408 Timeout\r\nContent-Length: 3\r\n\r\nab",
                           "HTTP/1.1 429 Busy\r\nContent-Length: 3\r\n\r\nab",
                           "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 3\r\n\r\nab",
                           "HTTP/1.1 503 Busy\r\nContent-Length: 3\r\n\r\n",
                           "HTTP/1.1 504 Gateway Timeout\r\nContent-Length: 3\r\n\r\nab"}) {
    SCOPED_TRACE(wire);
    EXPECT_TRUE(post(wire));
    EXPECT_EQ(post_times.len(), 2u);
  }
}

TEST_F(OtlpHttpTest, HonorsRetryAfterWithinDeadlineOnTruncation) {
  ASSERT_TRUE(post("HTTP/1.1 429 Busy\r\nRetry-After: 1\r\nContent-Length: 3\r\n\r\nab"));
  ASSERT_EQ(post_times.len(), 2u);
  EXPECT_GE(post_times[1] - post_times[0], 1000u);
}

TEST_F(OtlpHttpTest, OversizedRetryableResponseStopsAtBodyLimit) {
  const char     headers[] = "HTTP/1.1 503 Busy\r\nContent-Length: 4194305\r\n\r\n";
  xpp::Vec<char> wire;
  wire.extend_from_slice({headers, sizeof(headers) - 1});
  wire.resize(wire.len() + 4 * 1024 * 1024 + 1, 'x');
  auto result = post(tr::Text(wire.data(), wire.len()));
  EXPECT_EQ(post_times.len(), 1u);
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), ErrorKind::LimitExceeded);
}

TEST_F(OtlpHttpTest, RequiresProtobufMediaTypeEvenForEmptySuccess) {
  for (const char *wire :
       {"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Type: application/x-protobuf junk\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 2\r\n\r\n"
        "\x10\x01"}) {
    SCOPED_TRACE(wire);
    auto result = post(wire);
    EXPECT_EQ(post_times.len(), 1u);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.unwrap_err().kind(), ErrorKind::InvalidData);
  }
  EXPECT_TRUE(post("HTTP/1.1 200 OK\r\nContent-Type: Application/X-Protobuf; charset=utf-8\r\n"
                   "Content-Length: 0\r\n\r\n"));
  EXPECT_EQ(post_times.len(), 1u);
}

} // namespace
