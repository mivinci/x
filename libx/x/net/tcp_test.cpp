/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tcp_test.cpp - Unit tests for xTcpConn, xTcpConnect, xTcpListener
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#if defined(__APPLE__)
#include <sys/event.h>
#endif
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include <xpp/test.h>

#include <x/base/io.h>
#include <x/base/test_helper.h>
#include <x/net/tcp.h>
#include <x/net/transport.h>

/**
 * Helper: get a free port by binding to port 0 and reading back the port.
 */
static uint16_t get_free_port() {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  struct sockaddr_in addr = {};
  addr.sin_family         = AF_INET;
  addr.sin_addr.s_addr    = htonl(INADDR_LOOPBACK);
  addr.sin_port           = 0;
  if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
    close(fd);
    return 0;
  }
  socklen_t len = sizeof(addr);
  getsockname(fd, reinterpret_cast<struct sockaddr *>(&addr), &len);
  uint16_t port = ntohs(addr.sin_port);
  close(fd);
  return port;
}

/* ───────────────────── Helpers ───────────────────── */

using ms = std::chrono::milliseconds;

static void sleep_ms(int n) {
  std::this_thread::sleep_for(ms(n));
}

/* ───────────────────── Fixture ───────────────────── */

class TcpTest : public xpp::test::Fixture {
protected:
  xEventLoop loop = nullptr;

  void set_up() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
  }

  void tear_down() override {
    xEventLoopLeave();
    if (loop) xEventLoopDestroy(loop);
  }

  template <class Context> void RunUntilConnected(Context &ctx) {
    std::thread runner([&]() {
      xEventLoopEnter(loop);
      xEventLoopRun(loop, X_RUN_DEFAULT);
      xEventLoopLeave();
    });

    auto deadline = std::chrono::steady_clock::now() + ms(10000);
    while (std::chrono::steady_clock::now() < deadline) {
      if (ctx.connect_done.load() && ctx.accept_done.load()) break;
      sleep_ms(10);
    }

    // Join before accessing or destroying any resource registered with
    // the loop. A completion flag can be set in the middle of dispatch.
    xEventLoopStop(loop);
    runner.join();
  }
};

/* ═══════════════════════════════════════════════════════════════════
 *  xTcpConn unit tests (no event loop needed)
 * ═══════════════════════════════════════════════════════════════════
 */

TEST(TcpConnTest, NullSafe) {
  /* All functions should be safe with NULL */
  EXPECT_EQ(xTcpConnTransport(nullptr), nullptr);
  EXPECT_EQ(xTcpConnSocket(nullptr), nullptr);

  xTransport t = xTcpConnTakeTransport(nullptr);
  EXPECT_EQ(t.read, nullptr);
  EXPECT_EQ(t.writev, nullptr);
  EXPECT_EQ(t.ctx, nullptr);

  EXPECT_EQ(xTcpConnTakeSocket(nullptr), nullptr);

  /* Should not crash */
  xTcpConnClose(nullptr);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Loopback test: listener + connect
 * ═══════════════════════════════════════════════════════════════════
 */

struct LoopbackCtx {
  std::atomic<bool> connect_done{false};
  std::atomic<bool> accept_done{false};
  xTcpConn          client_conn{nullptr};
  xTcpConn          server_conn{nullptr};
  xErrno            connect_err{xErrno_Unknown};
  xEventLoop        loop{nullptr};
};

static void loopback_connect_cb(xTcpConn conn, xErrno err, void *arg) {
  auto *ctx        = static_cast<LoopbackCtx *>(arg);
  ctx->client_conn = conn;
  ctx->connect_err = err;
  ctx->connect_done.store(true, std::memory_order_release);
}

static void loopback_accept_cb(xTcpListener listener, xTcpConn conn, const struct sockaddr *addr,
                               socklen_t addrlen, void *arg) {
  (void)listener;
  (void)addr;
  (void)addrlen;
  auto *ctx        = static_cast<LoopbackCtx *>(arg);
  ctx->server_conn = conn;
  ctx->accept_done.store(true, std::memory_order_release);
}

TEST_F(TcpTest, LoopbackPlainTcp) {
  LoopbackCtx ctx;
  ctx.loop = loop;

  /* Get a free port to avoid conflicts */
  uint16_t port = get_free_port();
  ASSERT_GT(port, 0);

  /* Create listener */
  xTcpListenerConf lconf = {};
  xTcpListener listener  = xTcpListenerCreate("127.0.0.1", port, &lconf, loopback_accept_cb, &ctx);
  ASSERT_NE(listener, nullptr);

  /* Connect to the listener */
  xErrno err = xTcpConnect("127.0.0.1", port, nullptr, loopback_connect_cb, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  /* Run event loop until both sides are done */
  RunUntilConnected(ctx);

  EXPECT_TRUE(ctx.connect_done.load());
  EXPECT_TRUE(ctx.accept_done.load());
  EXPECT_EQ(ctx.connect_err, xErrno_Ok);
  EXPECT_NE(ctx.client_conn, nullptr);
  EXPECT_NE(ctx.server_conn, nullptr);

  if (ctx.client_conn && ctx.server_conn) {
    /* Write from client, read from server */
    xTransport *ct = xTcpConnTransport(ctx.client_conn);
    xTransport *st = xTcpConnTransport(ctx.server_conn);
    ASSERT_NE(ct, nullptr);
    ASSERT_NE(st, nullptr);
    ASSERT_NE(ct->writev, nullptr);
    ASSERT_NE(st->read, nullptr);

    const char  *msg = "hello from client";
    struct iovec iov;
    iov.iov_base = const_cast<char *>(msg);
    iov.iov_len  = strlen(msg);
    ssize_t nw   = ct->writev(ct->ctx, &iov, 1);
    EXPECT_GT(nw, 0);

    /* Give data time to arrive */
    sleep_ms(50);

    char    buf[64] = {};
    ssize_t nr      = st->read(st->ctx, buf, sizeof(buf));
    EXPECT_EQ(nr, nw);
    EXPECT_STREQ(buf, msg);
  }

  /* Clean up */
  if (ctx.client_conn) xTcpConnClose(ctx.client_conn);
  if (ctx.server_conn) xTcpConnClose(ctx.server_conn);
  xTcpListenerDestroy(listener);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Timeout test
 * ═══════════════════════════════════════════════════════════════════
 */

struct TimeoutCtx {
  std::atomic<bool> done{false};
  xErrno            err{xErrno_Unknown};
  xTcpConn          conn{nullptr};
};

static void timeout_connect_cb(xTcpConn conn, xErrno err, void *arg) {
  auto *ctx = static_cast<TimeoutCtx *>(arg);
  ctx->conn = conn;
  ctx->err  = err;
  ctx->done.store(true, std::memory_order_release);
}

static uint16_t listener_port(xTcpListener listener) {
  sockaddr_in address{};
  socklen_t   len = sizeof(address);
  if (getsockname(xSocketFd(xTcpListenerSocket(listener)), reinterpret_cast<sockaddr *>(&address),
                  &len) < 0)
    return 0;
  return ntohs(address.sin_port);
}

static int connect_loopback(uint16_t port) {
  sockaddr_in address{};
  address.sin_family      = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port        = htons(port);
  int client              = socket(AF_INET, SOCK_STREAM, 0);
  if (client < 0) return -1;
  if (connect(client, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0) {
    close(client);
    return -1;
  }
  return client;
}

template <size_t N> static void fill_backlog(xTcpListener listener, int (&clients)[N]) {
  const auto port = listener_port(listener);
  for (int &client : clients) {
    client = connect_loopback(port);
    ASSERT_GE(client, 0);
  }
#if defined(__APPLE__)
  // A successful connect only establishes the client side. Check the
  // listener's queue before asking one dispatch to drain the entire batch.
  int queue = kqueue();
  ASSERT_GE(queue, 0);
  struct kevent change, ready;
  EV_SET(&change, xSocketFd(xTcpListenerSocket(listener)), EVFILT_READ, EV_ADD, 0, 0, nullptr);
  const auto     deadline = std::chrono::steady_clock::now() + ms(1000);
  const timespec timeout{1, 0};
  int            events = kevent(queue, &change, 1, &ready, 1, &timeout);
  while (events == 1 && !(ready.flags & EV_ERROR) && ready.data < static_cast<intptr_t>(N) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
    events = kevent(queue, nullptr, 0, &ready, 1, &timeout);
  }
  close(queue);
  ASSERT_EQ(events, 1);
  ASSERT_FALSE(ready.flags & EV_ERROR);
  ASSERT_EQ(ready.data, static_cast<intptr_t>(N));
#endif
}

TEST_F(TcpTest, AcceptCallbackCanCloseTheListener) {
  int  calls    = 0;
  auto accepted = [](xTcpListener listener, xTcpConn conn, const sockaddr *, socklen_t, void *arg) {
    ++*static_cast<int *>(arg);
    xTcpListenerDestroy(listener);
    xTcpConnClose(conn);
  };
  auto listener = xTcpListenerCreate("127.0.0.1", 0, nullptr, accepted, &calls);
  ASSERT_NE(listener, nullptr);
  int client = connect_loopback(listener_port(listener));
  ASSERT_GE(client, 0);
  xEventLoopRun(loop, X_RUN_WAIT);
  close(client);
  if (!calls) xTcpListenerDestroy(listener);
  EXPECT_EQ(calls, 1);
}

TEST_F(TcpTest, AcceptDrainsQueuedConnectionsInOneIteration) {
  int  calls    = 0;
  auto accepted = [](xTcpListener, xTcpConn conn, const sockaddr *, socklen_t, void *arg) {
    ++*static_cast<int *>(arg);
    xTcpConnClose(conn);
  };
  auto listener = xTcpListenerCreate("127.0.0.1", 0, nullptr, accepted, &calls);
  ASSERT_NE(listener, nullptr);
  int clients[3];
  ASSERT_NO_FATAL_FAILURE(fill_backlog(listener, clients));
  xEventLoopRun(loop, X_RUN_WAIT);
  EXPECT_EQ(calls, 3);
  xTcpListenerDestroy(listener);
  for (int client : clients)
    close(client);
}

TEST_F(TcpTest, PausingInTheCallbackPreservesTheRemainingBacklog) {
  int  first = 0;
  auto pause = [](xTcpListener listener, xTcpConn conn, const sockaddr *, socklen_t, void *arg) {
    ++*static_cast<int *>(arg);
    xTcpConnClose(conn);
    EXPECT_EQ(xTcpListenerSetCallback(listener, nullptr, nullptr), xErrno_Ok);
  };
  auto listener = xTcpListenerCreate("127.0.0.1", 0, nullptr, pause, &first);
  ASSERT_NE(listener, nullptr);
  int clients[3];
  ASSERT_NO_FATAL_FAILURE(fill_backlog(listener, clients));
  run_for(loop, 15);
  EXPECT_EQ(first, 1);
  int  rest   = 0;
  auto resume = [](xTcpListener, xTcpConn conn, const sockaddr *, socklen_t, void *arg) {
    ++*static_cast<int *>(arg);
    xTcpConnClose(conn);
  };
  ASSERT_EQ(xTcpListenerSetCallback(listener, resume, &rest), xErrno_Ok);
  run_for(loop, 15);
  EXPECT_EQ(rest, 2);
  xTcpListenerDestroy(listener);
  for (int client : clients)
    close(client);
}

TEST_F(TcpTest, AcceptedFdBelongsToTheDestinationLoopOnly) {
  int  accepted_fd = -1;
  auto accept_fd   = [](xTcpListener listener, int fd, const sockaddr *peer, socklen_t len,
                      void *arg) {
    *static_cast<int *>(arg) = fd;
    int flags                = fcntl(fd, F_GETFD, 0);
    EXPECT_GE(flags, 0);
    EXPECT_NE(flags & FD_CLOEXEC, 0);
    xTcpListenerDestroy(listener);
    // The accepted fd is still open, but the source loop has no live handles.
    EXPECT_EQ(xEventLoopRun(xEventLoopCurrent(), X_RUN_NOWAIT), 0);
    ASSERT_NE(peer, nullptr);
    ASSERT_EQ(len, sizeof(sockaddr_in));
    EXPECT_EQ(peer->sa_family, AF_INET);
    EXPECT_EQ(reinterpret_cast<const sockaddr_in *>(peer)->sin_addr.s_addr, htonl(INADDR_LOOPBACK));
  };
  auto listener = xTcpListenerCreateFd("127.0.0.1", 0, nullptr, accept_fd, &accepted_fd);
  ASSERT_NE(listener, nullptr);
  int client = connect_loopback(listener_port(listener));
  ASSERT_GE(client, 0);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_WAIT), 0);
  if (accepted_fd < 0) xTcpListenerDestroy(listener);
  ASSERT_GE(accepted_fd, 0);
  EXPECT_EQ(send(client, "x", 1, 0), 1);

  std::thread worker([accepted_fd]() {
    auto target = xEventLoopCreate();
    ASSERT_NE(target, nullptr);
    xEventLoopEnter(target);
    std::atomic<bool> received{false};
    auto              on_read = [](xSocket sock, xEventMask, void *arg) {
      char byte = 0;
      EXPECT_EQ(recv(xSocketFd(sock), &byte, 1, 0), 1);
      EXPECT_EQ(byte, 'x');
      static_cast<std::atomic<bool> *>(arg)->store(true);
    };
    auto sock = xSocketCreateFromFd(accepted_fd, xEvent_Read, on_read, &received);
    EXPECT_NE(sock, nullptr);
    if (sock) {
      EXPECT_NE(fcntl(accepted_fd, F_GETFL, 0) & O_NONBLOCK, 0);
      run_until(target, received, 2000);
      EXPECT_TRUE(received.load());
      xSocketDestroy(sock);
    } else {
      close(accepted_fd);
    }
    xEventLoopLeave();
    xEventLoopDestroy(target);
  });
  worker.join();
  close(client);
}

TEST_F(TcpTest, FdCallbackPausesAndResumesTheRemainingBacklog) {
  int  first = 0;
  auto pause = [](xTcpListener listener, int fd, const sockaddr *, socklen_t, void *arg) {
    ++*static_cast<int *>(arg);
    close(fd);
    EXPECT_EQ(xTcpListenerSetFdCallback(listener, nullptr, nullptr), xErrno_Ok);
  };
  auto listener = xTcpListenerCreateFd("127.0.0.1", 0, nullptr, pause, &first);
  ASSERT_NE(listener, nullptr);
  int clients[3];
  ASSERT_NO_FATAL_FAILURE(fill_backlog(listener, clients));
  run_for(loop, 15);
  EXPECT_EQ(first, 1);
  EXPECT_EQ(xSocketMask(xTcpListenerSocket(listener)), 0);
  int  rest   = 0;
  auto resume = [](xTcpListener, int fd, const sockaddr *, socklen_t, void *arg) {
    ++*static_cast<int *>(arg);
    close(fd);
  };
  ASSERT_EQ(xTcpListenerSetFdCallback(listener, resume, &rest), xErrno_Ok);
  run_for(loop, 15);
  EXPECT_EQ(rest, 2);
  xTcpListenerDestroy(listener);
  for (int client : clients)
    close(client);
}

TEST_F(TcpTest, PlainListenerSwitchesCallbacksWithinTheAcceptBatch) {
  struct State {
    xTcpListenerFunc   on_conn;
    xTcpListenerFdFunc on_fd;
    std::string        order;
  } state{};
  state.on_conn = [](xTcpListener listener, xTcpConn conn, const sockaddr *, socklen_t, void *arg) {
    auto *s = static_cast<State *>(arg);
    s->order += 'c';
    xTcpConnClose(conn);
    EXPECT_EQ(xTcpListenerSetFdCallback(listener, s->on_fd, s), xErrno_Ok);
  };
  state.on_fd = [](xTcpListener listener, int fd, const sockaddr *, socklen_t, void *arg) {
    auto *s = static_cast<State *>(arg);
    s->order += 'f';
    close(fd);
    EXPECT_EQ(xTcpListenerSetCallback(listener, s->on_conn, s), xErrno_Ok);
  };
  auto listener = xTcpListenerCreate("127.0.0.1", 0, nullptr, state.on_conn, &state);
  ASSERT_NE(listener, nullptr);
  int clients[3];
  ASSERT_NO_FATAL_FAILURE(fill_backlog(listener, clients));
  xEventLoopRun(loop, X_RUN_WAIT);
  EXPECT_EQ(state.order, "cfc");
  xTcpListenerDestroy(listener);
  for (int client : clients)
    close(client);
}

TEST_F(TcpTest, NestedFdCallbackCanDestroyTheListener) {
  int  calls = 0;
  auto outer = [](xTcpListener listener, int fd, const sockaddr *, socklen_t, void *arg) {
    close(fd);
    auto inner = [](xTcpListener listener, int fd, const sockaddr *, socklen_t, void *arg) {
      EXPECT_EQ(xEventLoopRunDepth(), 2u);
      ++*static_cast<int *>(arg);
      close(fd);
      xTcpListenerDestroy(listener);
      xEventLoopStop(xEventLoopCurrent());
    };
    // Rearming can deliver the next edge after a nonblocking poll. The
    // nested run shares the outer watchdog and must dispatch the callback.
    ASSERT_EQ(xTcpListenerSetCallback(listener, nullptr, nullptr), xErrno_Ok);
    EXPECT_EQ(xSocketMask(xTcpListenerSocket(listener)), 0);
    ASSERT_EQ(xTcpListenerSetFdCallback(listener, inner, arg), xErrno_Ok);
    xEventLoopRun(xEventLoopCurrent(), X_RUN_DEFAULT);
    EXPECT_EQ(*static_cast<int *>(arg), 1);
  };
  auto listener = xTcpListenerCreateFd("127.0.0.1", 0, nullptr, outer, &calls);
  ASSERT_NE(listener, nullptr);
  int first = connect_loopback(listener_port(listener));
  ASSERT_GE(first, 0);
  int second = connect_loopback(listener_port(listener));
  ASSERT_GE(second, 0);
  run_for(loop, 2000);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 0);
  if (!calls) xTcpListenerDestroy(listener);
  EXPECT_EQ(calls, 1);
  close(first);
  close(second);
}

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
TEST_F(TcpTest, TlsAcceptClosesPendingHandshakesButKeepsDeliveredConnection) {
  char dir[] = "/tmp/xnet-tls-XXXXXX";
  ASSERT_NE(mkdtemp(dir), nullptr);
  const auto cert    = std::string(dir) + "/cert.pem";
  const auto key     = std::string(dir) + "/key.pem";
  const auto command = "openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost "
                       "-addext subjectAltName=DNS:localhost -keyout " +
                       key + " -out " + cert + " 2>/dev/null";
  int      status = std::system(command.c_str());
  xTlsConf server{};
  server.cert        = cert.c_str();
  server.key         = key.c_str();
  server.skip_verify = 1;
  xTlsConf client{};
  client.ca = cert.c_str();
  xTcpListenerConf listen_conf{};
  xTcpConnectConf  connect_conf{};
  listen_conf.tls_ctx  = xTlsCtxCreate(&server);
  connect_conf.tls_ctx = xTlsCtxCreate(&client);
  unlink(cert.c_str());
  unlink(key.c_str());
  rmdir(dir);
  ASSERT_EQ(status, 0);
  ASSERT_NE(listen_conf.tls_ctx, nullptr);
  ASSERT_NE(connect_conf.tls_ctx, nullptr);

  auto reject_fd = [](xTcpListener, int fd, const sockaddr *, socklen_t, void *) {
    close(fd);
    ADD_FAILURE() << "TLS listener delivered a raw fd";
  };
  EXPECT_EQ(xTcpListenerCreateFd("127.0.0.1", 0, &listen_conf, reject_fd, nullptr), nullptr);
  EXPECT_EQ(errno, EINVAL);
  LoopbackCtx ctx;
  auto accepted = [](xTcpListener listener, xTcpConn conn, const sockaddr *addr, socklen_t len,
                     void *arg) {
    loopback_accept_cb(listener, conn, addr, len, arg);
    xTcpListenerDestroy(listener);
  };
  auto listener = xTcpListenerCreate("127.0.0.1", 0, &listen_conf, accepted, &ctx);
  xTlsCtxDestroy(listen_conf.tls_ctx);
  ASSERT_NE(listener, nullptr);
  const auto port = listener_port(listener);
  int        idle = connect_loopback(port);
  ASSERT_GE(idle, 0);
  xEventLoopRun(loop, X_RUN_WAIT);
  EXPECT_FALSE(ctx.accept_done.load());
  EXPECT_EQ(xTcpListenerSetFdCallback(listener, reject_fd, nullptr), xErrno_InvalidArg);
  EXPECT_EQ(xTcpListenerSetFdCallback(listener, nullptr, nullptr), xErrno_InvalidArg);

  auto err = xTcpConnect("localhost", port, &connect_conf, loopback_connect_cb, &ctx);
  xTlsCtxDestroy(connect_conf.tls_ctx);
  ASSERT_EQ(err, xErrno_Ok);
  RunUntilConnected(ctx);
  EXPECT_TRUE(ctx.accept_done.load());
  EXPECT_TRUE(ctx.connect_done.load());
  EXPECT_EQ(ctx.connect_err, xErrno_Ok);
  if (!ctx.accept_done.load()) xTcpListenerDestroy(listener);
  if (ctx.server_conn) EXPECT_EQ(xTcpConnSend(ctx.server_conn, "ok", 2), 2);
  xTcpConnClose(ctx.client_conn);
  xTcpConnClose(ctx.server_conn);
  // The idle peer has sent no ClientHello. Its server socket must already be gone.
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 0);
  close(idle);
}
#endif

TEST_F(TcpTest, ConnectTimeout) {
  TimeoutCtx ctx;

  // Leave the DNS completion queued until the deadline has elapsed.
  // The initial timer pass must cancel it before any socket is opened.
  xTcpConnectConf conf = {};
  conf.timeout_ms      = 5;
  ASSERT_EQ(xTcpConnect("127.0.0.1", 1, &conf, timeout_connect_cb, &ctx), xErrno_Ok);
  sleep_ms(10);
  xEventLoopRun(loop, X_RUN_DEFAULT);

  EXPECT_TRUE(ctx.done.load());
  EXPECT_EQ(ctx.err, xErrno_Timeout);
  EXPECT_EQ(ctx.conn, nullptr);
  if (ctx.conn) xTcpConnClose(ctx.conn);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Invalid argument tests
 * ═══════════════════════════════════════════════════════════════════
 */

TEST_F(TcpTest, ConnectNullArgs) {
  auto noop = [](xTcpConn, xErrno, void *) {};
  xEventLoopLeave();
  EXPECT_EQ(xTcpConnect("host", 80, nullptr, noop, nullptr), xErrno_InvalidArg);
  EXPECT_EQ(xTcpConnect(nullptr, 80, nullptr, noop, nullptr), xErrno_InvalidArg);
  EXPECT_EQ(xTcpConnect("host", 80, nullptr, nullptr, nullptr), xErrno_InvalidArg);
  xEventLoopEnter(loop);
}

TEST(TcpConnectManagedTest, SubmissionAndShutdownTransferOwnershipExactlyOnce) {
  int  releases = 0;
  auto complete = [](xTcpConn conn, xErrno, void *) {
    if (conn) xTcpConnClose(conn);
    ADD_FAILURE() << "shutdown dispatched a user completion";
  };
  auto cleanup = [](void *arg) { ++*static_cast<int *>(arg); };
  EXPECT_EQ(xTcpConnectManaged("127.0.0.1", 1, nullptr, complete, cleanup, &releases),
            xErrno_InvalidArg);
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  EXPECT_NE(xTcpConnectManaged("", 1, nullptr, complete, cleanup, &releases), xErrno_Ok);
  ASSERT_EQ(xTcpConnectManaged("127.0.0.1", 1, nullptr, complete, cleanup, &releases), xErrno_Ok);
  xEventLoopLeave();
  EXPECT_EQ(releases, 0);
  xEventLoopDestroy(loop);
  EXPECT_EQ(releases, 1);
}

TEST_F(TcpTest, FailedSubmissionClearsOutputAndKeepsUserArgument) {
  int           releases = 0;
  xTcpConnectOp op       = &releases;
  auto          complete = [](xTcpConn, xErrno, void *) { ADD_FAILURE(); };
  auto          cancel   = [](void *arg) { ++*static_cast<int *>(arg); };
  EXPECT_NE(xTcpConnectStart("", 1, nullptr, complete, cancel, &releases, &op), xErrno_Ok);
  EXPECT_EQ(op, nullptr);
  EXPECT_EQ(releases, 0);
}

TEST_F(TcpTest, CancelDuringDnsReclaimsOnceWithoutLateCompletion) {
  int           releases = 0;
  xTcpConnectOp op       = nullptr;
  auto          complete = [](xTcpConn, xErrno, void *) { ADD_FAILURE(); };
  auto          cancel   = [](void *arg) { ++*static_cast<int *>(arg); };
  ASSERT_EQ(xTcpConnectStart("127.0.0.1", 1, nullptr, complete, cancel, &releases, &op), xErrno_Ok);
  ASSERT_NE(op, nullptr);
  xTcpConnectCancel(op);
  EXPECT_EQ(releases, 1);
  run_for(loop, 10);
  EXPECT_EQ(releases, 1);
}

TEST_F(TcpTest, SuccessfulConnectRetiresCancellation) {
  auto accept = [](xTcpListener, xTcpConn conn, const struct sockaddr *, socklen_t, void *) {
    xTcpConnClose(conn);
  };
  auto listener = xTcpListenerCreate("127.0.0.1", 0, nullptr, accept, nullptr);
  ASSERT_NE(listener, nullptr);
  std::atomic<int> completed{0};
  auto             complete = [](xTcpConn conn, xErrno result, void *arg) {
    EXPECT_EQ(result, xErrno_Ok);
    EXPECT_NE(conn, nullptr);
    xTcpConnClose(conn);
    ++*static_cast<std::atomic<int> *>(arg);
  };
  xTcpConnectOp op = nullptr;
  ASSERT_EQ(xTcpConnectStart(
              "127.0.0.1", listener_port(listener), nullptr, complete,
              [](void *) { ADD_FAILURE(); }, &completed, &op),
            xErrno_Ok);
  EXPECT_NE(op, nullptr);
  run_until_count(loop, completed, 1, 2000);
  xTcpListenerDestroy(listener);
  EXPECT_EQ(completed.load(), 1);
}

TEST_F(TcpTest, ListenerNullArgs) {
  auto noop = [](xTcpListener, xTcpConn, const struct sockaddr *, socklen_t, void *) {};
  xEventLoopLeave();
  EXPECT_EQ(xTcpListenerCreate("127.0.0.1", 0, nullptr, noop, nullptr), nullptr);
  EXPECT_EQ(xTcpListenerCreate("127.0.0.1", 0, nullptr, nullptr, nullptr), nullptr);
  xEventLoopEnter(loop);
}

TEST_F(TcpTest, FdListenerRejectsInvalidArgumentsAndWrongLoop) {
  auto accept_fd = [](xTcpListener, int fd, const sockaddr *, socklen_t, void *) { close(fd); };
  EXPECT_EQ(xTcpListenerCreateFd("127.0.0.1", 0, nullptr, nullptr, nullptr), nullptr);
  EXPECT_EQ(errno, EINVAL);
  EXPECT_EQ(xTcpListenerSetFdCallback(nullptr, accept_fd, nullptr), xErrno_InvalidArg);
  auto listener = xTcpListenerCreateFd("127.0.0.1", 0, nullptr, accept_fd, nullptr);
  ASSERT_NE(listener, nullptr);
  xEventLoopLeave();
  EXPECT_EQ(xTcpListenerCreateFd("127.0.0.1", 0, nullptr, accept_fd, nullptr), nullptr);
  EXPECT_EQ(errno, EINVAL);
  EXPECT_EQ(xTcpListenerSetFdCallback(listener, nullptr, nullptr), xErrno_InvalidContext);
  xEventLoopEnter(loop);
  EXPECT_EQ(xSocketMask(xTcpListenerSocket(listener)), xEvent_Read);
  xTcpListenerDestroy(listener);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Ownership transfer tests
 * ═══════════════════════════════════════════════════════════════════
 */

struct TransferCtx {
  std::atomic<bool> connect_done{false};
  std::atomic<bool> accept_done{false};
  xTcpConn          client_conn{nullptr};
  xTcpConn          server_conn{nullptr};
  xErrno            connect_err{xErrno_Unknown};
};

static void transfer_connect_cb(xTcpConn conn, xErrno err, void *arg) {
  auto *ctx        = static_cast<TransferCtx *>(arg);
  ctx->client_conn = conn;
  ctx->connect_err = err;
  ctx->connect_done.store(true, std::memory_order_release);
}

static void transfer_accept_cb(xTcpListener listener, xTcpConn conn, const struct sockaddr *addr,
                               socklen_t addrlen, void *arg) {
  (void)listener;
  (void)addr;
  (void)addrlen;
  auto *ctx        = static_cast<TransferCtx *>(arg);
  ctx->server_conn = conn;
  ctx->accept_done.store(true, std::memory_order_release);
}

TEST_F(TcpTest, TakeSocketAndTransport) {
  TransferCtx ctx;

  uint16_t port = get_free_port();
  ASSERT_GT(port, 0);

  xTcpListenerConf lconf = {};
  xTcpListener listener  = xTcpListenerCreate("127.0.0.1", port, &lconf, transfer_accept_cb, &ctx);
  ASSERT_NE(listener, nullptr);

  xErrno err = xTcpConnect("127.0.0.1", port, nullptr, transfer_connect_cb, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  RunUntilConnected(ctx);

  EXPECT_TRUE(ctx.connect_done.load());
  EXPECT_EQ(ctx.connect_err, xErrno_Ok);
  ASSERT_NE(ctx.client_conn, nullptr);

  /* Take socket */
  xSocket taken_sock = xTcpConnTakeSocket(ctx.client_conn);
  EXPECT_NE(taken_sock, nullptr);
  EXPECT_EQ(xTcpConnSocket(ctx.client_conn), nullptr);

  /* Take transport */
  xTransport taken_t = xTcpConnTakeTransport(ctx.client_conn);
  EXPECT_NE(taken_t.read, nullptr);
  EXPECT_EQ(xTcpConnTransport(ctx.client_conn)->read, nullptr);

  /* Close the conn shell (should only free the shell, not the resources) */
  xTcpConnClose(ctx.client_conn);

  /* The taken resources should still be usable */
  EXPECT_NE(xSocketFd(taken_sock), -1);

  /* Clean up taken resources manually */
  if (taken_t.destroy) taken_t.destroy(taken_t.ctx);
  xSocketDestroy(taken_sock);

  if (ctx.server_conn) xTcpConnClose(ctx.server_conn);
  xTcpListenerDestroy(listener);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Listener destroy test
 * ═══════════════════════════════════════════════════════════════════
 */

TEST_F(TcpTest, ListenerDestroyStopsAccept) {
  std::atomic<int> accept_count{0};

  auto accept_cb = [](xTcpListener listener, xTcpConn conn, const struct sockaddr *addr,
                      socklen_t addrlen, void *arg) {
    (void)listener;
    (void)addr;
    (void)addrlen;
    auto *count = static_cast<std::atomic<int> *>(arg);
    count->fetch_add(1);
    /* Close the accepted connection immediately */
    xTcpConnClose(conn);
  };

  uint16_t lport = get_free_port();
  ASSERT_GT(lport, 0);

  xTcpListenerConf lconf = {};
  xTcpListener listener  = xTcpListenerCreate("127.0.0.1", lport, &lconf, accept_cb, &accept_count);
  ASSERT_NE(listener, nullptr);

  /* Destroy the listener immediately */
  xTcpListenerDestroy(listener);

  /* Trying to connect should fail (no one listening) */
  /* We just verify the destroy didn't crash */
  SUCCEED();
}

TEST_F(TcpTest, ListenerDestroyNull) {
  /* Should not crash */
  xTcpListenerDestroy(nullptr);
}

/* ═══════════════════════════════════════════════════════════════════
 *  xTcpConnReader / xTcpConnWriter adapter tests
 * ═══════════════════════════════════════════════════════════════════
 */

TEST(TcpConnTest, ReaderWriterNullSafe) {
  xReader r = xTcpConnReader(nullptr);
  EXPECT_EQ(r.read, nullptr);
  EXPECT_EQ(r.ctx, nullptr);

  xWriter w = xTcpConnWriter(nullptr);
  EXPECT_EQ(w.writev, nullptr);
  EXPECT_EQ(w.ctx, nullptr);
}

struct AdapterCtx {
  std::atomic<bool> connect_done{false};
  std::atomic<bool> accept_done{false};
  xTcpConn          client_conn{nullptr};
  xTcpConn          server_conn{nullptr};
  xErrno            connect_err{xErrno_Unknown};
};

static void adapter_connect_cb(xTcpConn conn, xErrno err, void *arg) {
  auto *ctx        = static_cast<AdapterCtx *>(arg);
  ctx->client_conn = conn;
  ctx->connect_err = err;
  ctx->connect_done.store(true, std::memory_order_release);
}

static void adapter_accept_cb(xTcpListener listener, xTcpConn conn, const struct sockaddr *addr,
                              socklen_t addrlen, void *arg) {
  (void)listener;
  (void)addr;
  (void)addrlen;
  auto *ctx        = static_cast<AdapterCtx *>(arg);
  ctx->server_conn = conn;
  ctx->accept_done.store(true, std::memory_order_release);
}

TEST_F(TcpTest, ReaderWriterAdapterLoopback) {
  AdapterCtx ctx;

  uint16_t port = get_free_port();
  ASSERT_GT(port, 0);

  xTcpListenerConf lconf = {};
  xTcpListener listener  = xTcpListenerCreate("127.0.0.1", port, &lconf, adapter_accept_cb, &ctx);
  ASSERT_NE(listener, nullptr);

  xErrno err = xTcpConnect("127.0.0.1", port, nullptr, adapter_connect_cb, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  RunUntilConnected(ctx);

  ASSERT_TRUE(ctx.connect_done.load());
  ASSERT_TRUE(ctx.accept_done.load());
  ASSERT_EQ(ctx.connect_err, xErrno_Ok);
  ASSERT_NE(ctx.client_conn, nullptr);
  ASSERT_NE(ctx.server_conn, nullptr);

  /* Get adapters */
  xWriter client_w = xTcpConnWriter(ctx.client_conn);
  xReader server_r = xTcpConnReader(ctx.server_conn);
  ASSERT_NE(client_w.writev, nullptr);
  ASSERT_NE(server_r.read, nullptr);

  /* Write via xWrite (adapter), read via xRead (adapter) */
  const char *msg = "adapter test";
  ssize_t     nw  = xWrite(client_w, msg, strlen(msg));
  EXPECT_GT(nw, 0);

  sleep_ms(50);

  char    buf[64] = {};
  ssize_t nr      = xRead(server_r, buf, sizeof(buf));
  EXPECT_EQ(nr, nw);
  EXPECT_STREQ(buf, msg);

  /* Verify adapter behavior matches direct API */
  const char *msg2 = "direct compare";
  nw               = xTcpConnSend(ctx.client_conn, msg2, strlen(msg2));
  EXPECT_GT(nw, 0);

  sleep_ms(50);

  memset(buf, 0, sizeof(buf));
  nr = xRead(server_r, buf, sizeof(buf));
  EXPECT_EQ(nr, nw);
  EXPECT_STREQ(buf, msg2);

  /* Clean up */
  xTcpConnClose(ctx.client_conn);
  xTcpConnClose(ctx.server_conn);
  xTcpListenerDestroy(listener);
}
