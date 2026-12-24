/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * server_h1_test.cpp - HTTP/1.1 unit tests for xhttp (async HTTP server)
 */

#include "server_private.h"
#include "server_test_helper.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

/* ───────────────────── Lifecycle tests ───────────────────── */

TEST(HttpServerLifecycle, CreateAndDestroy) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  xHttpServerConf conf = {};
  xHttpServer     s    = xHttpServerCreate(&conf);
  ASSERT_NE(s, nullptr);

  xHttpServerDestroy(s);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(HttpServerLifecycle, CreateWithoutEnteringLoopSucceeds) {
  xHttpServerConf conf = {};
  xHttpServer     s    = xHttpServerCreate(&conf);
  (void)s;
}

TEST(HttpServerLifecycle, DestroyNullIsNoop) {
  xHttpServerDestroy(nullptr);
}

/* ───────────────────── Listen tests ───────────────────── */

TEST_F(HttpServerTest, ListenOnFreePort) {
  xErrno err = xHttpServerListen(server, "127.0.0.1", port);
  EXPECT_EQ(err, xErrno_Ok);
  EXPECT_EQ(xHttpServerListen(server, "127.0.0.1", 0), xErrno_InvalidState);
  EXPECT_EQ(xHttpServerPort(server), port);
}

TEST_F(HttpServerTest, ListenNullServerReturnsError) {
  xErrno err = xHttpServerListen(nullptr, "127.0.0.1", port);
  EXPECT_EQ(err, xErrno_InvalidArg);
}

TEST_F(HttpServerTest, ListenInvalidHostReturnsError) {
  xErrno err = xHttpServerListen(server, "not.an.ip.address", port);
  EXPECT_EQ(err, xErrno_InvalidArg);
}

TEST_F(HttpServerTest, ListenerTransferRequiresTheSameLoopAndLeavesFailedTransfersOwned) {
  auto accepted = [](xTcpListener, xTcpConn conn, const sockaddr *, socklen_t, void *) {
    xTcpConnClose(conn);
  };
  auto listener = xTcpListenerCreate("127.0.0.1", 0, nullptr, accepted, nullptr);
  ASSERT_NE(listener, nullptr);
  auto other = xEventLoopCreate();
  xEventLoopEnter(other);
  auto remote = xHttpServerCreate(nullptr);
  EXPECT_EQ(xHttpServerListenOn(remote, listener), xErrno_InvalidContext);
  xHttpServerDestroy(remote);
  xEventLoopLeave();
  xEventLoopDestroy(other);
  ASSERT_EQ(xHttpServerListenOn(server, listener), xErrno_Ok);
  EXPECT_NE(xHttpServerPort(server), 0);
  auto extra = xTcpListenerCreate("127.0.0.1", 0, nullptr, accepted, nullptr);
  ASSERT_NE(extra, nullptr);
  EXPECT_EQ(xHttpServerListenOn(server, extra), xErrno_InvalidState);
  xTcpListenerDestroy(extra);
}

static void expect_socket_closed(int fd, int peer) {
  EXPECT_EQ(fcntl(fd, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
  char byte;
  EXPECT_EQ(recv(peer, &byte, 1, MSG_DONTWAIT), 0);
}

TEST_F(HttpServerTest, AcceptFdClosesRejectedDescriptors) {
  auto expect_rejected = [](xHttpServer target, xErrno expected) {
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    EXPECT_EQ(xHttpServerAcceptFd(target, fds[0]), expected);
    expect_socket_closed(fds[0], fds[1]);
    close(fds[1]);
  };

  expect_rejected(nullptr, xErrno_InvalidArg);

  auto other = xEventLoopCreate();
  ASSERT_NE(other, nullptr);
  xEventLoopLeave();
  expect_rejected(server, xErrno_InvalidContext);
  xEventLoopEnter(other);
  expect_rejected(server, xErrno_InvalidContext);
  xEventLoopLeave();
  xEventLoopDestroy(other);
  xEventLoopEnter(loop);

  ASSERT_EQ(xHttpServerShutdown(server, nullptr, nullptr), xErrno_Ok);
  expect_rejected(server, xErrno_InvalidState);
}

TEST_F(HttpServerTest, AcceptFdKeepsSocketOpenUntilServerDestroy) {
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  EXPECT_EQ(xHttpServerAcceptFd(server, fds[0]), xErrno_Ok);
  EXPECT_GE(fcntl(fds[0], F_GETFD), 0);

  xHttpServerDestroy(server);
  server = nullptr;
  expect_socket_closed(fds[0], fds[1]);
  close(fds[1]);
}

/* ───────────────────── Configuration tests ───────────────────── */

TEST_F(HttpServerTest, SetMaxHeaderSize) {
  EXPECT_EQ(xHttpServerSetMaxHeaderSize(server, 4096), xErrno_Ok);
  EXPECT_EQ(xHttpServerSetMaxHeaderSize(server, 0), xErrno_InvalidArg);
  EXPECT_EQ(xHttpServerSetMaxHeaderSize(nullptr, 4096), xErrno_InvalidArg);
}

/* ───────────────────── Basic GET request ───────────────────── */

static void echo_handler(xHttpCtx *ctx, void *arg) {
  auto *c        = static_cast<HandlerCtx *>(arg);
  c->last_method = ctx->method;
  c->last_url    = ctx->url;
  c->call_count.fetch_add(1, std::memory_order_release);

  const char *body = "Hello, World!";
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
  xHttpCtxSend(ctx, body, strlen(body));
}

TEST_F(HttpServerTest, BasicGetRequest) {
  HandlerCtx ctx;
  route("GET /hello", echo_handler, &ctx);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0) << "Failed to connect";

  std::string request = "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));

  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_EQ(ctx.call_count.load(), 1);
  EXPECT_EQ(ctx.last_method, "GET");
  EXPECT_EQ(ctx.last_url, "/hello");

  EXPECT_NE(response.find("HTTP/1.1 200 OK"), std::string::npos);
  EXPECT_NE(response.find("Content-Type: text/plain"), std::string::npos);
  EXPECT_NE(response.find("Hello, World!"), std::string::npos);
}

/* ───────────────────── POST request with body ───────────────────── */

struct BodyEchoCtx {
  std::atomic<int> call_count{0};
  std::string      last_method;
  std::string      last_url;
  std::string      body;
};

static int echo_body_on_data(const char *data, size_t len, void *arg) {
  auto *c = static_cast<BodyEchoCtx *>(arg);
  c->body.append(data, len);
  return 0;
}

static void echo_body_on_done(xHttpCtx *ctx, void *arg) {
  auto *c        = static_cast<BodyEchoCtx *>(arg);
  c->last_method = ctx->method;
  c->last_url    = ctx->url;
  c->call_count.fetch_add(1, std::memory_order_release);

  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSend(ctx, c->body.data(), c->body.size());
}

TEST_F(HttpServerTest, PostRequestWithBody) {
  BodyEchoCtx    ctx;
  xHttpRouteConf conf = {};
  conf.pattern        = "POST /echo";
  conf.on_data        = echo_body_on_data;
  conf.on_done        = echo_body_on_done;
  conf.arg            = &ctx;
  ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string body    = "{\"key\":\"value\"}";
  std::string request = "POST /echo HTTP/1.1\r\n"
                        "Host: localhost\r\n"
                        "Content-Length: " +
                        std::to_string(body.size()) +
                        "\r\n"
                        "\r\n" +
                        body;
  ASSERT_TRUE(send_str(fd, request));

  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_EQ(ctx.call_count.load(), 1);
  EXPECT_EQ(ctx.last_method, "POST");
  EXPECT_EQ(ctx.body, body);
  EXPECT_NE(response.find("HTTP/1.1 200 OK"), std::string::npos);
  EXPECT_NE(response.find(body), std::string::npos);
}

/* ───────────────────── 404 Not Found ───────────────────── */

static void dummy_handler(xHttpCtx *ctx, void *) {
  xHttpCtxSend(ctx, "", 0);
}

TEST_F(HttpServerTest, NotFoundResponse) {
  route("GET /exists", dummy_handler);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string request = "GET /nonexistent HTTP/1.1\r\nHost: localhost\r\n"
                        "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));

  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_NE(response.find("HTTP/1.1 404 Not Found"), std::string::npos);
}

/* ───────────────────── 405 Method Not Allowed ───────────────────── */

TEST_F(HttpServerTest, MethodNotAllowedResponse) {
  route("GET /only-get", dummy_handler);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string request = "POST /only-get HTTP/1.1\r\nHost: localhost\r\n"
                        "Content-Length: 0\r\n"
                        "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));

  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_NE(response.find("HTTP/1.1 405 Method Not Allowed"), std::string::npos);
}

/* ───────────────────── Keep-alive connection reuse ───────────────────── */

TEST_F(HttpServerTest, KeepAliveConnectionReuse) {
  HandlerCtx ctx;
  route("GET /ka", echo_handler, &ctx);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string req1 = "GET /ka HTTP/1.1\r\nHost: localhost\r\n\r\n";
  ASSERT_TRUE(send_str(fd, req1));
  run_for(loop, 100);

  std::string resp1 = recv_all(fd, 1000);
  EXPECT_NE(resp1.find("HTTP/1.1 200 OK"), std::string::npos);
  EXPECT_EQ(ctx.call_count.load(), 1);

  std::string req2 = "GET /ka HTTP/1.1\r\nHost: localhost\r\n\r\n";
  ASSERT_TRUE(send_str(fd, req2));
  run_for(loop, 100);

  std::string resp2 = recv_all(fd, 1000);
  EXPECT_NE(resp2.find("HTTP/1.1 200 OK"), std::string::npos);
  EXPECT_EQ(ctx.call_count.load(), 2);

  close(fd);
}

TEST_F(HttpServerTest, NextRequestArrivesBeforeReadCallbackReturns) {
  struct Client {
    int              fd = -1;
    std::atomic<int> replies{0};
  } client;
  route(
    "GET /next",
    [](xHttpCtx *ctx, void *arg) {
      auto *peer = static_cast<Client *>(arg);
      EXPECT_EQ(xHttpCtxSend(ctx, "ok", 2), xErrno_Ok);
      if (++peer->replies == 1) {
        // New bytes are already readable when the loop checks the first read.
        EXPECT_TRUE(send_str(peer->fd, "GET /next HTTP/1.1\r\nHost: localhost\r\n\r\n"));
      }
    },
    &client);
  listen_and_pump();

  client.fd = connect_to(port);
  ASSERT_GE(client.fd, 0);
  EXPECT_TRUE(send_str(client.fd, "GET /next HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  run_until_count(loop, client.replies, 2, 1000);
  close(client.fd);
  EXPECT_EQ(client.replies.load(), 2);
}

TEST_F(HttpServerTest, EarlyReplyKeepsTheUploadAliveAndClosesEachRequestOnce) {
  struct State {
    xHttpServer     *owner;
    std::atomic<int> started{0};
    std::atomic<int> closed{0};
    std::string      body;
    int              done = 0;
  } state;
  state.owner         = &server;
  xHttpRouteConf conf = {};
  conf.pattern        = "POST /early";
  conf.arg            = &state;
  conf.on_request     = [](xHttpCtx *ctx, void *arg) {
    auto &s = *static_cast<State *>(arg);
    EXPECT_EQ(xHttpCtxUser(ctx), nullptr);
    EXPECT_EQ(xHttpCtxSetUser(ctx, &s), xErrno_Ok);
    ++s.started;
    EXPECT_EQ(xHttpCtxSend(ctx, "accepted", 8), xErrno_Ok);
    return 0;
  };
  conf.on_data = [](const char *chunk, size_t len, void *arg) {
    static_cast<State *>(arg)->body.append(chunk, len);
    return 0;
  };
  conf.on_done  = [](xHttpCtx *, void *arg) { ++static_cast<State *>(arg)->done; };
  conf.on_close = [](xHttpCtx *ctx, void *arg) {
    auto &s = *static_cast<State *>(arg);
    EXPECT_EQ(xHttpCtxUser(ctx), arg);
    EXPECT_EQ(s.done, ++s.closed);
    if (s.closed == 2) {
      xHttpServerDestroy(*s.owner);
      *s.owner = nullptr;
    }
  };
  ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  listen_and_pump();
  int fd = connect_to(port);
  ASSERT_GE(fd, 0);
  std::string headers = "POST /early HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n\r\n";
  ASSERT_TRUE(send_str(fd, headers + "a"));
  run_until_count(loop, state.started, 1, 1000);
  EXPECT_NE(recv_all(fd).find("accepted"), std::string::npos);
  EXPECT_EQ(state.closed, 0);
  ASSERT_TRUE(send_str(fd, "bc" + headers + "def"));
  run_until_count(loop, state.closed, 2, 1000);
  EXPECT_EQ(state.body, "abcdef");
  EXPECT_EQ(state.closed, 2);
  EXPECT_EQ(server, nullptr);
  close(fd);
}

TEST_F(HttpServerTest, PausedBodyCanPauseAgainAndPreservesThePipelinedRequest) {
  struct Upload {
    xHttpCtx        *ctx = nullptr;
    std::string      body;
    std::atomic<int> pauses{0};
    std::atomic<int> completed{0};
  } upload;
  xHttpRouteConf conf = {};
  conf.pattern        = "POST /pause";
  conf.arg            = &upload;
  conf.on_request     = [](xHttpCtx *ctx, void *arg) {
    static_cast<Upload *>(arg)->ctx = ctx;
    EXPECT_EQ(xHttpCtxPauseBody(ctx), xErrno_InvalidState);
    return 0;
  };
  conf.on_data = [](const char *data, size_t len, void *arg) {
    auto &s = *static_cast<Upload *>(arg);
    s.body.append(data, len);
    if (s.pauses < 2) {
      EXPECT_EQ(xHttpCtxPauseBody(s.ctx), xErrno_Ok);
      ++s.pauses;
    }
    return 0;
  };
  conf.on_done = [](xHttpCtx *ctx, void *arg) {
    auto &s = *static_cast<Upload *>(arg);
    ++s.completed;
    EXPECT_EQ(xHttpCtxSend(ctx, "first", 5), xErrno_Ok);
  };
  ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  route(
    "GET /next",
    [](xHttpCtx *ctx, void *arg) {
      ++static_cast<Upload *>(arg)->completed;
      EXPECT_EQ(xHttpCtxSend(ctx, "second", 6), xErrno_Ok);
    },
    &upload);
  listen_and_pump();
  int fd = connect_to(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(send_str(fd, "POST /pause HTTP/1.1\r\nHost: localhost\r\n"
                           "Transfer-Encoding: chunked\r\n\r\n1\r\na\r\n1\r\nb\r\n"));
  run_until_count(loop, upload.pauses, 1, 1000);
  ASSERT_EQ(upload.body, "a");
  ASSERT_TRUE(send_str(fd, "1\r\nc\r\n0\r\n\r\nGET /next HTTP/1.1\r\n"
                           "Host: localhost\r\nConnection: close\r\n\r\n"));
  run_for(loop, 10);
  EXPECT_EQ(upload.body, "a");
  ASSERT_EQ(xHttpCtxResumeBody(upload.ctx), xErrno_Ok);
  run_until_count(loop, upload.pauses, 2, 1000);
  EXPECT_EQ(upload.completed, 0);
  ASSERT_EQ(xHttpCtxResumeBody(upload.ctx), xErrno_Ok);
  run_until_count(loop, upload.completed, 2, 1000);
  auto reply = recv_all(fd);
  close(fd);
  EXPECT_EQ(upload.body, "abc");
  EXPECT_EQ(upload.completed, 2);
  EXPECT_NE(reply.find("firstHTTP/1.1 200"), std::string::npos);
  EXPECT_NE(reply.find("second"), std::string::npos);
}

TEST_F(HttpServerTest, PausedBodyCanDestroyServerOnResumedDelivery) {
  struct Upload {
    xHttpServer     *server;
    xHttpCtx        *ctx = nullptr;
    std::atomic<int> paused{0};
    std::atomic<int> closed{0};
  } upload;
  upload.server       = &server;
  xHttpRouteConf conf = {};
  conf.pattern        = "POST /pause";
  conf.arg            = &upload;
  conf.on_request     = [](xHttpCtx *ctx, void *arg) {
    static_cast<Upload *>(arg)->ctx = ctx;
    return 0;
  };
  conf.on_data = [](const char *, size_t, void *arg) {
    auto &s = *static_cast<Upload *>(arg);
    if (s.paused) {
      xHttpServerDestroy(*s.server);
      *s.server = nullptr;
    } else {
      EXPECT_EQ(xHttpCtxPauseBody(s.ctx), xErrno_Ok);
      EXPECT_EQ(xHttpCtxResumeBody(s.ctx), xErrno_InvalidState);
      ++s.paused;
    }
    return 0;
  };
  conf.on_done  = [](xHttpCtx *, void *) { ADD_FAILURE() << "closed upload reached on_done"; };
  conf.on_close = [](xHttpCtx *, void *arg) { ++static_cast<Upload *>(arg)->closed; };
  ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  listen_and_pump();
  int fd = connect_to(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(send_str(fd, "POST /pause HTTP/1.1\r\nHost: localhost\r\n"
                           "Transfer-Encoding: chunked\r\n\r\n1\r\na\r\n1\r\nb\r\n0\r\n\r\n"));
  run_until_count(loop, upload.paused, 1, 1000);
  ASSERT_EQ(upload.paused, 1);
  EXPECT_EQ(xHttpCtxResumeBody(upload.ctx), xErrno_Ok);
  run_until_count(loop, upload.closed, 1, 1000);
  EXPECT_EQ(upload.closed, 1);
  EXPECT_EQ(server, nullptr);
  close(fd);
}

TEST_F(HttpServerTest, ShutdownKeepsReadingAnUploadAfterADeferredEarlyReply) {
  struct Upload {
    std::atomic<int> started{0};
    std::atomic<int> drained{0};
    xHttpCtx        *request = nullptr;
    std::string      events;
  } upload;
  xHttpRouteConf conf = {};
  conf.pattern        = "POST /early";
  conf.arg            = &upload;
  conf.on_request     = [](xHttpCtx *ctx, void *arg) {
    auto &state   = *static_cast<Upload *>(arg);
    state.request = ctx;
    ++state.started;
    return 0;
  };
  conf.on_data = [](const char *data, size_t len, void *arg) {
    static_cast<Upload *>(arg)->events.append(data, len);
    return 0;
  };
  conf.on_done  = [](xHttpCtx *, void *arg) { static_cast<Upload *>(arg)->events += " done"; };
  conf.on_close = [](xHttpCtx *, void *arg) { static_cast<Upload *>(arg)->events += " close"; };
  ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  listen_and_pump();
  int fd = connect_to(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(
    send_str(fd, "POST /early HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n\r\na"));
  run_until_count(loop, upload.started, 1, 1000);
  auto drained = [](void *arg) { ++static_cast<Upload *>(arg)->drained; };
  EXPECT_EQ(xHttpServerShutdown(server, drained, &upload), xErrno_Ok);
  EXPECT_EQ(xHttpCtxSend(upload.request, "accepted", 8), xErrno_Ok);
  auto response = recv_all(fd);
  EXPECT_NE(response.find("Connection: close"), std::string::npos);
  EXPECT_NE(response.find("accepted"), std::string::npos);
  EXPECT_EQ(upload.drained, 0);
  EXPECT_TRUE(send_str(fd, "bc"));
  run_until_count(loop, upload.drained, 1, 1000);
  EXPECT_EQ(upload.events, "abc done close");
  EXPECT_EQ(upload.drained, 1);
  close(fd);
  xHttpServerDestroy(server);
  server = nullptr;
}

TEST_F(HttpServerTest, ExplicitEmptyResponseDefaultsTo200) {
  route("GET /noop", dummy_handler);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string request = "GET /noop HTTP/1.1\r\nHost: localhost\r\n"
                        "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));

  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_NE(response.find("HTTP/1.1 200 OK"), std::string::npos);
}

/* ───────────────────── Bad request (parse error) ───────────────────── */

TEST_F(HttpServerTest, BadRequestOnParseError) {
  route("GET /test", dummy_handler);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string request = "INVALID GARBAGE\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));

  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_NE(response.find("400 Bad Request"), std::string::npos);
}

TEST_F(HttpServerTest, HeaderFragmentsPreserveFieldAndValueBoundaries) {
  HandlerCtx seen;
  route(
    "POST /headers",
    [](xHttpCtx *ctx, void *arg) {
      auto &state = *static_cast<HandlerCtx *>(arg);
      state.last_body.assign(ctx->headers, ctx->headers_len);
      ++state.call_count;
      xHttpCtxSend(ctx, nullptr, 0);
    },
    &seen);
  listen_and_pump();
  int fd = connect_to(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(send_str(fd, "POST /headers HTTP/1.1\r\nHost: local\r\nX-Te"));
  run_for(loop, 20);
  ASSERT_TRUE(send_str(fd, "st: fi"));
  run_for(loop, 20);
  ASSERT_TRUE(send_str(fd, "rst\r\nTransfer-Encoding: chunked\r\n\r\n"
                           "3\r\nabc\r\n0\r\nX-Trailer: end\r\n\r\n"));
  run_until_count(loop, seen.call_count, 1, 1000);
  EXPECT_EQ(seen.call_count, 1);
  EXPECT_EQ(seen.last_body, "Host: local\r\nX-Test: first\r\nTransfer-Encoding: chunked\r\n");
  close(fd);
}

/* ───────────────────── Header too large → 431 ───────────────────── */

TEST_F(HttpServerTest, HeaderTooLargeReturns431) {
  xHttpServerSetMaxHeaderSize(server, 128);
  route("GET /test", dummy_handler);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string large_header(256, 'X');
  std::string request = "GET /test HTTP/1.1\r\n"
                        "Host: localhost\r\n"
                        "X-Large: " +
                        large_header +
                        "\r\n"
                        "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));

  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_NE(response.find("431"), std::string::npos);
}

/* ───────────────────── Client disconnect (half-close) ───────────────────── */

TEST_F(HttpServerTest, ClientDisconnectDoesNotCrash) {
  route("GET /test", dummy_handler);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string partial = "GET /test HTTP/1.1\r\nHost: lo";
  send_str(fd, partial);
  close(fd);

  run_for(loop, 100);
}

/* ───────────────────── NULL method matches all methods ───────────────────── */

TEST_F(HttpServerTest, NullMethodMatchesAll) {
  HandlerCtx ctx;
  route("/any", echo_handler, &ctx);
  listen_and_pump();

  {
    int fd = connect_to(port);
    ASSERT_GE(fd, 0);
    std::string request = "GET /any HTTP/1.1\r\nHost: localhost\r\n"
                          "Connection: close\r\n\r\n";
    ASSERT_TRUE(send_str(fd, request));
    run_for(loop, 100);
    std::string response = recv_all(fd);
    close(fd);
    EXPECT_NE(response.find("HTTP/1.1 200 OK"), std::string::npos);
  }

  {
    int fd = connect_to(port);
    ASSERT_GE(fd, 0);
    std::string request = "POST /any HTTP/1.1\r\nHost: localhost\r\n"
                          "Content-Length: 0\r\n"
                          "Connection: close\r\n\r\n";
    ASSERT_TRUE(send_str(fd, request));
    run_for(loop, 100);
    std::string response = recv_all(fd);
    close(fd);
    EXPECT_NE(response.find("HTTP/1.1 200 OK"), std::string::npos);
  }

  EXPECT_EQ(ctx.call_count.load(), 2);
}

/* ───────────────────── Destroy with active connections ───────────────────── */

TEST_F(HttpServerTest, DestroyWithActiveConnections) {
  route("GET /test", dummy_handler);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  run_for(loop, 50);

  xHttpServerDestroy(server);
  server = nullptr;

  close(fd);
}

/* ───────────────────── Streaming response (xHttpCtxWrite) ───────── */

static void stream_handler(xHttpCtx *ctx, void *arg) {
  auto *c = static_cast<HandlerCtx *>(arg);
  c->call_count.fetch_add(1, std::memory_order_release);

  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/event-stream");
  xHttpCtxSetHeader(ctx, "Cache-Control", "no-cache");

  xHttpCtxWrite(ctx, "data: hello\n\n", 13);
  xHttpCtxWrite(ctx, "data: world\n\n", 13);
  xHttpCtxEndStream(ctx);
}

TEST_F(HttpServerTest, StreamingResponse) {
  HandlerCtx ctx;
  route("GET /stream", stream_handler, &ctx);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string request = "GET /stream HTTP/1.1\r\nHost: localhost\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));

  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_EQ(ctx.call_count.load(), 1);
  EXPECT_NE(response.find("HTTP/1.1 200 OK"), std::string::npos);
  EXPECT_NE(response.find("Content-Type: text/event-stream"), std::string::npos);
  EXPECT_NE(response.find("Connection: close"), std::string::npos);
  EXPECT_NE(response.find("data: hello"), std::string::npos);
  EXPECT_NE(response.find("data: world"), std::string::npos);
  EXPECT_EQ(response.find("Content-Length"), std::string::npos);
}

TEST_F(HttpServerTest, StreamingResponseCanFinishAfterTheHandlerReturns) {
  struct Stream {
    xHttpCtx         *pending = nullptr;
    std::atomic<bool> started{false};
  } stream;
  xHttpRouteConf conf = {};
  conf.pattern        = "GET /stream";
  conf.arg            = &stream;
  conf.on_done        = [](xHttpCtx *ctx, void *arg) {
    auto &state = *static_cast<Stream *>(arg);
    EXPECT_EQ(xHttpCtxWrite(ctx, "chunk1", 6), xErrno_Ok);
    state.pending = ctx;
    state.started = true;
  };
  conf.on_close = [](xHttpCtx *, void *arg) { static_cast<Stream *>(arg)->pending = nullptr; };
  ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  listen_and_pump();
  int fd = connect_to(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(send_str(fd, "GET /stream HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  run_until(loop, stream.started, 1000);
  EXPECT_NE(stream.pending, nullptr);
  EXPECT_EQ(xHttpCtxWrite(stream.pending, "chunk2", 6), xErrno_Ok);
  EXPECT_EQ(xHttpCtxEndStream(stream.pending), xErrno_Ok);
  EXPECT_EQ(stream.pending, nullptr);
  auto response = recv_all(fd);
  if (response.find("chunk2") == std::string::npos) response += recv_all(fd);
  close(fd);
  EXPECT_NE(response.find("HTTP/1.1 200 OK"), std::string::npos);
  EXPECT_NE(response.find("\r\n\r\nchunk1chunk2"), std::string::npos);
  xHttpServerDestroy(server);
  server = nullptr;
}

TEST_F(HttpServerTest, FramedWritesEndOnlyOnSuccessfulCompletion) {
  xHttpRouteConf conf = {};
  conf.pattern        = "GET /stream";
  conf.on_done        = [](xHttpCtx *ctx, void *) {
    auto ready = [](xHttpCtx *, void *) { FAIL() << "small response should fit"; };
    EXPECT_EQ(xHttpCtxTryWrite(ctx, nullptr, 1, ready, nullptr), xErrno_InvalidArg);
    EXPECT_EQ(xHttpCtxTryWrite(ctx, "a", 1, nullptr, nullptr), xErrno_InvalidArg);
    EXPECT_EQ(xHttpCtxSetHeader(ctx, "Content-Length", "12"), xErrno_Ok);
    EXPECT_EQ(xHttpCtxTryWrite(ctx, "a", 1, ready, nullptr), xErrno_Ok);
    EXPECT_EQ(xHttpCtxWrite(ctx, "b", 1), xErrno_InvalidState);
    EXPECT_EQ(xHttpCtxTryWrite(ctx, nullptr, 0, ready, nullptr), xErrno_Ok);
    EXPECT_EQ(xHttpCtxTryWrite(ctx, "bc", 2, ready, nullptr), xErrno_Ok);
    EXPECT_EQ(xHttpCtxEndStream(ctx), xErrno_Ok);
  };
  ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  conf.pattern = "GET /interrupt";
  conf.on_done = [](xHttpCtx *ctx, void *) {
    EXPECT_EQ(xHttpCtxTryWrite(ctx, "a", 1, [](xHttpCtx *, void *) {}, nullptr), xErrno_Ok);
    EXPECT_EQ(xHttpCtxAbortStream(ctx), xErrno_Ok);
  };
  ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  listen_and_pump();
  for (bool complete : {true, false}) {
    int fd = connect_to(port);
    ASSERT_GE(fd, 0);
    std::string path = complete ? "/stream" : "/interrupt";
    ASSERT_TRUE(
      send_str(fd, "GET " + path + " HTTP/1.1\r\nHost: local\r\nConnection: close\r\n\r\n"));
    run_for(loop, 25);
    auto reply = recv_all(fd);
    for (;;) {
      auto rest = recv_all(fd);
      if (rest.empty()) break;
      reply += rest;
    }
    close(fd);
    EXPECT_NE(reply.find("Transfer-Encoding: chunked\r\n"), std::string::npos);
    EXPECT_EQ(reply.find("Content-Length:"), std::string::npos);
    auto split = reply.find("\r\n\r\n");
    ASSERT_NE(split, std::string::npos);
    EXPECT_EQ(reply.substr(split + 4), complete ? "1\r\na\r\n2\r\nbc\r\n0\r\n\r\n" : "1\r\na\r\n");
  }
}

TEST_F(HttpServerTest, FramedWritesReuseOnlyAfterEndAndDrainTheLastResponse) {
  struct Requests {
    xHttpCtx        *pending = nullptr;
    std::atomic<int> admitted{0};
    int              closed  = 0;
    int              drained = 0;
  } state;
  xHttpRouteConf conf = {};
  conf.pattern        = "GET /stream";
  conf.arg            = &state;
  conf.on_done        = [](xHttpCtx *ctx, void *arg) {
    auto &requests = *static_cast<Requests *>(arg);
    EXPECT_EQ(requests.pending, nullptr);
    EXPECT_EQ(requests.closed, requests.admitted.load());
    requests.pending = ctx;
    int index        = ++requests.admitted;
    EXPECT_EQ(xHttpCtxTryWrite(ctx, "abc", 3, [](xHttpCtx *, void *) {}, nullptr), xErrno_Ok);
    if (index == 2) EXPECT_EQ(xHttpCtxEndStream(ctx), xErrno_Ok);
    EXPECT_EQ(requests.pending, ctx);
  };
  conf.on_close = [](xHttpCtx *ctx, void *arg) {
    auto &requests = *static_cast<Requests *>(arg);
    EXPECT_EQ(requests.pending, ctx);
    requests.pending = nullptr;
    ++requests.closed;
  };
  ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  listen_and_pump();
  int fd = connect_to(port);
  ASSERT_GE(fd, 0);
  const std::string get = "GET /stream HTTP/1.1\r\nHost: local\r\n\r\n";
  ASSERT_TRUE(send_str(fd, get + get + get + get));
  run_until_count(loop, state.admitted, 1, 1000);
  ASSERT_EQ(state.admitted.load(), 1);
  EXPECT_EQ(state.closed, 0);
  ASSERT_EQ(xHttpCtxEndStream(state.pending), xErrno_Ok);
  run_until_count(loop, state.admitted, 3, 1000);
  ASSERT_EQ(state.admitted.load(), 3);
  EXPECT_EQ(state.closed, 2);
  auto drained = [](void *arg) { ++static_cast<Requests *>(arg)->drained; };
  ASSERT_EQ(xHttpServerShutdown(server, drained, &state), xErrno_Ok);
  EXPECT_EQ(state.drained, 0);
  ASSERT_EQ(xHttpCtxEndStream(state.pending), xErrno_Ok);
  EXPECT_EQ(state.closed, 3);
  EXPECT_EQ(state.drained, 1);
  std::string reply;
  for (;;) {
    auto part = recv_all(fd);
    if (part.empty()) break;
    reply += part;
  }
  close(fd);
  const std::string response = "HTTP/1.1 200 OK\r\nConnection: keep-alive\r\n"
                               "Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n";
  EXPECT_EQ(reply, response + response + response);
}

TEST_F(HttpServerTest, FramedWritesUseConnectionCloseForHttp10) {
  route("GET /stream", [](xHttpCtx *ctx, void *) {
    EXPECT_EQ(xHttpCtxTryWrite(ctx, "abc", 3, [](xHttpCtx *, void *) {}, nullptr), xErrno_Ok);
    EXPECT_EQ(xHttpCtxEndStream(ctx), xErrno_Ok);
  });
  listen_and_pump();
  int fd = connect_to(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(send_str(fd, "GET /stream HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"));
  run_for(loop, 50);
  auto reply = recv_all(fd);
  reply += recv_all(fd);
  close(fd);
  EXPECT_EQ(reply, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nabc");
}

/* ───────────────────── Write and Send are mutually exclusive ─────────── */

static void write_then_send_handler(xHttpCtx *ctx, void *arg) {
  xHttpCtxWrite(ctx, "data", 4);
  xErrno err   = xHttpCtxSend(ctx, "body", 4);
  auto  *c     = static_cast<HandlerCtx *>(arg);
  c->last_body = (err == xErrno_InvalidState) ? "InvalidState" : "Other";
  c->call_count.fetch_add(1, std::memory_order_release);
  xHttpCtxEndStream(ctx);
}

TEST_F(HttpServerTest, WriteAndSendMutuallyExclusive) {
  HandlerCtx ctx;
  route("GET /mix", write_then_send_handler, &ctx);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string request = "GET /mix HTTP/1.1\r\nHost: localhost\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));

  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_EQ(ctx.call_count.load(), 1);
  EXPECT_EQ(ctx.last_body, "InvalidState");
}

/* ───────────────────── Parameterized route: /users/:id ───────────────── */

static void param_handler(xHttpCtx *ctx, void *arg) {
  auto *c = static_cast<ParamHandlerCtx *>(arg);
  c->call_count.fetch_add(1, std::memory_order_release);

  size_t      len = 0;
  const char *id  = xHttpCtxParam(ctx, "id", &len);
  if (id && len > 0) c->param_id.assign(id, len);

  char body[128];
  int  blen = snprintf(body, sizeof(body), "id=%s", c->param_id.c_str());
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
  xHttpCtxSend(ctx, body, static_cast<size_t>(blen));
}

TEST_F(HttpServerTest, ParamRouteBasic) {
  ParamHandlerCtx ctx;
  route("GET /users/:id", param_handler, &ctx);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string request = "GET /users/42 HTTP/1.1\r\nHost: localhost\r\n"
                        "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));
  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_EQ(ctx.call_count.load(), 1);
  EXPECT_EQ(ctx.param_id, "42");
  EXPECT_NE(response.find("HTTP/1.1 200 OK"), std::string::npos);
  EXPECT_NE(response.find("id=42"), std::string::npos);
}

TEST_F(HttpServerTest, ParamRouteStringId) {
  ParamHandlerCtx ctx;
  route("GET /users/:id", param_handler, &ctx);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string request = "GET /users/alice HTTP/1.1\r\nHost: localhost\r\n"
                        "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));
  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_EQ(ctx.call_count.load(), 1);
  EXPECT_EQ(ctx.param_id, "alice");
  EXPECT_NE(response.find("id=alice"), std::string::npos);
}

/* ───────────────────── Multiple params: /users/:id/posts/:pid ────────── */

static void multi_param_handler(xHttpCtx *ctx, void *arg) {
  auto *c = static_cast<ParamHandlerCtx *>(arg);
  c->call_count.fetch_add(1, std::memory_order_release);

  size_t      id_len = 0, action_len = 0;
  const char *id     = xHttpCtxParam(ctx, "id", &id_len);
  const char *action = xHttpCtxParam(ctx, "action", &action_len);
  if (id && id_len > 0) c->param_id.assign(id, id_len);
  if (action && action_len > 0) c->param_action.assign(action, action_len);

  char body[256];
  int  blen =
    snprintf(body, sizeof(body), "id=%s,action=%s", c->param_id.c_str(), c->param_action.c_str());
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSend(ctx, body, static_cast<size_t>(blen));
}

TEST_F(HttpServerTest, ParamRouteMultipleParams) {
  ParamHandlerCtx ctx;
  route("GET /users/:id/:action", multi_param_handler, &ctx);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string request = "GET /users/99/edit HTTP/1.1\r\nHost: localhost\r\n"
                        "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));
  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_EQ(ctx.call_count.load(), 1);
  EXPECT_EQ(ctx.param_id, "99");
  EXPECT_EQ(ctx.param_action, "edit");
  EXPECT_NE(response.find("id=99,action=edit"), std::string::npos);
}

/* ───────────────────── Param route: 404 when extra segments ─────────── */

TEST_F(HttpServerTest, ParamRouteExtraSegments404) {
  ParamHandlerCtx ctx;
  route("GET /users/:id", param_handler, &ctx);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string request = "GET /users/42/extra HTTP/1.1\r\nHost: localhost\r\n"
                        "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));
  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_EQ(ctx.call_count.load(), 0);
  EXPECT_NE(response.find("404"), std::string::npos);
}

/* ───────────────────── Param route: missing param returns NULL ───────── */

static void missing_param_handler(xHttpCtx *ctx, void *arg) {
  auto *c = static_cast<ParamHandlerCtx *>(arg);
  c->call_count.fetch_add(1, std::memory_order_release);

  size_t      len = 0;
  const char *val = xHttpCtxParam(ctx, "nonexistent", &len);
  c->param_id     = val ? "found" : "null";

  xHttpCtxSend(ctx, "ok", 2);
}

TEST_F(HttpServerTest, ParamRouteNonexistentParam) {
  ParamHandlerCtx ctx;
  route("GET /items/:id", missing_param_handler, &ctx);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string request = "GET /items/7 HTTP/1.1\r\nHost: localhost\r\n"
                        "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));
  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_EQ(ctx.call_count.load(), 1);
  EXPECT_EQ(ctx.param_id, "null");
}

/* ───────────────────── Static route takes priority over param route ──── */

TEST_F(HttpServerTest, StaticRoutePriorityOverParam) {
  HandlerCtx      static_ctx;
  ParamHandlerCtx param_ctx;

  {
    xHttpRouteConf conf = {};
    conf.pattern        = "GET /users/me";
    conf.on_done        = echo_handler;
    conf.arg            = &static_ctx;
    ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  }
  {
    xHttpRouteConf conf = {};
    conf.pattern        = "GET /users/:id";
    conf.on_done        = param_handler;
    conf.arg            = &param_ctx;
    ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  }
  listen_and_pump();

  {
    int fd = connect_to(port);
    ASSERT_GE(fd, 0);
    std::string request = "GET /users/me HTTP/1.1\r\nHost: localhost\r\n"
                          "Connection: close\r\n\r\n";
    ASSERT_TRUE(send_str(fd, request));
    run_for(loop, 100);
    std::string response = recv_all(fd);
    close(fd);
    EXPECT_EQ(static_ctx.call_count.load(), 1);
    EXPECT_EQ(param_ctx.call_count.load(), 0);
  }

  {
    int fd = connect_to(port);
    ASSERT_GE(fd, 0);
    std::string request = "GET /users/42 HTTP/1.1\r\nHost: localhost\r\n"
                          "Connection: close\r\n\r\n";
    ASSERT_TRUE(send_str(fd, request));
    run_for(loop, 100);
    std::string response = recv_all(fd);
    close(fd);
    EXPECT_EQ(param_ctx.call_count.load(), 1);
    EXPECT_EQ(param_ctx.param_id, "42");
  }
}

/* ───────────────────── Param route with method filtering ─────────────── */

TEST_F(HttpServerTest, ParamRouteMethodNotAllowed) {
  ParamHandlerCtx ctx;
  route("GET /items/:id", param_handler, &ctx);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);

  std::string request = "POST /items/5 HTTP/1.1\r\nHost: localhost\r\n"
                        "Content-Length: 0\r\n"
                        "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));
  run_for(loop, 100);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_EQ(ctx.call_count.load(), 0);
  EXPECT_NE(response.find("405"), std::string::npos);
}

/* ───────────────────── Deferred response ─────────────────────────────── */

struct YieldCtx {
  std::atomic<int>  call_count{0};
  xHttpCtx         *stored_ctx{nullptr};
  std::atomic<bool> send_done{false};
  std::string       response_body;
};

static void yield_handler(xHttpCtx *ctx, void *arg) {
  YieldCtx *c = reinterpret_cast<YieldCtx *>(arg);
  c->call_count.fetch_add(1);

  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");

  /* Don't send — store ctx for later. Handler return does nothing. */
  c->stored_ctx = ctx;
}

static void deferred_send(YieldCtx *c) {
  if (c->stored_ctx) {
    xHttpCtxSend(c->stored_ctx, c->response_body.c_str(), c->response_body.size());
    c->stored_ctx = nullptr;
    c->send_done.store(true);
  }
}

TEST_F(HttpServerTest, DeferredResponseSend) {
  YieldCtx ctx;
  ctx.response_body = "hello from deferred";

  route("GET /yielded", yield_handler, &ctx);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);
  std::string request = "GET /yielded HTTP/1.1\r\nHost: localhost\r\n"
                        "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));

  run_for(loop, 50);
  EXPECT_EQ(ctx.call_count.load(), 1);
  EXPECT_NE(ctx.stored_ctx, nullptr);
  EXPECT_FALSE(ctx.send_done.load());

  {
    char    buf[64];
    ssize_t n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
    EXPECT_LT(n, 0) << "Expected no data yet, got: " << std::string(buf, n > 0 ? n : 0);
  }

  deferred_send(&ctx);
  EXPECT_TRUE(ctx.send_done.load());

  run_for(loop, 50);

  std::string response = recv_all(fd);
  close(fd);

  EXPECT_NE(response.find("200"), std::string::npos);
  EXPECT_NE(response.find("hello from deferred"), std::string::npos);
  EXPECT_NE(response.find("Connection: close"), std::string::npos);
}

TEST_F(HttpServerTest, ShutdownStopsAdmissionClosesIdleAndFinishesDeferredResponse) {
  YieldCtx ctx;
  ctx.response_body = "finished";
  route("GET /later", yield_handler, &ctx);
  listen_and_pump();
  int idle = connect_to(port);
  int busy = connect_to(port);
  ASSERT_GE(idle, 0);
  ASSERT_GE(busy, 0);
  ASSERT_TRUE(send_str(busy, "GET /later HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  run_until_count(loop, ctx.call_count, 1, 2000);
  ASSERT_NE(ctx.stored_ctx, nullptr);

  auto destroy = [](void *arg) {
    auto &owner = *static_cast<xHttpServer *>(arg);
    xHttpServerDestroy(owner);
    owner = nullptr;
  };
  ASSERT_EQ(xHttpServerShutdown(server, destroy, &server), xErrno_Ok);
  ASSERT_NE(server, nullptr);
  EXPECT_EQ(xHttpServerPort(server), 0);
  EXPECT_EQ(xHttpServerListen(server, "127.0.0.1", port), xErrno_InvalidState);
  EXPECT_EQ(xHttpServerShutdown(server, nullptr, nullptr), xErrno_InvalidState);
  pollfd closed{idle, POLLIN, 0};
  ASSERT_GT(poll(&closed, 1, 1000), 0);
  char byte;
  EXPECT_EQ(recv(idle, &byte, 1, MSG_DONTWAIT), 0);
  ASSERT_TRUE(send_str(busy, "GET /later HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(ctx.call_count.load(), 1);
  deferred_send(&ctx);
  EXPECT_EQ(server, nullptr);
  auto response = recv_all(busy);
  EXPECT_NE(response.find("Connection: close"), std::string::npos);
  EXPECT_NE(response.find("finished"), std::string::npos);
  close(idle);
  close(busy);
}

TEST_F(HttpServerTest, FailedDeferredWriteReleasesADrainingConnection) {
  YieldCtx ctx;
  route("GET /later", yield_handler, &ctx);
  listen_and_pump();
  int fd = connect_to(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(send_str(fd, "GET /later HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  run_until_count(loop, ctx.call_count, 1, 2000);
  ASSERT_NE(ctx.stored_ctx, nullptr);

  int  drained = 0;
  auto done    = [](void *arg) { ++*static_cast<int *>(arg); };
  ASSERT_EQ(xHttpServerShutdown(server, done, &drained), xErrno_Ok);
  EXPECT_EQ(drained, 0);
  // End the local write side to make the next send fail deterministically.
  auto *stream = static_cast<xHttpStream_ *>(ctx.stored_ctx->internal_);
  ASSERT_EQ(shutdown(xSocketFd(stream->conn->sock), SHUT_WR), 0);
  EXPECT_EQ(xHttpCtxSend(ctx.stored_ctx, "finished", 8), xErrno_SysError);
  EXPECT_EQ(drained, 1);
  close(fd);
}

TEST_F(HttpServerTest, PipelinedRequestWaitsUntilTheDeferredResponseIsSent) {
  YieldCtx first;
  first.response_body = "first";
  HandlerCtx second;
  route("GET /first", yield_handler, &first);
  route("GET /second", echo_handler, &second);
  listen_and_pump();
  int fd = connect_to(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(send_str(fd, "GET /first HTTP/1.1\r\nHost: localhost\r\n\r\n"
                           "GET /second HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
  run_until_count(loop, first.call_count, 1, 1000);
  EXPECT_EQ(second.call_count.load(), 0);
  ASSERT_NE(first.stored_ctx, nullptr);
  deferred_send(&first);
  run_until_count(loop, second.call_count, 1, 1000);
  EXPECT_EQ(second.call_count.load(), 1);
  std::string data = recv_all(fd);
  if (data.find("firstHTTP/1.1") == std::string::npos) data += recv_all(fd);
  EXPECT_NE(data.find("firstHTTP/1.1 200"), std::string::npos);
  close(fd);
}

TEST_F(HttpServerTest, DeferredResponseMultipleConcurrent) {
  YieldCtx ctx_a, ctx_b;
  ctx_a.response_body = "response A";
  ctx_b.response_body = "response B";

  route("GET /a", yield_handler, &ctx_a);
  route("GET /b", yield_handler, &ctx_b);
  listen_and_pump();

  int fd_a = connect_to(port);
  ASSERT_GE(fd_a, 0);
  int fd_b = connect_to(port);
  ASSERT_GE(fd_b, 0);

  std::string req_a = "GET /a HTTP/1.1\r\nHost: localhost\r\n"
                      "Connection: close\r\n\r\n";
  std::string req_b = "GET /b HTTP/1.1\r\nHost: localhost\r\n"
                      "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd_a, req_a));
  ASSERT_TRUE(send_str(fd_b, req_b));

  run_for(loop, 100);
  EXPECT_EQ(ctx_a.call_count.load(), 1);
  EXPECT_EQ(ctx_b.call_count.load(), 1);
  EXPECT_NE(ctx_a.stored_ctx, nullptr);
  EXPECT_NE(ctx_b.stored_ctx, nullptr);

  deferred_send(&ctx_a);
  deferred_send(&ctx_b);

  run_for(loop, 100);

  std::string resp_a = recv_all(fd_a);
  std::string resp_b = recv_all(fd_b);
  close(fd_a);
  close(fd_b);

  EXPECT_NE(resp_a.find("200"), std::string::npos);
  EXPECT_NE(resp_a.find("response A"), std::string::npos);
  EXPECT_NE(resp_b.find("200"), std::string::npos);
  EXPECT_NE(resp_b.find("response B"), std::string::npos);
}

TEST_F(HttpServerTest, YieldedResponseWithoutResumeNoResponse) {
  YieldCtx ctx;
  ctx.response_body = "never sent";

  route("GET /leak", yield_handler, &ctx);
  listen_and_pump();

  int fd = connect_to(port);
  ASSERT_GE(fd, 0);
  std::string request = "GET /leak HTTP/1.1\r\nHost: localhost\r\n"
                        "Connection: close\r\n\r\n";
  ASSERT_TRUE(send_str(fd, request));

  run_for(loop, 100);
  EXPECT_EQ(ctx.call_count.load(), 1);

  close(fd);
}
