/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * sse_test.cpp - Unit tests for SSE (Server-Sent Events) support
 */

#include "server_test_helper.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <xpp/test.h>

#include <x/http/client.h>

/* ───────────────────── Helpers ───────────────────── */

using ms = std::chrono::milliseconds;

/* pump_until / pump_until_count removed — use run_until from
 * server_test_helper.h instead (X_RUN_DEFAULT + stop timer). */

/* ───────────────────── Minimal SSE server ───────────────────── */

/**
 * @brief A tiny SSE server that listens on a random port, accepts one
 *        connection, sends a canned SSE payload, then closes.
 *
 * Usage:
 *   MiniSseServer srv(payload);
 *   srv.start();
 *   // connect to srv.url() ...
 *   srv.join();
 */
class MiniSseServer {
public:
  explicit MiniSseServer(std::string payload, int delay_ms = 0)
      : payload_(std::move(payload)), delay_ms_(delay_ms) {}

  ~MiniSseServer() {
    join();
  }

  void start() {
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listen_fd_, 0);

    int opt = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr {};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = 0; /* OS picks a free port */

    ASSERT_EQ(bind(listen_fd_, (struct sockaddr *)&addr, sizeof(addr)), 0);
    ASSERT_EQ(listen(listen_fd_, 1), 0);

    socklen_t len = sizeof(addr);
    getsockname(listen_fd_, reinterpret_cast<struct sockaddr *>(&addr), &len);
    port_ = ntohs(addr.sin_port);

    url_ = "http://127.0.0.1:" + std::to_string(port_) + "/events";

    thread_ = std::thread([this]() { serve(); });
  }

  void join() {
    if (thread_.joinable()) thread_.join();
    if (listen_fd_ >= 0) {
      close(listen_fd_);
      listen_fd_ = -1;
    }
  }

  const std::string &url() const {
    return url_;
  }

private:
  void serve() {
    int client_fd = accept(listen_fd_, nullptr, nullptr);
    if (client_fd < 0) return;

    /* Read the HTTP request (we don't care about contents) */
    char    buf[4096];
    ssize_t n = read(client_fd, buf, sizeof(buf));
    (void)n;

    if (delay_ms_ > 0) std::this_thread::sleep_for(ms(delay_ms_));

    /* Send SSE response */
    std::string response = "HTTP/1.1 200 OK\r\n"
                           "Content-Type: text/event-stream\r\n"
                           "Cache-Control: no-cache\r\n"
                           "Connection: close\r\n"
                           "\r\n" +
                           payload_;

    ssize_t sent = write(client_fd, response.data(), response.size());
    (void)sent;

    /* Close to signal end of stream */
    close(client_fd);
  }

  std::string payload_;
  int         delay_ms_  = 0;
  int         listen_fd_ = -1;
  int         port_      = 0;
  std::string url_;
  std::thread thread_;
};

/* ───────────────────── Fixture ───────────────────── */

class SseClientTest : public xpp::test::Fixture {
protected:
  xEventLoop  loop   = nullptr;
  xHttpClient client = nullptr;

  void set_up() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    client = xHttpClientCreate(nullptr);
    ASSERT_NE(client, nullptr);
  }

  void tear_down() override {
    if (client) xHttpClientDestroy(client);
    xEventLoopLeave();
    if (loop) xEventLoopDestroy(loop);
  }
};

/* ───────────────────── Parameter validation ───────────────────── */

TEST_F(SseClientTest, NullClientReturnsError) {
  auto cb = [](const xSseEvent *, void *) -> int { return 0; };
  EXPECT_NE(xHttpClientGetSse(nullptr, "http://localhost/events", cb, nullptr, nullptr), xErrno_Ok);
}

TEST_F(SseClientTest, NullUrlReturnsError) {
  auto cb = [](const xSseEvent *, void *) -> int { return 0; };
  EXPECT_NE(xHttpClientGetSse(client, nullptr, cb, nullptr, nullptr), xErrno_Ok);
}

TEST_F(SseClientTest, NullOnEventReturnsError) {
  EXPECT_NE(xHttpClientGetSse(client, "http://localhost/events", nullptr, nullptr, nullptr),
            xErrno_Ok);
}

/* ───────────────────── Basic SSE event reception ───────────────────── */

struct SseCtx {
  std::vector<std::string> events;
  std::vector<std::string> data;
  std::vector<std::string> ids;
  std::atomic<int>         event_count{0};
  std::atomic<bool>        done{false};
  int                      done_curl_code{-1};
};

static int on_sse_event(const xSseEvent *ev, void *arg) {
  auto *ctx = static_cast<SseCtx *>(arg);
  ctx->events.emplace_back(ev->event ? ev->event : "");
  ctx->data.emplace_back(ev->data ? ev->data : "");
  ctx->ids.emplace_back(ev->id ? ev->id : "");
  ctx->event_count.fetch_add(1, std::memory_order_release);
  return 0;
}

static void on_sse_done(int curl_code, void *arg) {
  auto *ctx           = static_cast<SseCtx *>(arg);
  ctx->done_curl_code = curl_code;
  ctx->done.store(true, std::memory_order_release);
}

TEST_F(SseClientTest, ReceiveSingleEvent) {
  std::string payload = "data: hello world\n"
                        "\n";

  MiniSseServer srv(payload);
  srv.start();

  SseCtx ctx;
  xErrno err = xHttpClientGetSse(client, srv.url().c_str(), on_sse_event, on_sse_done, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);

  ASSERT_TRUE(ctx.done.load()) << "SSE stream did not finish in time";
  EXPECT_EQ(ctx.event_count.load(), 1);
  EXPECT_EQ(ctx.events[0], "message"); /* default event type */
  EXPECT_EQ(ctx.data[0], "hello world");
}

TEST_F(SseClientTest, ReceiveMultipleEvents) {
  std::string payload = "data: first\n"
                        "\n"
                        "data: second\n"
                        "\n"
                        "data: third\n"
                        "\n";

  MiniSseServer srv(payload);
  srv.start();

  SseCtx ctx;
  xErrno err = xHttpClientGetSse(client, srv.url().c_str(), on_sse_event, on_sse_done, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);

  ASSERT_TRUE(ctx.done.load());
  EXPECT_EQ(ctx.event_count.load(), 3);
  EXPECT_EQ(ctx.data[0], "first");
  EXPECT_EQ(ctx.data[1], "second");
  EXPECT_EQ(ctx.data[2], "third");
}

TEST_F(SseClientTest, CustomEventType) {
  std::string payload = "event: custom_type\n"
                        "data: payload\n"
                        "\n";

  MiniSseServer srv(payload);
  srv.start();

  SseCtx ctx;
  xErrno err = xHttpClientGetSse(client, srv.url().c_str(), on_sse_event, on_sse_done, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);

  ASSERT_TRUE(ctx.done.load());
  EXPECT_EQ(ctx.event_count.load(), 1);
  EXPECT_EQ(ctx.events[0], "custom_type");
  EXPECT_EQ(ctx.data[0], "payload");
}

TEST_F(SseClientTest, MultilineData) {
  std::string payload = "data: line1\n"
                        "data: line2\n"
                        "data: line3\n"
                        "\n";

  MiniSseServer srv(payload);
  srv.start();

  SseCtx ctx;
  xErrno err = xHttpClientGetSse(client, srv.url().c_str(), on_sse_event, on_sse_done, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);

  ASSERT_TRUE(ctx.done.load());
  EXPECT_EQ(ctx.event_count.load(), 1);
  EXPECT_EQ(ctx.data[0], "line1\nline2\nline3");
}

class SseLineEndingsTest : public HttpServerTest {
protected:
  void check_chunks(std::vector<std::string> chunks) {
    auto serve = [](xHttpCtx *ctx, void *arg) {
      auto ready = [](xHttpCtx *, void *) { FAIL() << "small response should fit"; };
      EXPECT_EQ(xHttpCtxSetHeader(ctx, "Content-Type", "text/event-stream"), xErrno_Ok);
      /* Each HTTP/1.1 chunk forces a body boundary even if TCP coalesces the writes. */
      for (const auto &chunk : *static_cast<const std::vector<std::string> *>(arg)) {
        EXPECT_EQ(xHttpCtxTryWrite(ctx, chunk.data(), chunk.size(), ready, nullptr), xErrno_Ok);
      }
      EXPECT_EQ(xHttpCtxEndStream(ctx), xErrno_Ok);
    };
    route("GET /events", serve, &chunks);
    ASSERT_EQ(xHttpServerListen(server, "127.0.0.1", 0), xErrno_Ok);
    std::string url = "http://127.0.0.1:" + std::to_string(xHttpServerPort(server)) + "/events";

    SseCtx          ctx;
    xHttpClientConf conf = {};
    conf.proxy           = "";
    conf.http_version    = xHttpVersion_H1;
    xHttpClient client   = xHttpClientCreate(&conf);
    ASSERT_NE(client, nullptr);
    xErrno err = xHttpClientGetSse(client, url.c_str(), on_sse_event, on_sse_done, &ctx);
    if (err == xErrno_Ok) run_until(loop, ctx.done, 5000);
    xHttpClientDestroy(client);

    ASSERT_EQ(err, xErrno_Ok);
    ASSERT_TRUE(ctx.done.load());
    EXPECT_EQ(ctx.done_curl_code, xHttpClientError_Ok);
    EXPECT_EQ(ctx.data, (std::vector<std::string>{"a\nb", "c"}));
  }
};

TEST_F(SseLineEndingsTest, Lf) {
  check_chunks({"data: a\n", "data: b\n\ndata: c\n\n"});
}

TEST_F(SseLineEndingsTest, Cr) {
  check_chunks({"data: a\r", "data: b\r\rdata: c\r", "\r"});
}

TEST_F(SseLineEndingsTest, CrLf) {
  check_chunks({"data: a\r\ndata: b\r\n\r\ndata: c\r\n\r\n"});
}

TEST_F(SseLineEndingsTest, SplitCrLf) {
  check_chunks({"data: a\r", "\ndata: b\r", "\n", "\r", "\ndata: c\r\n\r\n"});
}

TEST_F(SseLineEndingsTest, Mixed) {
  check_chunks({"data: a\r", "da", "ta: b\n\r", "\ndata: c\r\n\ndata: unfinished\r", "\n"});
}

TEST_F(SseClientTest, EventWithId) {
  std::string payload = "id: 42\n"
                        "data: with-id\n"
                        "\n";

  MiniSseServer srv(payload);
  srv.start();

  SseCtx ctx;
  xErrno err = xHttpClientGetSse(client, srv.url().c_str(), on_sse_event, on_sse_done, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);

  ASSERT_TRUE(ctx.done.load());
  EXPECT_EQ(ctx.event_count.load(), 1);
  EXPECT_EQ(ctx.ids[0], "42");
}

TEST_F(SseClientTest, CommentLinesIgnored) {
  std::string payload = ": this is a comment\n"
                        "data: real data\n"
                        "\n";

  MiniSseServer srv(payload);
  srv.start();

  SseCtx ctx;
  xErrno err = xHttpClientGetSse(client, srv.url().c_str(), on_sse_event, on_sse_done, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);

  ASSERT_TRUE(ctx.done.load());
  EXPECT_EQ(ctx.event_count.load(), 1);
  EXPECT_EQ(ctx.data[0], "real data");
}

/* ───────────────────── User-initiated close ───────────────────── */

static int on_sse_event_close_after_2(const xSseEvent *ev, void *arg) {
  auto *ctx = static_cast<SseCtx *>(arg);
  ctx->events.emplace_back(ev->event ? ev->event : "");
  ctx->data.emplace_back(ev->data ? ev->data : "");
  ctx->ids.emplace_back(ev->id ? ev->id : "");
  int count = ctx->event_count.fetch_add(1, std::memory_order_release) + 1;
  return (count >= 2) ? 1 : 0; /* close after 2nd event */
}

TEST_F(SseClientTest, UserCloseStopsStream) {
  std::string payload = "data: one\n\n"
                        "data: two\n\n"
                        "data: three\n\n"
                        "data: four\n\n";

  MiniSseServer srv(payload);
  srv.start();

  SseCtx ctx;
  xErrno err =
    xHttpClientGetSse(client, srv.url().c_str(), on_sse_event_close_after_2, on_sse_done, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);

  ASSERT_TRUE(ctx.done.load());
  /* Should have received at most 2 events (closed after 2nd) */
  EXPECT_EQ(ctx.event_count.load(), 2);
}

/* ───────────────────── on_done callback ───────────────────── */

TEST_F(SseClientTest, OnDoneCalledOnStreamEnd) {
  std::string payload = "data: hello\n"
                        "\n";

  MiniSseServer srv(payload);
  srv.start();

  SseCtx ctx;
  xErrno err = xHttpClientGetSse(client, srv.url().c_str(), on_sse_event, on_sse_done, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);

  ASSERT_TRUE(ctx.done.load());
  /* Server closes the connection cleanly. */
  EXPECT_EQ(ctx.done_curl_code, 0);
}

TEST_F(SseClientTest, OnDoneNullDoesNotCrash) {
  std::string payload = "data: hello\n"
                        "\n";

  MiniSseServer srv(payload);
  srv.start();

  std::atomic<int> event_count{0};
  auto             cb = [](const xSseEvent *, void *arg) -> int {
    auto *c = static_cast<std::atomic<int> *>(arg);
    c->fetch_add(1, std::memory_order_release);
    return 0;
  };

  xErrno err =
    xHttpClientGetSse(client, srv.url().c_str(), cb, nullptr /* on_done = NULL */, &event_count);
  ASSERT_EQ(err, xErrno_Ok);

  run_until_count(loop, event_count, 1, 5000);

  /* Just verify it doesn't crash — pump a bit more for cleanup */
  run_for(loop, 500);

  EXPECT_GE(event_count.load(), 1);
}

/* ───────────────────── Destroy with in-flight SSE ───────────────────── */

TEST(SseLifecycle, DestroyWithInflightSse) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  xHttpClient c = xHttpClientCreate(nullptr);
  ASSERT_NE(c, nullptr);

  /* Server that delays before sending — simulates a long-lived stream */
  std::string   payload = "data: delayed\n"
                          "\n";
  MiniSseServer srv(payload, /*delay_ms=*/3000);
  srv.start();

  auto cb = [](const xSseEvent *, void *) -> int { return 0; };

  xErrno err = xHttpClientGetSse(c, srv.url().c_str(), cb, nullptr, nullptr);
  ASSERT_EQ(err, xErrno_Ok);

  /* Pump briefly to let the client start the connection */
  run_for(loop, 100);

  /* Destroy while SSE is in flight — must not crash or leak */
  xHttpClientDestroy(c);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

/* ───────────────────── Connection failure ───────────────────── */

TEST_F(SseClientTest, ConnectionFailureCallsDone) {
  SseCtx ctx;

  /* Connect to a port that nobody is listening on */
  xErrno err =
    xHttpClientGetSse(client, "http://127.0.0.1:1/events", on_sse_event, on_sse_done, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 10000);

  ASSERT_TRUE(ctx.done.load()) << "on_done was not called on connection failure";
  EXPECT_NE(ctx.done_curl_code, 0);
  EXPECT_EQ(ctx.event_count.load(), 0); /* no events received */
}
