/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>

#include <cerrno>
#include <string>

#include <xpp/test.h>

#include <x/base/test_helper.h>
#include <x/base/time.h>
#include <x/http/client.h>
#include <x/http/client_pool.h>
#include <x/http/client_private.h>
#include <x/http/server.h>
#include <x/net/tcp.h>

namespace {

constexpr char no_content[] = "HTTP/1.1 204 No Content\r\n\r\n";

// Both sockets run on one loop. Keep the raw peer open between requests so
// the accept count reflects the client's decision to reuse a connection.
struct HttpClientH1Test : xpp::test::Fixture {
  static constexpr int timeout_ms   = 3000;
  xEventLoop           loop         = nullptr;
  xTcpListener         listener     = nullptr;
  xTcpConn             peer         = nullptr;
  xHttpClient          client       = nullptr;
  int                  connections  = 0;
  bool                 wait_for_eof = false;
  std::string          url, request;

  struct Response {
    int         responses   = 0;
    int         completions = 0;
    int         reads       = 0;
    long        status      = 0;
    int         error       = -1;
    bool        pause       = false;
    std::string headers, body, paused;
  } response;

  void set_up() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    listener = xTcpListenerCreate("127.0.0.1", 0, nullptr, accept_peer, this);
    ASSERT_NE(listener, nullptr);
    sockaddr_in addr = {};
    socklen_t   len  = sizeof(addr);
    ASSERT_EQ(getsockname(xSocketFd(xTcpListenerSocket(listener)),
                          reinterpret_cast<sockaddr *>(&addr), &len),
              0);
    url = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/test";
  }

  void create_client(xHttpClientConf conf) {
    conf.no_proxy     = "*";
    conf.http_version = xHttpVersion_H1;
    conf.timeout_ms   = timeout_ms;
    client            = xHttpClientCreate(&conf);
    ASSERT_NE(client, nullptr);
  }

  void tear_down() override {
    xHttpClientDestroy(client);
    xTcpConnClose(peer);
    xTcpListenerDestroy(listener);
    if (loop) {
      xEventLoopLeave();
      xEventLoopDestroy(loop);
    }
  }

  static void accept_peer(xTcpListener, xTcpConn conn, const sockaddr *, socklen_t, void *arg) {
    auto &test = *static_cast<HttpClientH1Test *>(arg);
    xTcpConnClose(test.peer);
    test.peer = conn;
    ++test.connections;
    ASSERT_EQ(xSocketSetCallback(xTcpConnSocket(conn), read_request, arg), xErrno_Ok);
  }

  static void read_request(xSocket, xEventMask, void *arg) {
    auto   &test = *static_cast<HttpClientH1Test *>(arg);
    char    buf[1024];
    ssize_t n = xTcpConnRecv(test.peer, buf, sizeof(buf));
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    if (n <= 0) {
      xTcpConnClose(test.peer);
      test.peer = nullptr;
      if (test.wait_for_eof) {
        EXPECT_EQ(n, 0);
        xEventLoopStop(test.loop);
      }
      return;
    }
    test.request.append(buf, static_cast<size_t>(n));
    if (test.request.find("\r\n\r\n") != std::string::npos) xEventLoopStop(test.loop);
  }

  void exchange(const std::string &wire, xHttpMethod method = xHttpMethod_GET) {
    if (!client) ASSERT_NO_FATAL_FAILURE(create_client({}));
    request.clear();
    response              = Response{};
    xHttpRequestConf conf = {};
    conf.url              = url.c_str();
    conf.method           = method;
    if (method == xHttpMethod_POST) {
      conf.on_read = [](char *, size_t, void *arg) -> size_t {
        ++static_cast<HttpClientH1Test *>(arg)->response.reads;
        return X_HTTP_READ_PAUSE;
      };
    }
    conf.on_response = [](xHttpCtx *ctx, void *arg) {
      auto &r = static_cast<HttpClientH1Test *>(arg)->response;
      ++r.responses;
      r.status = ctx->status_code;
      return 0;
    };
    conf.on_data = [](const char *data, size_t len, void *arg) {
      auto &test = *static_cast<HttpClientH1Test *>(arg);
      auto &r    = test.response;
      EXPECT_EQ(r.responses, 1);
      if (r.pause) {
        EXPECT_TRUE(r.paused.empty());
        r.paused.assign(data, len);
        xEventLoopStop(test.loop);
        return 1;
      }
      if (!r.paused.empty() && r.body.empty()) EXPECT_EQ(std::string(data, len), r.paused);
      r.body.append(data, len);
      return 0;
    };
    conf.on_done = [](xHttpCtx *ctx, void *arg) {
      auto &test = *static_cast<HttpClientH1Test *>(arg);
      auto &r    = test.response;
      ++r.completions;
      r.error = ctx->curl_code;
      if (ctx->headers) r.headers.assign(ctx->headers, ctx->headers_len);
      EXPECT_EQ(ctx->http_version, xHttpVersion_H1);
      if (xEventLoopRunDepth()) xEventLoopStop(test.loop);
    };
    ASSERT_EQ(xHttpClientDo(client, &conf, this), xErrno_Ok);
    run_for(loop, timeout_ms + 1000);
    ASSERT_NE(peer, nullptr) << "Client error " << response.error;
    ASSERT_NE(request.find("\r\n\r\n"), std::string::npos);
    ASSERT_EQ(response.completions, 0);
    send_response(wire);
  }

  void send_response(const std::string &wire) {
    ASSERT_NE(peer, nullptr);
    for (size_t sent = 0; sent < wire.size();) {
      ssize_t n = xTcpConnSend(peer, wire.data() + sent, wire.size() - sent);
      ASSERT_GT(n, 0);
      sent += static_cast<size_t>(n);
    }
  }

  void pause_on(const std::string &first) {
    response.pause = true;
    run_for(loop, timeout_ms + 1000);
    ASSERT_EQ(response.completions, 0);
    ASSERT_EQ(response.paused, first);
    response.pause = false;
  }

  void expect_done(long status, const std::string &body,
                   xHttpClientError error = xHttpClientError_Ok) {
    if (!response.completions) run_for(loop, timeout_ms + 1000);
    ASSERT_EQ(response.completions, 1);
    EXPECT_EQ(response.error, error);
    EXPECT_EQ(response.responses, 1);
    EXPECT_EQ(response.status, status);
    EXPECT_EQ(response.body, body);
  }

  void next_get(int expected_connections) {
    ASSERT_NO_FATAL_FAILURE(exchange(no_content));
    EXPECT_EQ(connections, expected_connections);
    expect_done(204, "");
  }
};

TEST_F(HttpClientH1Test, ReusesIdleConnectionThenExpiresItWithoutAnotherRequest) {
  constexpr int   idle_ms = 200;
  xHttpClientConf conf    = {};
  conf.idle_timeout_ms    = idle_ms;
  ASSERT_NO_FATAL_FAILURE(create_client(conf));
  ASSERT_NO_FATAL_FAILURE(next_get(1));
  run_for(loop, idle_ms / 5);
  const uint64_t reuse = xMonoMs();
  ASSERT_NO_FATAL_FAILURE(next_get(1));
  wait_for_eof = true;
  run_for(loop, timeout_ms);
  wait_for_eof = false;
  ASSERT_EQ(peer, nullptr) << "The idle client should have closed its socket";
  EXPECT_GE(xMonoMs() - reuse, idle_ms - 5);
  next_get(2);
}

struct HttpClientH1PoolTest : HttpClientH1Test {
  xHttpServer    other = nullptr;
  xHttpRouteInfo route = {};
  std::string    other_url;
  int            hits         = 0;
  int            acquisitions = 0;
  Response       queued, replacement;

  void set_up() override {
    ASSERT_NO_FATAL_FAILURE(HttpClientH1Test::set_up());
    route.arg     = this;
    route.on_done = [](xHttpCtx *ctx, void *arg) {
      ++static_cast<HttpClientH1PoolTest *>(arg)->hits;
      xHttpCtxSetStatus(ctx, 204);
      EXPECT_EQ(xHttpCtxSend(ctx, nullptr, 0), xErrno_Ok);
    };
    xHttpServerConf conf = {};
    conf.router          = &route;
    conf.resolve = [](void *arg, xHttpCtx *) { return static_cast<const xHttpRouteInfo *>(arg); };
    other        = xHttpServerCreate(&conf);
    ASSERT_NE(other, nullptr);
    ASSERT_EQ(xHttpServerListen(other, "127.0.0.1", 0), xErrno_Ok);
    ASSERT_NE(xHttpServerPort(other), 0);
    other_url = "http://127.0.0.1:" + std::to_string(xHttpServerPort(other)) + "/other";
  }

  void tear_down() override {
    xHttpServerDestroy(other);
    HttpClientH1Test::tear_down();
  }

  xErrno submit(const std::string &target, Response &result) {
    xHttpRequestConf conf = {};
    conf.url              = target.c_str();
    conf.on_done          = [](xHttpCtx *ctx, void *arg) {
      auto &r = *static_cast<Response *>(arg);
      EXPECT_EQ(++r.completions, 1);
      r.error  = ctx->curl_code;
      r.status = ctx->status_code;
      if (xEventLoopRunDepth()) xEventLoopStop(xEventLoopCurrent());
    };
    return xHttpClientGet(client, &conf, &result);
  }

  void expect_result(Response &r, xHttpClientError error = xHttpClientError_Ok) {
    if (!r.completions) run_for(loop, timeout_ms + 1000);
    ASSERT_EQ(r.completions, 1);
    EXPECT_EQ(r.error, error);
    EXPECT_EQ(r.status, error == xHttpClientError_Ok ? 204 : 0);
  }
};

TEST_F(HttpClientH1PoolTest, IdlePeerClosesBeforeQueuedRequestIsWritten) {
  xHttpClientConf conf = {};
  conf.max_connections = 1;
  ASSERT_NO_FATAL_FAILURE(create_client(conf));
  xHttpPoolHooks hooks = {};
  hooks.arg            = this;
  hooks.session        = [](void *arg, const xHttpRouteHint *hint, int) {
    auto &test = *static_cast<HttpClientH1PoolTest *>(arg);
    if (hint->idle && test.connections == 1) {
      // The idle read just returned EAGAIN. Close before the pool can assign
      // its next request, without giving the socket callback a turn.
      xTcpConnClose(test.peer);
      test.peer     = nullptr;
      auto  *client = static_cast<xClient *>(test.client);
      auto  *route  = xContainerOf(client->routes.next, xClientRoute, link);
      auto  *conn   = xContainerOf(route->connections.next, xClientConn, link);
      pollfd fd     = {xSocketFd(xTcpConnSocket(conn->tcp)), POLLIN, 0};
      ASSERT_EQ(poll(&fd, 1, timeout_ms), 1);
    }
  };
  xHttpClientSetPoolHooks(client, &hooks);
  ASSERT_NO_FATAL_FAILURE(exchange(""));
  request.clear();
  ASSERT_EQ(submit(url + "/queued", queued), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(send_response(no_content));
  ASSERT_NO_FATAL_FAILURE(expect_done(204, ""));
  if (request.empty() && !queued.completions) run_for(loop, timeout_ms);
  ASSERT_EQ(connections, 2);
  ASSERT_EQ(request.find("GET /test/queued HTTP/1.1\r\n"), 0u);
  ASSERT_NO_FATAL_FAILURE(send_response(no_content));
  expect_result(queued);
}

TEST_F(HttpClientH1PoolTest, DelayedReclaimLeavesTheReplacementConnectionUsable) {
  xHttpClientConf conf = {};
  conf.max_connections = 1;
  ASSERT_NO_FATAL_FAILURE(create_client(conf));
  ASSERT_NO_FATAL_FAILURE(next_get(1));
  xHttpRouteHint first = {};
  ASSERT_EQ(xHttpClientInspect(client, url.c_str(), xHttpVersion_H1, &first), xErrno_Ok);
  ASSERT_NE(first.generation, 0u);

  ASSERT_EQ(submit(other_url, replacement), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(expect_result(replacement));
  xHttpRouteHint current = {};
  ASSERT_EQ(xHttpClientInspect(client, other_url.c_str(), xHttpVersion_H1, &current), xErrno_Ok);
  ASSERT_NE(current.generation, 0u);
  ASSERT_NE(current.generation, first.generation);
  xHttpClientPoolWake(client, first.generation);
  xHttpRouteHint after = {};
  ASSERT_EQ(xHttpClientInspect(client, other_url.c_str(), xHttpVersion_H1, &after), xErrno_Ok);
  EXPECT_EQ(after.generation, current.generation);
  xHttpClientPoolWake(client, current.generation);
  ASSERT_EQ(xHttpClientInspect(client, other_url.c_str(), xHttpVersion_H1, &after), xErrno_Ok);
  EXPECT_EQ(after.generation, 0u);
}

TEST_F(HttpClientH1PoolTest, PerOriginLimitLetsAnotherOriginProgress) {
  xHttpClientConf conf            = {};
  conf.max_connections            = 3;
  conf.max_connections_per_origin = 1;
  ASSERT_NO_FATAL_FAILURE(create_client(conf));
  ASSERT_NO_FATAL_FAILURE(exchange(""));
  request.clear();
  ASSERT_EQ(submit(url + "/queued", queued), xErrno_Ok);
  ASSERT_EQ(submit(other_url, replacement), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(expect_result(replacement));
  EXPECT_EQ(hits, 1);
  EXPECT_EQ(connections, 1);
  EXPECT_TRUE(request.empty());
  EXPECT_EQ(queued.completions, 0);
  ASSERT_EQ(response.completions, 0);

  ASSERT_NO_FATAL_FAILURE(send_response(no_content));
  ASSERT_NO_FATAL_FAILURE(expect_done(204, ""));
  if (request.find("\r\n\r\n") == std::string::npos) run_for(loop, timeout_ms + 1000);
  ASSERT_EQ(request.find("GET /test/queued HTTP/1.1\r\n"), 0u);
  EXPECT_EQ(connections, 1);
  ASSERT_NO_FATAL_FAILURE(send_response(no_content));
  expect_result(queued);
}

TEST_F(HttpClientH1PoolTest, CancellationReturnsRequestAndGlobalConnectionSlots) {
  xHttpClientConf conf = {};
  conf.max_connections = 1;
  conf.max_requests    = 2;
  ASSERT_NO_FATAL_FAILURE(create_client(conf));
  // Count dials before the server can accept them. Always grant the slot.
  xHttpPoolHooks hooks = {};
  hooks.arg            = this;
  hooks.acquire        = [](void *arg, uint64_t, int) {
    ++static_cast<HttpClientH1PoolTest *>(arg)->acquisitions;
    return 1;
  };
  xHttpClientSetPoolHooks(client, &hooks);
  ASSERT_NO_FATAL_FAILURE(exchange("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nx"));
  ASSERT_EQ(submit(other_url, queued), xErrno_Ok);
  ASSERT_EQ(submit(other_url, replacement), xErrno_Busy);
  ASSERT_NO_FATAL_FAILURE(pause_on("x"));
  EXPECT_EQ(acquisitions, 1);
  ASSERT_EQ(xHttpClientCancel(client, &queued), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(expect_result(queued, xHttpClientError_Aborted));
  ASSERT_EQ(submit(other_url, replacement), xErrno_Ok);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(acquisitions, 1);
  EXPECT_EQ(hits, 0);
  EXPECT_EQ(replacement.completions, 0);
  ASSERT_EQ(xHttpClientCancel(client, this), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(expect_done(200, "", xHttpClientError_Aborted));
  expect_result(replacement);
  EXPECT_EQ(acquisitions, 2);
  EXPECT_EQ(hits, 1);
}

TEST_F(HttpClientH1Test, BodylessResponsesReuseTheSocketUntilConnectionClose) {
  ASSERT_NO_FATAL_FAILURE(
    exchange("HTTP/1.1 200 OK\r\nContent-Length: 73\r\n\r\n", xHttpMethod_HEAD));
  EXPECT_EQ(request.find("HEAD /test HTTP/1.1\r\n"), 0u);
  ASSERT_NO_FATAL_FAILURE(expect_done(200, ""));

  ASSERT_NO_FATAL_FAILURE(exchange("HTTP/1.1 304 Not Modified\r\nContent-Length: 73\r\n\r\n"));
  ASSERT_NO_FATAL_FAILURE(expect_done(304, ""));

  ASSERT_NO_FATAL_FAILURE(exchange("HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n"));
  ASSERT_NO_FATAL_FAILURE(expect_done(204, ""));
  EXPECT_EQ(connections, 1);
  next_get(2);
}

TEST_F(HttpClientH1Test, ResumingTheLastByteCompletesWithoutAnotherRead) {
  ASSERT_NO_FATAL_FAILURE(exchange("HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nx"));
  ASSERT_NO_FATAL_FAILURE(pause_on("x"));
  ASSERT_EQ(xHttpClientResume(client, this), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(expect_done(200, "x"));
  next_get(1);
}

TEST_F(HttpClientH1Test, PausedChunkResumesThroughTrailersAndPreservesFinalHeaders) {
  const char wire[] =
    "HTTP/1.1 100 Continue\r\n\r\n"
    "HTTP/1.1 103 Early Hints\r\nX-Hint: interim\r\n\r\n"
    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nX-Final: yes\r\n"
    "Trailer: X-End\r\n\r\n1;tag=a\r\nA\r\n3\r\nBCD\r\n0\r\nX-End: trailer\r\n\r\n";
  ASSERT_NO_FATAL_FAILURE(exchange(wire));
  ASSERT_NO_FATAL_FAILURE(pause_on("A"));
  ASSERT_EQ(xHttpClientResume(client, this), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(expect_done(200, "ABCD"));
  EXPECT_EQ(response.headers.find("HTTP/1.1 200 OK\r\n"), 0u);
  EXPECT_NE(response.headers.find("X-Final: yes\r\n"), std::string::npos);
  EXPECT_EQ(response.headers.find("X-Hint:"), std::string::npos);
  EXPECT_EQ(response.headers.find("X-End:"), std::string::npos);

  next_get(1);
}

TEST_F(HttpClientH1Test, DistinguishesCloseDelimitedBodiesFromTruncatedAndMalformedReplies) {
  const struct {
    const char      *wire;
    long             status;
    const char      *body;
    xHttpClientError error;
  } cases[] = {
    {"", 0, "", xHttpClientError_Empty},
    {"HTTP/1.1 103 Early Hints\r\n\r\n", 0, "", xHttpClientError_Truncated},
    {"HTTP/1.1 200 OK\r\n\r\nabc", 200, "abc", xHttpClientError_Ok},
    {"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nabc", 200, "abc", xHttpClientError_Truncated},
    {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n", 200, "abc",
     xHttpClientError_Truncated},
    {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\nX-End: value\r\n", 200,
     "abc", xHttpClientError_Truncated},
    {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\nz\r\n", 200, "abc",
     xHttpClientError_Protocol},
  };
  for (const auto &test : cases) {
    SCOPED_TRACE(test.wire);
    ASSERT_NO_FATAL_FAILURE(exchange(test.wire));
    xTcpConnClose(peer);
    peer = nullptr;
    ASSERT_NO_FATAL_FAILURE(expect_done(test.status, test.body, test.error));
  }
}

TEST_F(HttpClientH1Test, EarlyRejectionStopsPausedUploadAndRetiresItsSocket) {
  ASSERT_NO_FATAL_FAILURE(
    exchange("HTTP/1.1 413 Too Large\r\nContent-Length: 4\r\n\r\ns", xHttpMethod_POST));
  ASSERT_EQ(response.reads, 1);
  EXPECT_NE(request.find("Transfer-Encoding: chunked\r\n"), std::string::npos);
  ASSERT_NO_FATAL_FAILURE(pause_on("s"));
  ASSERT_EQ(xHttpClientResumeUpload(client, this), xErrno_Ok);
  ASSERT_EQ(xHttpClientResume(client, this), xErrno_Ok);
  ASSERT_EQ(xTcpConnSend(peer, "top", 3), 3);
  ASSERT_NO_FATAL_FAILURE(expect_done(413, "stop"));
  EXPECT_EQ(response.reads, 1);
  next_get(2);
}

} // namespace
