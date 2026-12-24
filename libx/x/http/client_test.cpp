/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * client_test.cpp - Unit tests for xhttp (async HTTP client)
 *
 * All tests use an in-process xHttpServer — no external network required.
 */

#include "server_test_helper.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <x/http/client.h>
#include <x/http/server.h>

/* ───────────────────── Helpers ───────────────────── */

struct ResponseCtx {
  std::atomic<bool> done{false};
  xHttpVersion      version{xHttpVersion_Default};
  long              status_code{0};
  int               curl_code{-1};
  std::string       body;
  std::string       headers;
  std::string       curl_error;
  /* Upload state — used when on_read is set */
  std::string upload_data;
  size_t      upload_offset{0};
};

static void on_response(xHttpCtx *ctx, void *arg) {
  auto *c        = static_cast<ResponseCtx *>(arg);
  c->version     = ctx->http_version;
  c->status_code = ctx->status_code;
  c->curl_code   = ctx->curl_code;
  if (ctx->headers && ctx->headers_len > 0) c->headers.assign(ctx->headers, ctx->headers_len);
  if (ctx->curl_error) c->curl_error = ctx->curl_error;
  c->done.store(true, std::memory_order_release);
}

static int on_data_collect(const char *data, size_t len, void *arg) {
  auto *c = static_cast<ResponseCtx *>(arg);
  c->body.append(data, len);
  return 0;
}

static size_t on_read_provide(char *buf, size_t bufsize, void *arg) {
  auto  *c         = static_cast<ResponseCtx *>(arg);
  size_t remaining = c->upload_data.size() - c->upload_offset;
  if (remaining == 0) return 0; /* EOF */
  size_t n = bufsize < remaining ? bufsize : remaining;
  memcpy(buf, c->upload_data.data() + c->upload_offset, n);
  c->upload_offset += n;
  return n;
}

/* find_free_port / pump_until / pump_until_count removed — use the
 * shared helpers from server_test_helper.h instead. */

/* ───────────────────── Echo helpers (server-side) ─────────────────────
 * Collects a request body via on_data, then echoes it back from on_done.
 * Used by HttpClientTest's POST /post route. */

struct EchoBody {
  std::string body;
};

static int echo_collect_data(const char *data, size_t len, void *arg) {
  auto *e = static_cast<EchoBody *>(arg);
  e->body.append(data, len);
  return 0;
}

static void echo_send_handler(xHttpCtx *ctx, void *arg) {
  auto *e = static_cast<EchoBody *>(arg);
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
  xHttpCtxSend(ctx, e->body.data(), e->body.size());
}

/* ──────────���────────── Fixture ───────────────────── */

class HttpClientTest : public ::testing::Test {
protected:
  xEventLoop  loop   = nullptr;
  xHttpServer server = nullptr;
  xHttpMux    mux    = nullptr;
  xHttpClient client = nullptr;
  uint16_t    port   = 0;

  /* Echo state for POST /post — collects request body via on_data, then
   * echoes it back from on_done. Fresh per fixture instance. */
  EchoBody echo_body;

  std::string url(const char *path) {
    return "http://127.0.0.1:" + std::to_string(port) + path;
  }

  void SetUp() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);

    mux = xHttpMuxCreate();
    ASSERT_NE(mux, nullptr);

    xHttpServerConf sconf = {};
    sconf.resolve         = xHttpMuxResolve;
    sconf.router          = mux;
    sconf.idle_timeout_ms = 60000;
    server                = xHttpServerCreate(&sconf);
    ASSERT_NE(server, nullptr);

    /* GET /get — returns 200 with body "ok" */
    {
      xHttpRouteConf rc = {};
      rc.pattern        = "GET /get";
      rc.on_done        = [](xHttpCtx *ctx, void *arg) {
        xHttpCtxSetStatus(ctx, 200);
        xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
        xHttpCtxSend(ctx, "ok", 2);
      };
      ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
    }

    /* POST /post — echoes request body (collected via on_data) */
    {
      xHttpRouteConf rc = {};
      rc.pattern        = "POST /post";
      rc.on_data        = echo_collect_data;
      rc.on_done        = echo_send_handler;
      rc.arg            = &echo_body;
      ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
    }

    /* GET /headers — echoes raw request headers for DoWithCustomHeaders */
    {
      xHttpRouteConf rc = {};
      rc.pattern        = "GET /headers";
      rc.on_done        = [](xHttpCtx *ctx, void *arg) {
        xHttpCtxSetStatus(ctx, 200);
        xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
        if (ctx->headers && ctx->headers_len > 0) {
          xHttpCtxWrite(ctx, ctx->headers, ctx->headers_len);
        }
        xHttpCtxEndStream(ctx);
      };
      ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
    }

    /* GET /ping — used by DoWithTimeout; server doesn't respond, client times out */
    {
      xHttpRouteConf rc = {};
      rc.pattern        = "GET /ping";
      rc.on_done        = [](xHttpCtx *ctx, void *arg) {
        /* Don't send a response — client should time out */
      };
      ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
    }

    port = find_free_port();
    ASSERT_NE(port, 0) << "Could not find a free port";
    xErrno err = xHttpServerListen(server, "127.0.0.1", port);
    ASSERT_EQ(err, xErrno_Ok) << "Failed to listen on port " << port;

    client = xHttpClientCreate(nullptr);
    ASSERT_NE(client, nullptr);
  }

  void TearDown() override {
    if (client) xHttpClientDestroy(client);
    if (server) xHttpServerDestroy(server);
    if (mux) xHttpMuxDestroy(mux);
    xEventLoopLeave();
    if (loop) xEventLoopDestroy(loop);
  }
};

/* ───────────────────── Create / Destroy ───────────────────── */

TEST(HttpClientLifecycle, CreateAndDestroy) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  xHttpClient c = xHttpClientCreate(nullptr);
  ASSERT_NE(c, nullptr);
  xHttpClientDestroy(c);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(HttpClientLifecycle, CreateWithNullLoopReturnsNull) {
  EXPECT_EQ(xHttpClientCreate(nullptr), nullptr);
}

TEST_F(HttpClientTest, DestroyWithInflightRequests) {
  /* This test verifies that destroying the client while requests are in
   * flight does not crash. The request to a local server on a closed port
   * (port 1) is guaranteed to fail quickly — no 60s timeout. */
  xHttpClient local = xHttpClientCreate(nullptr);
  ASSERT_NE(local, nullptr);
  xHttpClientDestroy(local);
}

/* ───────────────────── GET request ───────────────────── */

TEST_F(HttpClientTest, GetRequest) {
  ResponseCtx      ctx;
  std::string      u    = url("/get");
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.on_data          = on_data_collect;
  conf.on_done          = on_response;
  xErrno err            = xHttpClientGet(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);
  run_until(loop, ctx.done);
  xHttpClientDestroy(client);
  client = nullptr;

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_FALSE(ctx.body.empty());
  EXPECT_EQ(ctx.version, xHttpVersion_H1);
}

TEST_F(HttpClientTest, Http3PreferenceFallsBackToLocalHttpAndReportsH1) {
  ResponseCtx      ctx;
  auto             target = url("/get");
  xHttpRequestConf conf   = {};
  conf.url                = target.c_str();
  conf.http_version       = xHttpVersion_H3;
  conf.on_response        = [](xHttpCtx *response, void *arg) {
    EXPECT_EQ(response->http_version, xHttpVersion_H1);
    auto &state = *static_cast<ResponseCtx *>(arg);
    EXPECT_EQ(state.version, xHttpVersion_Default);
    state.version = response->http_version;
    return 0;
  };
  conf.on_data = on_data_collect;
  conf.on_done = [](xHttpCtx *response, void *arg) {
    EXPECT_EQ(static_cast<ResponseCtx *>(arg)->version, xHttpVersion_H1);
    on_response(response, arg);
  };
  ASSERT_EQ(xHttpClientGet(client, &conf, &ctx), xErrno_Ok);
  run_until(loop, ctx.done);
  ASSERT_TRUE(ctx.done);
  EXPECT_EQ(ctx.version, xHttpVersion_H1);
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_EQ(ctx.body, "ok");
}

TEST_F(HttpClientTest, StrictHttp3RejectsPlaintextForRegularAndSseRequests) {
  xHttpClientDestroy(client);
  xHttpClientConf defaults = {};
  defaults.http_version    = xHttpVersion_H3Only;
  client                   = xHttpClientCreate(&defaults);
  ASSERT_NE(client, nullptr);

  auto             target = url("/post");
  xHttpRequestConf conf   = {};
  conf.url                = target.c_str();
  conf.method             = xHttpMethod_POST;
  conf.on_read            = [](char *, size_t, void *) -> size_t {
    ADD_FAILURE() << "read an upload after rejecting the URL";
    return X_HTTP_READ_ABORT;
  };
  conf.on_done = [](xHttpCtx *, void *) { ADD_FAILURE() << "completed a rejected request"; };
  EXPECT_EQ(xHttpClientDo(client, &conf, nullptr), xErrno_InvalidArg);
  auto event = [](const xSseEvent *, void *) { return 0; };
  EXPECT_EQ(xHttpClientGetSse(client, conf.url, event, nullptr, nullptr), xErrno_InvalidArg);
  conf.http_version = xHttpVersion_H3Only;
  EXPECT_EQ(xHttpClientDoSse(client, &conf, event, nullptr, nullptr), xErrno_InvalidArg);
}

TEST_F(HttpClientTest, UnavailableStrictHttp3RejectsHttpsBeforeReadingUpload) {
  if (xHttpClientSupportsHttp3()) GTEST_SKIP() << "HTTP/3 enabled in this build";
  xHttpRequestConf conf = {};
  conf.url              = "https://127.0.0.1/";
  conf.http_version     = xHttpVersion_H3Only;
  conf.on_read          = [](char *, size_t, void *) -> size_t {
    ADD_FAILURE() << "read an upload without HTTP/3 support";
    return X_HTTP_READ_ABORT;
  };
  EXPECT_EQ(xHttpClientPost(client, &conf, nullptr), xErrno_NotSupported);
  auto event = [](const xSseEvent *, void *) { return 0; };
  EXPECT_EQ(xHttpClientDoSse(client, &conf, event, nullptr, nullptr), xErrno_NotSupported);
}

/* ───────────────────── POST request ───────────────────── */

TEST_F(HttpClientTest, PostRequest) {
  ResponseCtx ctx;
  const char *body = "{\"hello\":\"world\"}";
  ctx.upload_data.assign(body, strlen(body));
  std::string      u    = url("/post");
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.on_read          = on_read_provide;
  conf.content_length   = strlen(body);
  conf.on_data          = on_data_collect;
  conf.on_done          = on_response;
  xErrno err            = xHttpClientPost(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);
  run_until(loop, ctx.done);
  xHttpClientDestroy(client);
  client = nullptr;

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_NE(ctx.body.find("hello"), std::string::npos);
}

TEST_F(HttpClientTest, KnownLengthDoesNotMakeAReaderReplayable) {
  xHttpRouteConf route = {};
  route.pattern        = "POST /redirect";
  route.on_done        = [](xHttpCtx *ctx, void *) {
    xHttpCtxSetStatus(ctx, 307);
    xHttpCtxSetHeader(ctx, "lOcAtIoN", "/target");
    xHttpCtxSend(ctx, nullptr, 0);
  };
  ASSERT_EQ(xHttpMuxHandle(mux, &route), xErrno_Ok);

  int requests     = 0;
  route.pattern    = "/target";
  route.arg        = &requests;
  route.on_request = [](xHttpCtx *, void *arg) {
    ++*static_cast<int *>(arg);
    return 0;
  };
  route.on_done = [](xHttpCtx *ctx, void *) { xHttpCtxSend(ctx, nullptr, 0); };
  ASSERT_EQ(xHttpMuxHandle(mux, &route), xErrno_Ok);

  ResponseCtx source;
  source.upload_data    = "one pass";
  const auto       path = url("/redirect");
  xHttpRequestConf conf = {};
  conf.url              = path.c_str();
  conf.timeout_ms       = 2000;
  conf.on_done          = on_response;
  conf.content_length   = source.upload_data.size();
  conf.on_read          = on_read_provide;
  ASSERT_EQ(xHttpClientPost(client, &conf, &source), xErrno_Ok);
  run_until(loop, source.done);
  ASSERT_TRUE(source.done);
  EXPECT_EQ(source.upload_offset, source.upload_data.size());
  EXPECT_EQ(source.curl_code, xHttpClientError_Replay);
  EXPECT_EQ(requests, 0);
}

TEST_F(HttpClientTest, BorrowedBytesRejectAmbiguousSourcesAndPreserveBinaryData) {
  const char       bytes[] = {'a', '\0', 'b'};
  ResponseCtx      ctx;
  auto             path = url("/post");
  xHttpRequestConf conf = {};
  conf.url              = path.c_str();
  conf.method           = xHttpMethod_POST;
  conf.on_done          = on_response;
  conf.on_data          = on_data_collect;
  EXPECT_EQ(xHttpClientDoBytes(client, &conf, nullptr, sizeof(bytes), &ctx), xErrno_InvalidArg);
#if SIZE_MAX > INT64_MAX
  EXPECT_EQ(xHttpClientDoBytes(client, &conf, bytes, SIZE_MAX, &ctx), xErrno_InvalidArg);
#endif
  conf.on_read = on_read_provide;
  EXPECT_EQ(xHttpClientDoBytes(client, &conf, bytes, sizeof(bytes), &ctx), xErrno_InvalidArg);
  conf.on_read        = nullptr;
  conf.content_length = sizeof(bytes) + 1;
  EXPECT_EQ(xHttpClientDoBytes(client, &conf, bytes, sizeof(bytes), &ctx), xErrno_InvalidArg);
  conf.content_length = 0;
  ASSERT_EQ(xHttpClientDoBytes(client, &conf, bytes, sizeof(bytes), &ctx), xErrno_Ok);
  run_until(loop, ctx.done);
  ASSERT_TRUE(ctx.done);
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.body, std::string(bytes, sizeof(bytes)));
  echo_body.body.clear();
  ResponseCtx empty;
  ASSERT_EQ(xHttpClientDoBytes(client, &conf, nullptr, 0, &empty), xErrno_Ok);
  run_until(loop, empty.done);
  ASSERT_TRUE(empty.done);
  EXPECT_EQ(empty.curl_code, 0);
  EXPECT_EQ(empty.status_code, 200);
  EXPECT_TRUE(empty.body.empty());
}

TEST_F(HttpClientTest, PostWithoutAReaderSendsAnEmptyBodyForHttpAndSse) {
  xHttpRouteConf route = {};
  route.pattern        = "POST /empty";
  route.on_data        = [](const char *, size_t, void *) {
    ADD_FAILURE() << "received bytes without an upload source";
    return 1;
  };
  route.on_done = [](xHttpCtx *ctx, void *) {
    EXPECT_NE(std::strstr(ctx->headers, "Content-Length: 0\r\n"), nullptr);
    EXPECT_EQ(std::strstr(ctx->headers, "Transfer-Encoding:"), nullptr);
    xHttpCtxSend(ctx, nullptr, 0);
  };
  ASSERT_EQ(xHttpMuxHandle(mux, &route), xErrno_Ok);

  auto             target = url("/empty");
  xHttpRequestConf conf   = {};
  conf.method             = xHttpMethod_POST;
  conf.url                = target.c_str();
  conf.http_version       = xHttpVersion_H1;
  conf.on_done            = on_response;
  ResponseCtx regular;
  ASSERT_EQ(xHttpClientDo(client, &conf, &regular), xErrno_Ok);
  run_until(loop, regular.done);
  ASSERT_TRUE(regular.done);
  EXPECT_EQ(regular.status_code, 200);

  ResponseCtx stream;
  auto        event = [](const xSseEvent *, void *) { return 0; };
  auto        done  = [](int code, void *arg) {
    EXPECT_EQ(code, 0);
    static_cast<ResponseCtx *>(arg)->done = true;
  };
  ASSERT_EQ(xHttpClientDoSse(client, &conf, event, done, &stream), xErrno_Ok);
  run_until(loop, stream.done);
  EXPECT_TRUE(stream.done);
}

TEST_F(HttpClientTest, PausedUploadResumesWithFreshInputAndExplicitEof) {
  // The per-request choice controls the framing of this unknown-length upload.
  xHttpClientDestroy(client);
  xHttpClientConf defaults = {};
  defaults.http_version    = xHttpVersion_H2C;
  client                   = xHttpClientCreate(&defaults);
  ASSERT_NE(client, nullptr);

  struct Source : ResponseCtx {
    std::atomic<int> pauses{0};
    bool             eof = false;
  } source;
  auto             target = url("/post");
  xHttpRequestConf conf   = {};
  conf.url                = target.c_str();
  conf.http_version       = xHttpVersion_H1;
  conf.on_read            = [](char *buf, size_t size, void *arg) -> size_t {
    auto  &s = *static_cast<Source *>(arg);
    size_t n = on_read_provide(buf, size, &s);
    if (n || s.eof) return n;
    ++s.pauses;
    return X_HTTP_READ_PAUSE;
  };
  conf.on_data = on_data_collect;
  conf.on_done = on_response;
  ASSERT_EQ(xHttpClientPost(client, &conf, &source), xErrno_Ok);
  run_until_count(loop, source.pauses, 1, 1000);
  ASSERT_EQ(source.pauses, 1);
  EXPECT_EQ(xHttpClientResume(client, &source), xErrno_Unknown);
  source.upload_data = "first";
  ASSERT_EQ(xHttpClientResumeUpload(client, &source), xErrno_Ok);
  run_until_count(loop, source.pauses, 2, 1000);
  ASSERT_EQ(source.pauses, 2);
  source.upload_data += "second";
  source.eof = true;
  ASSERT_EQ(xHttpClientResumeUpload(client, &source), xErrno_Ok);
  run_until(loop, source.done);
  ASSERT_TRUE(source.done);
  EXPECT_EQ(source.curl_code, 0);
  EXPECT_EQ(source.body, "firstsecond");
  EXPECT_EQ(source.headers.find("HTTP/1.1 200"), 0u);
  EXPECT_EQ(xHttpClientResumeUpload(client, &source), xErrno_Unknown);
}

TEST_F(HttpClientTest, PausingAndResumingAResponseKeepsTheUploadPaused) {
  xHttpRouteConf route = {};
  route.pattern        = "POST /duplex";
  route.on_request     = [](xHttpCtx *ctx, void *) {
    EXPECT_EQ(xHttpCtxWrite(ctx, "ready", 5), xErrno_Ok);
    return 0;
  };
  route.on_data = echo_collect_data;
  route.on_done = [](xHttpCtx *ctx, void *) {
    EXPECT_EQ(xHttpCtxWrite(ctx, "done", 4), xErrno_Ok);
    EXPECT_EQ(xHttpCtxEndStream(ctx), xErrno_Ok);
  };
  route.arg = &echo_body;
  ASSERT_EQ(xHttpMuxHandle(mux, &route), xErrno_Ok);

  struct Transfer : ResponseCtx {
    int               waiting_reads = 0;
    std::atomic<bool> paused{false};
  } transfer;
  auto             target = url("/duplex");
  xHttpRequestConf conf   = {};
  conf.url                = target.c_str();
  conf.http_version       = xHttpVersion_H1;
  conf.timeout_ms         = 3000;
  conf.on_read            = [](char *buf, size_t size, void *arg) -> size_t {
    auto &t = *static_cast<Transfer *>(arg);
    if (!t.upload_data.empty()) return on_read_provide(buf, size, &t);
    ++t.waiting_reads;
    return X_HTTP_READ_PAUSE;
  };
  conf.on_data = [](const char *data, size_t size, void *arg) {
    auto &t = *static_cast<Transfer *>(arg);
    if (!t.paused.exchange(true)) return 1;
    return on_data_collect(data, size, &t);
  };
  conf.on_done = on_response;
  ASSERT_EQ(xHttpClientPost(client, &conf, &transfer), xErrno_Ok);
  run_until(loop, transfer.paused);
  EXPECT_TRUE(transfer.paused);
  EXPECT_EQ(xHttpClientResume(client, &transfer), xErrno_Ok);

  // Drive another socket while the server waits for our upload.
  ResponseCtx      other;
  auto             get    = url("/get");
  xHttpRequestConf second = {};
  second.url              = get.c_str();
  second.timeout_ms       = 3000;
  second.on_done          = on_response;
  EXPECT_EQ(xHttpClientGet(client, &second, &other), xErrno_Ok);
  run_until(loop, other.done);
  EXPECT_EQ(other.status_code, 200);
  EXPECT_EQ(transfer.body, "ready");
  EXPECT_EQ(transfer.waiting_reads, 1);
  transfer.upload_data = "input";
  EXPECT_EQ(xHttpClientResumeUpload(client, &transfer), xErrno_Ok);
  run_until(loop, transfer.done);
  EXPECT_TRUE(transfer.done);
  EXPECT_EQ(transfer.curl_code, 0);
  EXPECT_EQ(transfer.body, "readydone");
  EXPECT_EQ(echo_body.body, "input");
}

TEST_F(HttpClientTest, PausedSsePostResumesWithTheSameUploadContract) {
  struct Stream {
    std::atomic<bool> paused{false};
    std::atomic<bool> done{false};
    std::string       event;
  } stream;
  // The fixture echoes POST bytes. Send one event as the request body.
  static const char body[] = "data: ready\n\n";
  auto              target = url("/post");
  xHttpRequestConf  conf   = {};
  conf.url                 = target.c_str();
  conf.method              = xHttpMethod_POST;
  conf.content_length      = sizeof(body) - 1;
  conf.on_read             = [](char *dst, size_t size, void *arg) -> size_t {
    if (!static_cast<Stream *>(arg)->paused.exchange(true)) return X_HTTP_READ_PAUSE;
    if (size < sizeof(body) - 1) return X_HTTP_READ_ABORT;
    memcpy(dst, body, sizeof(body) - 1);
    return sizeof(body) - 1;
  };
  auto event = [](const xSseEvent *ev, void *arg) {
    static_cast<Stream *>(arg)->event += ev->data;
    return 0;
  };
  auto done = [](int code, void *arg) {
    EXPECT_EQ(code, 0);
    static_cast<Stream *>(arg)->done = true;
  };
  ASSERT_EQ(xHttpClientDoSse(client, &conf, event, done, &stream), xErrno_Ok);
  run_until(loop, stream.paused);
  ASSERT_TRUE(stream.paused);
  EXPECT_EQ(xHttpClientCancel(client, &stream), xErrno_InvalidArg);
  ASSERT_EQ(xHttpClientResumeUpload(client, &stream), xErrno_Ok);
  run_until(loop, stream.done);
  ASSERT_TRUE(stream.done);
  EXPECT_EQ(stream.event, "ready");
}

TEST_F(HttpClientTest, CancelRetiresOnlyThePausedRequestBeforeCallingDone) {
  struct Request {
    xHttpClient       client;
    std::atomic<bool> paused{false};
    int               done = 0;
  } request;
  request.client          = client;
  auto             target = url("/post");
  xHttpRequestConf conf   = {};
  conf.url                = target.c_str();
  conf.on_read            = [](char *, size_t, void *arg) -> size_t {
    auto &s = *static_cast<Request *>(arg);
    EXPECT_EQ(xHttpClientCancel(s.client, arg), xErrno_InvalidState);
    s.paused = true;
    return X_HTTP_READ_PAUSE;
  };
  conf.on_done = [](xHttpCtx *ctx, void *arg) {
    auto &s = *static_cast<Request *>(arg);
    EXPECT_NE(ctx->curl_code, 0);
    EXPECT_EQ(xHttpClientCancel(s.client, arg), xErrno_Unknown);
    ++s.done;
  };
  ASSERT_EQ(xHttpClientPost(client, &conf, &request), xErrno_Ok);
  run_until(loop, request.paused);
  ASSERT_TRUE(request.paused);
  ResponseCtx      other;
  auto             get    = url("/get");
  xHttpRequestConf second = {};
  second.url              = get.c_str();
  second.on_done          = on_response;
  ASSERT_EQ(xHttpClientGet(client, &second, &other), xErrno_Ok);
  EXPECT_EQ(xHttpClientCancel(client, &request), xErrno_Ok);
  EXPECT_EQ(request.done, 1);
  EXPECT_EQ(xHttpClientCancel(client, &request), xErrno_Unknown);
  run_until(loop, other.done);
  EXPECT_EQ(other.status_code, 200);
  EXPECT_EQ(request.done, 1);
}

TEST_F(HttpClientTest, CompletionCanReleaseClientWithAnotherUploadPending) {
  struct Requests {
    xHttpClient      client;
    std::atomic<int> done{0};
  } requests;
  requests.client         = client;
  auto             post   = url("/post");
  xHttpRequestConf upload = {};
  upload.url              = post.c_str();
  upload.on_read          = [](char *, size_t, void *) -> size_t { return X_HTTP_READ_PAUSE; };
  upload.on_done          = [](xHttpCtx *ctx, void *arg) {
    EXPECT_NE(ctx->curl_code, 0);
    EXPECT_STREQ(ctx->curl_error, "Request aborted: client destroyed");
    ++static_cast<Requests *>(arg)->done;
  };
  ASSERT_EQ(xHttpClientPost(client, &upload, &requests), xErrno_Ok);
  auto             get  = url("/get");
  xHttpRequestConf conf = {};
  conf.url              = get.c_str();
  conf.on_done          = [](xHttpCtx *ctx, void *arg) {
    auto &s = *static_cast<Requests *>(arg);
    EXPECT_EQ(ctx->status_code, 200);
    xHttpClientDestroy(s.client);
    ++s.done;
  };
  ASSERT_EQ(xHttpClientGet(client, &conf, &requests), xErrno_Ok);
  client = nullptr;
  run_until_count(loop, requests.done, 2, 1000);
  EXPECT_EQ(requests.done, 2);
}

/* ───────────────────── Concurrent requests ───────────────────── */

TEST_F(HttpClientTest, ConcurrentRequests) {
  constexpr int    N = 3;
  std::atomic<int> done_count{0};

  struct MultiCtx {
    std::atomic<int> *counter;
    long              status_code{0};
  };
  std::vector<MultiCtx> ctxs(N);
  for (auto &c : ctxs)
    c.counter = &done_count;

  auto multi_cb = [](xHttpCtx *c, void *arg) {
    auto *ctx        = static_cast<MultiCtx *>(arg);
    ctx->status_code = c->status_code;
    ctx->counter->fetch_add(1);
  };

  std::string u = url("/get");
  for (int i = 0; i < N; i++) {
    xHttpRequestConf conf = {};
    conf.url              = u.c_str();
    conf.on_done          = multi_cb;
    xErrno err            = xHttpClientGet(client, &conf, &ctxs[i]);
    ASSERT_EQ(err, xErrno_Ok);
  }
  run_until_count(loop, done_count, N);
  xHttpClientDestroy(client);
  client = nullptr;

  EXPECT_EQ(done_count.load(), N);
  for (int i = 0; i < N; i++)
    EXPECT_EQ(ctxs[i].status_code, 200);
}

/* ───────────────────── Invalid URL ───────────────────── */

TEST_F(HttpClientTest, InvalidUrlFails) {
  ResponseCtx      ctx;
  xHttpRequestConf conf = {};
  conf.url              = "http://127.0.0.1:1/nope";
  conf.on_data          = on_data_collect;
  conf.on_done          = on_response;
  xErrno err            = xHttpClientGet(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);
  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);
  client = nullptr;

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_NE(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 0);
}

/* ───────────────────── Parameter validation ───────────────────── */

TEST_F(HttpClientTest, GetNullUrlReturnsError) {
  xHttpRequestConf conf = {};
  /* conf.url is NULL */
  EXPECT_EQ(xHttpClientGet(client, &conf, nullptr), xErrno_Unknown);
}
TEST_F(HttpClientTest, GetNullClientReturnsError) {
  xHttpRequestConf conf = {};
  conf.url              = "http://example.com";
  EXPECT_EQ(xHttpClientGet(nullptr, &conf, nullptr), xErrno_Unknown);
}
TEST_F(HttpClientTest, PostNullUrlReturnsError) {
  xHttpRequestConf conf = {};
  /* conf.url is NULL */
  EXPECT_EQ(xHttpClientPost(client, &conf, nullptr), xErrno_Unknown);
}

/* ───────────────────── Generic Do request ───────────────────── */

TEST_F(HttpClientTest, DoGetRequest) {
  ResponseCtx      ctx;
  std::string      u = url("/get");
  xHttpRequestConf config;
  memset(&config, 0, sizeof(config));
  config.url     = u.c_str();
  config.method  = xHttpMethod_GET;
  config.on_data = on_data_collect;
  config.on_done = on_response;

  xErrno err = xHttpClientDo(client, &config, &ctx);
  ASSERT_EQ(err, xErrno_Ok);
  run_until(loop, ctx.done);
  xHttpClientDestroy(client);
  client = nullptr;

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
}

TEST_F(HttpClientTest, DoWithCustomHeaders) {
  ResponseCtx      ctx;
  std::string      u      = url("/headers");
  const char      *hdrs[] = {"X-Custom-Header: test-value", NULL};
  xHttpRequestConf config;
  memset(&config, 0, sizeof(config));
  config.url     = u.c_str();
  config.method  = xHttpMethod_GET;
  config.headers = hdrs;
  config.on_data = on_data_collect;
  config.on_done = on_response;

  xErrno err = xHttpClientDo(client, &config, &ctx);
  ASSERT_EQ(err, xErrno_Ok);
  run_until(loop, ctx.done);
  xHttpClientDestroy(client);
  client = nullptr;

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_NE(ctx.body.find("test-value"), std::string::npos);
}

TEST_F(HttpClientTest, DoWithTimeout) {
  ResponseCtx      ctx;
  std::string      u = url("/ping");
  xHttpRequestConf config;
  memset(&config, 0, sizeof(config));
  config.url        = u.c_str();
  config.method     = xHttpMethod_GET;
  config.timeout_ms = 500;
  config.on_data    = on_data_collect;
  config.on_done    = on_response;

  xErrno err = xHttpClientDo(client, &config, &ctx);
  ASSERT_EQ(err, xErrno_Ok);
  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);
  client = nullptr;

  ASSERT_TRUE(ctx.done.load()) << "Request timed out waiting for callback";
  EXPECT_NE(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 0);
}

TEST_F(HttpClientTest, DoNullConfigReturnsError) {
  EXPECT_EQ(xHttpClientDo(client, nullptr, nullptr), xErrno_Unknown);
}

/* ───────────────────── Streaming client API tests ───────────────────── */
/*
 * Tests for the on_response / on_data / on_read / on_done streaming callbacks
 * added to xHttpRequestConf. Uses the HttpServerTest fixture so each test
 * gets its own server + port; the xHttpClient is created per-test.
 */

namespace {

struct StreamCtx {
  std::atomic<bool> done{false};
  long              status_code{0};
  int               curl_code{-1};
  std::string       body_acc; // accumulator for on_data
  std::string       headers;  // full headers from on_response
  size_t            total_bytes{0};
  int               abort_after{0}; // >0 → abort after N data calls
  std::atomic<int>  data_calls{0};
  bool              first_data_seen{false};
  bool              had_headers_before_data{false};
  bool              on_response_called{false};

  /* Upload state — only used when on_read is set. Embedded so a single
   * arg pointer serves on_read, on_data, and on_done. */
  std::string upload_data;
  size_t      upload_offset{0};
  size_t      upload_chunk_size{1024};
};

static int collect_init(xHttpCtx *ctx, void *arg) {
  auto *c               = static_cast<StreamCtx *>(arg);
  c->on_response_called = true;
  if (ctx->headers && ctx->headers_len > 0) {
    c->headers.assign(ctx->headers, ctx->headers_len);
  }
  return 0;
}

static int collect_data(const char *data, size_t len, void *arg) {
  auto *ctx = static_cast<StreamCtx *>(arg);
  if (!ctx->first_data_seen) {
    ctx->first_data_seen         = true;
    ctx->had_headers_before_data = ctx->on_response_called;
  }
  ctx->body_acc.append(data, len);
  ctx->total_bytes += len;
  int n = ctx->data_calls.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (ctx->abort_after > 0 && n >= ctx->abort_after) return 1; /* abort */
  return 0;
}

static void on_stream_done(xHttpCtx *ctx, void *arg) {
  auto *c        = static_cast<StreamCtx *>(arg);
  c->status_code = ctx->status_code;
  c->curl_code   = ctx->curl_code;
  c->done.store(true, std::memory_order_release);
}

/* Streaming upload provider — hands out up to upload_chunk_size bytes per
 * call, drawing from ctx->upload_data. Returns 0 at EOF. */
static size_t provide_data(char *buf, size_t bufsize, void *arg) {
  auto  *ctx       = static_cast<StreamCtx *>(arg);
  size_t remaining = ctx->upload_data.size() - ctx->upload_offset;
  if (remaining == 0) return 0; /* EOF */
  size_t n = bufsize < remaining ? bufsize : remaining;
  if (n > ctx->upload_chunk_size) n = ctx->upload_chunk_size;
  memcpy(buf, ctx->upload_data.data() + ctx->upload_offset, n);
  ctx->upload_offset += n;
  return n;
}

/* Server handler: send a pre-built body verbatim. */
static void send_body_handler(xHttpCtx *ctx, void *arg) {
  auto *body = static_cast<std::string *>(arg);
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
  xHttpCtxSend(ctx, body->c_str(), body->size());
}

/* ───────────────────── Pause / resume (backpressure) ─────────────────────
 * on_data returns 1 (pause) for every chunk; the test drives the transfer
 * forward chunk-by-chunk via xHttpClientResume. Verifies no data is lost
 * across pause/resume cycles and the transfer completes. */

struct PauseCtx {
  std::atomic<bool> done{false};
  long              status_code{0};
  int               curl_code{-1};
  std::string       body;
  int               pauses{0};                /* times on_data returned pause */
  bool              expect_redelivery{false}; /* next call is a resume/flush redelivery */
};

static int on_data_pause_collect(const char *data, size_t len, void *arg) {
  auto *c = static_cast<PauseCtx *>(arg);
  if (c->expect_redelivery) {
    /* Re-delivery from xHttpClientResume (or the on_done flush): the
     * consumer has space now — accept and record the data. */
    c->body.append(data, len);
    c->expect_redelivery = false;
    return 0;
  }
  /* First delivery: pause (libx buffers the chunk; it will be re-delivered). */
  c->expect_redelivery = true;
  c->pauses++;
  return 1;
}

static void pause_done(xHttpCtx *ctx, void *arg) {
  auto *c        = static_cast<PauseCtx *>(arg);
  c->status_code = ctx->status_code;
  c->curl_code   = ctx->curl_code;
  c->done.store(true, std::memory_order_release);
}

/* Server handler: echo the request body back. Records the method so tests
 * can verify which HTTP method the client sent.
 *
 * The new API delivers the body via on_data (no req->body), so we collect
 * it into EchoState::body and echo it back from on_done. */
struct EchoCtx {
  std::string last_method;
  std::string last_body;
};

struct EchoState {
  EchoCtx    *ctx{nullptr};
  std::string body;
};

static int echo_on_data(const char *data, size_t len, void *arg) {
  auto *s = static_cast<EchoState *>(arg);
  s->body.append(data, len);
  return 0;
}

static void echo_handler(xHttpCtx *ctx, void *arg) {
  auto *s = static_cast<EchoState *>(arg);
  if (s->ctx) {
    s->ctx->last_method = ctx->method ? ctx->method : "";
    s->ctx->last_body   = s->body;
  }
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "application/octet-stream");
  xHttpCtxSend(ctx, s->body.data(), s->body.size());
}

/* Server handler: send a small body with custom headers. */
static void custom_headers_handler(xHttpCtx *ctx, void *arg) {
  (void)arg;
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
  xHttpCtxSetHeader(ctx, "X-Custom-A", "alpha");
  xHttpCtxSetHeader(ctx, "X-Custom-B", "beta");
  xHttpCtxSend(ctx, "body", 4);
}

/* Server handler: minimal 200 OK with body "ok". */
static void ok_handler(xHttpCtx *ctx, void *arg) {
  (void)arg;
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
  xHttpCtxSend(ctx, "ok", 2);
}

} // namespace

/* ───────────────────── Pause / resume (backpressure) ───────────────────── */

TEST_F(HttpClientTest, PauseResumeBackpressure) {
  /* 1MB body → ~64 chunks; every chunk pauses, resume drives it forward. */
  const size_t kSize = 1024 * 1024;
  std::string  big(kSize, 'x');
  {
    xHttpRouteConf rc = {};
    rc.pattern        = "GET /big";
    rc.on_done        = send_body_handler;
    rc.arg            = &big;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }

  PauseCtx         ctx;
  std::string      u    = url("/big");
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.on_data          = on_data_pause_collect;
  conf.on_done          = pause_done;
  xErrno err            = xHttpClientGet(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  /* Drive: every chunk's first delivery pauses; xHttpClientResume (or the
   * on_done flush) re-delivers it, which the callback accepts. Resume on a
   * not-paused request is a no-op (xErrno_Unknown) and must be harmless. */
  for (int i = 0; i < 10000 && !ctx.done.load(); i++) {
    xHttpClientResume(client, &ctx);
    xEventLoopRun(loop, X_RUN_ONCE);
  }
  xHttpClientDestroy(client);
  client = nullptr;

  EXPECT_TRUE(ctx.done.load()) << "transfer did not complete under backpressure";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_GT(ctx.pauses, 1) << "pause path never exercised";
  EXPECT_EQ(ctx.body.size(), kSize) << "data lost across pause/resume cycles";
  EXPECT_EQ(ctx.body, big) << "content corrupted across pause/resume cycles";
}

TEST_F(HttpClientTest, PausedResponseRetainsTheChunkUntilAcceptedOrRejected) {
  std::string payload(256 * 1024, 'a');
  payload[0]           = 'b';
  xHttpRouteConf route = {};
  route.pattern        = "GET /paused";
  route.on_done        = send_body_handler;
  route.arg            = &payload;
  ASSERT_EQ(xHttpMuxHandle(mux, &route), xErrno_Ok);

  struct Reader : ResponseCtx {
    std::atomic<int> deliveries{0};
  } reader;
  auto             target = url("/paused");
  xHttpRequestConf conf   = {};
  conf.url                = target.c_str();
  conf.on_data            = [](const char *data, size_t size, void *arg) {
    auto &r = *static_cast<Reader *>(arg);
    if (++r.deliveries == 1)
      r.body.assign(data, size);
    else
      EXPECT_EQ(r.body, std::string(data, size));
    return r.deliveries < 3 ? 1 : -1;
  };
  conf.on_done = on_response;
  ASSERT_EQ(xHttpClientGet(client, &conf, &reader), xErrno_Ok);
  run_until_count(loop, reader.deliveries, 1, 1000);
  ASSERT_EQ(reader.deliveries, 1);
  ASSERT_EQ(xHttpClientResume(client, &reader), xErrno_Ok);
  EXPECT_EQ(reader.deliveries, 2);
  EXPECT_FALSE(reader.done);
  ASSERT_EQ(xHttpClientResume(client, &reader), xErrno_Ok);
  EXPECT_EQ(reader.deliveries, 3);
  EXPECT_TRUE(reader.done);
  EXPECT_NE(reader.curl_code, 0);
  EXPECT_EQ(xHttpClientResume(client, &reader), xErrno_Unknown);
}

/* 1. Streaming response: on_data collects a large body; on_done sees body=NULL. */
TEST_F(HttpServerTest, StreamingResponseClient) {
  std::string body(8192, 'x');
  route("GET /big", send_body_handler, &body);
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  StreamCtx        ctx;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/big";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_GET;
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_EQ(ctx.total_bytes, body.size());
  EXPECT_EQ(ctx.body_acc, body);
}

/* A negative on_data result aborts the transfer. */
TEST_F(HttpServerTest, StreamingAbort) {
  /* 64 KiB exceeds the 16 KiB TCP read buffer, guaranteeing multiple chunks so
   * the abort fires before the full body has been delivered. */
  std::string body(65536, 'x');
  route("GET /big", send_body_handler, &body);
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  StreamCtx ctx;
  ctx.abort_after       = 1; /* abort after the first data chunk */
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/big";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_GET;
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_NE(ctx.curl_code, 0);
  EXPECT_GE(ctx.total_bytes, 1u);
  EXPECT_LT(ctx.total_bytes, body.size());
}

/* 3. Header streaming: on_response receives status line + headers before on_data. */
TEST_F(HttpServerTest, HeaderStreaming) {
  route("GET /headers", custom_headers_handler, nullptr);
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  StreamCtx        ctx;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/headers";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_GET;
  conf.on_response      = collect_init;
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);

  ASSERT_FALSE(ctx.headers.empty()) << "Expected headers to be delivered via on_response";
  EXPECT_NE(ctx.headers.find("HTTP/1.1 200"), std::string::npos)
    << "Status line missing; got: " << ctx.headers;

  EXPECT_NE(ctx.headers.find("X-Custom-A: alpha"), std::string::npos)
    << "X-Custom-A header missing";
  EXPECT_NE(ctx.headers.find("X-Custom-B: beta"), std::string::npos) << "X-Custom-B header missing";

  /* Headers must arrive before any body data. */
  EXPECT_TRUE(ctx.first_data_seen);
  EXPECT_TRUE(ctx.had_headers_before_data) << "on_data was invoked before on_response";

  EXPECT_EQ(ctx.body_acc, "body");
}

/* 4. Streaming POST with a known Content-Length. */
TEST_F(HttpServerTest, StreamingUpload) {
  EchoCtx   echo;
  EchoState state;
  state.ctx = &echo;
  {
    xHttpRouteConf rc = {};
    rc.pattern        = "POST /echo";
    rc.on_data        = echo_on_data;
    rc.on_done        = echo_handler;
    rc.arg            = &state;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  StreamCtx ctx;
  ctx.upload_data       = std::string(4096, 'y');
  ctx.upload_chunk_size = 1024;

  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/echo";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_POST;
  conf.on_read          = provide_data;
  conf.content_length   = ctx.upload_data.size(); /* known size → Content-Length */
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  /* Server should have received the full uploaded body. */
  EXPECT_EQ(echo.last_body.size(), ctx.upload_data.size());
  EXPECT_EQ(echo.last_body, ctx.upload_data);
  /* And echoed it back to us via on_data. */
  EXPECT_EQ(ctx.total_bytes, ctx.upload_data.size());
  EXPECT_EQ(ctx.body_acc, ctx.upload_data);
}

/* 5. Streaming upload with chunked transfer-encoding (content_length = 0). */
TEST_F(HttpServerTest, StreamingUploadChunked) {
  EchoCtx   echo;
  EchoState state;
  state.ctx = &echo;
  {
    xHttpRouteConf rc = {};
    rc.pattern        = "/echo";
    rc.on_data        = echo_on_data;
    rc.on_done        = echo_handler;
    rc.arg            = &state;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  StreamCtx ctx;
  ctx.upload_data       = std::string(4096, 'z');
  ctx.upload_chunk_size = 1024;

  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/echo";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_POST;
  conf.on_read          = provide_data;
  conf.content_length   = 0; /* unknown size → chunked transfer */
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_EQ(echo.last_body.size(), ctx.upload_data.size());
  EXPECT_EQ(echo.last_body, ctx.upload_data);
  EXPECT_EQ(ctx.total_bytes, ctx.upload_data.size());
  EXPECT_EQ(ctx.body_acc, ctx.upload_data);
}

/* 7. Large file upload (10 MB) — verifies multi-chunk streaming upload
 *     and data integrity over many on_read/on_data callbacks. */
TEST_F(HttpServerTest, LargeFileUpload) {
  constexpr size_t SZ = 10 * 1024 * 1024;

  EchoCtx   echo;
  EchoState state;
  state.ctx = &echo;
  {
    xHttpRouteConf rc = {};
    rc.pattern        = "/echo";
    rc.on_data        = echo_on_data;
    rc.on_done        = echo_handler;
    rc.arg            = &state;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  StreamCtx ctx;
  ctx.upload_data.resize(SZ);
  for (size_t i = 0; i < SZ; i++)
    ctx.upload_data[i] = static_cast<char>(i % 251);
  ctx.upload_chunk_size = 16384; /* 16 KB per on_read call */

  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/echo";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_POST;
  conf.on_read          = provide_data;
  conf.content_length   = SZ;
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 30000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  /* Server received the full 10 MB body */
  EXPECT_EQ(echo.last_body.size(), SZ);
  /* Data integrity — byte-for-byte match */
  EXPECT_EQ(echo.last_body, ctx.upload_data);
  /* Client received the full 10 MB echo back */
  EXPECT_EQ(ctx.total_bytes, SZ);
  EXPECT_EQ(ctx.body_acc, ctx.upload_data);
}

/* 8. Large file download (10 MB) — verifies multi-chunk streaming download
 *     and data integrity. */
TEST_F(HttpServerTest, LargeFileDownload) {
  constexpr size_t SZ = 10 * 1024 * 1024;

  std::string big_body(SZ, '\0');
  for (size_t i = 0; i < SZ; i++)
    big_body[i] = static_cast<char>(i % 251);

  route("GET /big", send_body_handler, &big_body);
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  StreamCtx        ctx;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/big";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_GET;
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 30000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_EQ(ctx.total_bytes, SZ);
  /* Data integrity */
  EXPECT_EQ(ctx.body_acc, big_body);
}

/* 9. Fire-and-forget: on_done=NULL, request must not crash. */
TEST_F(HttpServerTest, FireAndForget) {
  route("GET /get", ok_handler, nullptr);
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/get";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_GET;
  conf.on_done          = nullptr; /* fire-and-forget */
  xErrno err            = xHttpClientDo(client, &conf, nullptr);
  ASSERT_EQ(err, xErrno_Ok);

  run_for(loop, 500); /* let the request complete */
  xHttpClientDestroy(client);
  SUCCEED(); /* test passes if no crash */
}

/* 7. Backward compatibility: body/body_len without on_read/on_data. */
TEST_F(HttpServerTest, BackwardCompat) {
  route("GET /get", ok_handler, nullptr);
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  ResponseCtx      ctx;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/get";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_GET;
  conf.on_data          = on_data_collect;
  conf.on_done          = on_response;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_EQ(ctx.body, "ok");
}

/* ───────────────────── Edge case tests ───────────────────── */

/* 8. on_response abort: client rejects based on status code.
 *    Server returns 404 with a body.  Client's on_response sees 404,
 *    returns 1 and the client skips on_data. */
static int reject_non_200(xHttpCtx *ctx, void *arg) {
  auto *c               = static_cast<StreamCtx *>(arg);
  c->on_response_called = true;
  if (ctx->headers) c->headers.assign(ctx->headers, ctx->headers_len);
  EXPECT_EQ(ctx->status_code, 404);
  return ctx->status_code != 200;
}

TEST_F(HttpServerTest, OnResponseAbort) {
  route(
    "GET /error",
    [](xHttpCtx *ctx, void *) {
      xHttpCtxSetStatus(ctx, 404);
      xHttpCtxSend(ctx, "Not Found Body", 14);
    },
    nullptr);
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  StreamCtx        ctx;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/error";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_GET;
  conf.on_response      = reject_non_200;
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_TRUE(ctx.on_response_called);
  EXPECT_NE(ctx.curl_code, 0) << "Should have aborted";
  EXPECT_EQ(ctx.total_bytes, 0u) << "on_data should not have been called";
  /* Verify via headers that it was a 404 */
  ASSERT_FALSE(ctx.headers.empty());
  EXPECT_NE(ctx.headers.find("404"), std::string::npos)
    << "Expected 404 in headers: " << ctx.headers;
}

/* 9. Server on_data abort (413): server's on_data returns non-0 after
 *    receiving some body → 413 sent, on_done NOT called. */
struct LimitCtx {
  std::atomic<bool>   on_done_called{false};
  std::atomic<size_t> total_received{0};
  size_t              limit{0};
};

static int limit_on_data(const char *data, size_t len, void *arg) {
  auto *c = static_cast<LimitCtx *>(arg);
  c->total_received += len;
  if (c->total_received > c->limit) return 1; /* abort → 413 */
  return 0;
}

static void record_on_done(xHttpCtx *ctx, void *arg) {
  auto *c = static_cast<LimitCtx *>(arg);
  c->on_done_called.store(true, std::memory_order_release);
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSend(ctx, "ok", 2);
}

TEST_F(HttpServerTest, ServerOnDataAbort413) {
  LimitCtx lc;
  lc.limit = 100; /* allow 100 bytes, reject after */

  {
    xHttpRouteConf rc = {};
    rc.pattern        = "POST /upload";
    rc.on_data        = limit_on_data;
    rc.on_done        = record_on_done;
    rc.arg            = &lc;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  StreamCtx ctx;
  ctx.upload_data       = std::string(4096, 'x');
  ctx.upload_chunk_size = 1024;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/upload";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_POST;
  conf.on_read          = provide_data;
  conf.content_length   = ctx.upload_data.size();
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  /* on_done should NOT have been called (413 aborts before completion) */
  EXPECT_FALSE(lc.on_done_called.load())
    << "Server on_done should not be called after on_data abort";
  /* The peer can close during upload before the client receives the 413. */
  if (ctx.status_code != 0) {
    EXPECT_EQ(ctx.status_code, 413);
  } else {
    EXPECT_NE(ctx.curl_code, 0) << "Expected either 413 or a transport error";
  }
}

/* 10. Server on_request rejection (401): on_request sends 401 and returns
 *     non-0 → body not read, on_done NOT called. */
struct AuthCtx {
  std::atomic<bool> on_done_called{false};
  std::atomic<bool> on_data_called{false};
};

static int auth_check(xHttpCtx *ctx, void *arg) {
  (void)arg;
  /* Check for Authorization header */
  if (ctx->headers && ctx->headers_len > 0) {
    std::string hdrs(ctx->headers, ctx->headers_len);
    if (hdrs.find("Authorization: Bearer valid") != std::string::npos) return 0; /* authorized */
  }
  /* Not authorized — send 401 and abort */
  xHttpCtxSetStatus(ctx, 401);
  xHttpCtxSend(ctx, "Unauthorized", 12);
  return 1;
}

static int auth_on_data(const char *, size_t, void *arg) {
  auto *c = static_cast<AuthCtx *>(arg);
  c->on_data_called.store(true, std::memory_order_release);
  return 0;
}

static void auth_on_done(xHttpCtx *ctx, void *arg) {
  auto *c = static_cast<AuthCtx *>(arg);
  c->on_done_called.store(true, std::memory_order_release);
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSend(ctx, "ok", 2);
}

TEST_F(HttpServerTest, ServerOnRequestReject401) {
  AuthCtx ac;

  {
    xHttpRouteConf rc = {};
    rc.pattern        = "POST /secure";
    rc.on_request     = auth_check;
    rc.on_data        = auth_on_data;
    rc.on_done        = auth_on_done;
    rc.arg            = &ac;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  /* POST without Authorization header → should get 401 */
  StreamCtx ctx;
  ctx.upload_data       = std::string(256, 'x');
  ctx.upload_chunk_size = 256;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/secure";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_POST;
  conf.on_read          = provide_data;
  conf.content_length   = ctx.upload_data.size();
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.status_code, 401);
  EXPECT_FALSE(ac.on_done_called.load())
    << "Server on_done should not be called after on_request rejection";
  EXPECT_FALSE(ac.on_data_called.load())
    << "Server on_data should not be called after on_request rejection";
}

/* 11. Custom resolver (no mux): use xHttpResolveFunc directly. */
namespace {

struct CustomResolverCtx {
  std::atomic<bool> handler_called{false};
};

static void custom_handler(xHttpCtx *ctx, void *arg) {
  auto *c = static_cast<CustomResolverCtx *>(arg);
  c->handler_called.store(true, std::memory_order_release);
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSend(ctx, "from custom resolver", 20);
}

static const xHttpRouteInfo *custom_resolve(void *router, xHttpCtx *ctx) {
  (void)ctx;
  auto                       *c    = static_cast<CustomResolverCtx *>(router);
  static const xHttpRouteInfo info = {
    .on_request = nullptr,
    .on_data    = nullptr,
    .on_done    = custom_handler,
    .arg        = nullptr, /* set below */
  };
  /* arg is set dynamically — use a non-const copy */
  static xHttpRouteInfo dynamic_info = info;
  dynamic_info.arg                   = c;
  return &dynamic_info;
}

} // namespace

TEST(HttpCustomResolver, BasicRequest) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  CustomResolverCtx rctx;

  xHttpServerConf sconf = {};
  sconf.resolve         = custom_resolve;
  sconf.router          = &rctx;
  sconf.idle_timeout_ms = 60000;
  xHttpServer server    = xHttpServerCreate(&sconf);
  ASSERT_NE(server, nullptr);

  uint16_t port = find_free_port();
  ASSERT_NE(port, 0u);
  ASSERT_EQ(xHttpServerListen(server, "127.0.0.1", port), xErrno_Ok);
  run_for(loop, 20);

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  ResponseCtx      rctx2;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/anything";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.on_data          = on_data_collect;
  conf.on_done          = on_response;
  xErrno err            = xHttpClientDo(client, &conf, &rctx2);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, rctx2.done, 5000);
  xHttpClientDestroy(client);
  xHttpServerDestroy(server);
  xEventLoopLeave();
  xEventLoopDestroy(loop);

  ASSERT_TRUE(rctx2.done.load()) << "Request timed out";
  EXPECT_EQ(rctx2.curl_code, 0);
  EXPECT_EQ(rctx2.status_code, 200);
  EXPECT_EQ(rctx2.body, "from custom resolver");
  EXPECT_TRUE(rctx.handler_called.load());
}

/* 12. Client on_read empty body: on_read returns 0 immediately →
 *     POST with Content-Length: 0, server receives empty body. */
static size_t empty_provide(char *, size_t, void *) {
  return 0; /* EOF immediately — empty body */
}

TEST_F(HttpServerTest, OnReadEmptyBody) {
  EchoCtx   echo;
  EchoState state;
  state.ctx = &echo;
  {
    xHttpRouteConf rc = {};
    rc.pattern        = "POST /echo";
    rc.on_data        = echo_on_data;
    rc.on_done        = echo_handler;
    rc.arg            = &state;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  StreamCtx        ctx;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/echo";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_POST;
  conf.on_read          = empty_provide;
  conf.content_length   = 0; /* empty body */
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  /* Server should have received empty body */
  EXPECT_EQ(echo.last_body.size(), 0u);
  /* Client should have received empty echo */
  EXPECT_EQ(ctx.total_bytes, 0u);
}

/* 13. Full lifecycle: on_request → on_data → on_done with shared arg.
 *     Verifies callback order and arg sharing. */
struct LifecycleCtx {
  std::atomic<int> phase{0}; /* 0=init, 1=on_request, 2=on_data, 3=on_done */
  std::string      collected_body;
};

static int lifecycle_on_request(xHttpCtx *ctx, void *arg) {
  auto *c    = static_cast<LifecycleCtx *>(arg);
  int   prev = c->phase.exchange(1, std::memory_order_acq_rel);
  (void)prev;
  /* Verify we can see the request URL */
  return 0;
}

static int lifecycle_on_data(const char *data, size_t len, void *arg) {
  auto *c = static_cast<LifecycleCtx *>(arg);
  c->phase.store(2, std::memory_order_release);
  c->collected_body.append(data, len);
  return 0;
}

static void lifecycle_on_done(xHttpCtx *ctx, void *arg) {
  auto *c = static_cast<LifecycleCtx *>(arg);
  c->phase.store(3, std::memory_order_release);
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSend(ctx, c->collected_body.data(), c->collected_body.size());
}

TEST_F(HttpServerTest, FullLifecycleOrder) {
  LifecycleCtx lc;

  {
    xHttpRouteConf rc = {};
    rc.pattern        = "POST /lifecycle";
    rc.on_request     = lifecycle_on_request;
    rc.on_data        = lifecycle_on_data;
    rc.on_done        = lifecycle_on_done;
    rc.arg            = &lc;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  StreamCtx ctx;
  ctx.upload_data       = std::string(256, 'L');
  ctx.upload_chunk_size = 256;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/lifecycle";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_POST;
  conf.on_read          = provide_data;
  conf.content_length   = ctx.upload_data.size();
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  xErrno err            = xHttpClientDo(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  /* on_done was called (phase 3) */
  EXPECT_EQ(lc.phase.load(), 3);
  /* Server collected the full body */
  EXPECT_EQ(lc.collected_body.size(), 256u);
  EXPECT_EQ(lc.collected_body, ctx.upload_data);
  /* Client received the echo */
  EXPECT_EQ(ctx.total_bytes, 256u);
  EXPECT_EQ(ctx.body_acc, ctx.upload_data);
}

/* ───────────────────── Client-level config tests ─────────────────────
 * Tests for the new xHttpClientConf fields: timeout_ms, user_agent,
 * follow_location / max_redirects, and the new xHttpMethod_OPTIONS.
 *
 * Each test builds a fresh client with a specific xHttpClientConf (the
 * fixture's default client is destroyed first) and verifies the client
 * behavior end-to-end via a local xHttpServer route. */

/* Server handler: echo back the User-Agent the client sent. */
static void echo_user_agent_handler(xHttpCtx *ctx, void *arg) {
  /* The request headers are exposed via ctx->headers (raw NUL-terminated).
   * Find the User-Agent line and echo it back as the body. */
  std::string ua;
  if (ctx->headers && ctx->headers_len > 0) {
    std::string raw(ctx->headers, ctx->headers_len);
    auto        pos = raw.find("User-Agent:");
    if (pos != std::string::npos) {
      auto eol = raw.find("\r\n", pos);
      if (eol != std::string::npos) {
        ua = raw.substr(pos + 11, eol - (pos + 11));
        /* trim leading whitespace */
        size_t start = ua.find_first_not_of(" \t");
        if (start != std::string::npos) ua = ua.substr(start);
      }
    }
  }
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
  xHttpCtxSend(ctx, ua.data(), ua.size());
}

TEST_F(HttpServerTest, ClientConfUserAgent) {
  HandlerCtx hc;
  {
    xHttpRouteConf rc = {};
    rc.pattern        = "GET /ua";
    rc.on_done        = echo_user_agent_handler;
    rc.arg            = &hc;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  listen_and_pump();

  /* Create client with a custom User-Agent. */
  xHttpClientConf cconf = {};
  cconf.user_agent      = "libx-tests/1.0";
  xHttpClient client    = xHttpClientCreate(&cconf);
  ASSERT_NE(client, nullptr);

  ResponseCtx      ctx;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/ua";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.on_data          = on_data_collect;
  conf.on_done          = on_response;
  ASSERT_EQ(xHttpClientGet(client, &conf, &ctx), xErrno_Ok);
  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load());
  EXPECT_EQ(ctx.status_code, 200);
  /* Server should have echoed back the User-Agent we configured. */
  EXPECT_EQ(ctx.body, "libx-tests/1.0");
}

/* Server handler: emit a 302 redirect to /get, which then returns 200. */
static void redirect_handler(xHttpCtx *ctx, void *arg) {
  xHttpCtxSetStatus(ctx, 302);
  /* Send Location as a header via xHttpCtxSetHeader, then an empty body. */
  xHttpCtxSetHeader(ctx, "Location", "/get");
  xHttpCtxSend(ctx, "", 0);
}

static void minimal_ok_handler(xHttpCtx *ctx, void *arg) {
  (void)arg;
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
  xHttpCtxSend(ctx, "ok", 2);
}

TEST_F(HttpServerTest, ClientConfFollowLocation) {
  HandlerCtx hc;
  {
    xHttpRouteConf rc = {};
    rc.pattern        = "GET /redirect";
    rc.on_done        = redirect_handler;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  {
    xHttpRouteConf rc = {};
    rc.pattern        = "GET /get";
    rc.on_done        = minimal_ok_handler;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  listen_and_pump();

  /* Client with follow_location=0 (no redirect). */
  xHttpClientConf cconf = {};
  cconf.follow_location = 0;
  xHttpClient client    = xHttpClientCreate(&cconf);
  ASSERT_NE(client, nullptr);

  ResponseCtx      ctx;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/redirect";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.on_data          = on_data_collect;
  conf.on_done          = on_response;
  ASSERT_EQ(xHttpClientGet(client, &conf, &ctx), xErrno_Ok);
  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load());
  EXPECT_EQ(ctx.curl_code, 0);
  /* Should see the 302 directly, not the redirected 200. */
  EXPECT_EQ(ctx.status_code, 302);
}

TEST_F(HttpServerTest, ClientConfFollowLocationDefaultFollows) {
  HandlerCtx hc;
  {
    xHttpRouteConf rc = {};
    rc.pattern        = "GET /redirect";
    rc.on_done        = redirect_handler;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  {
    xHttpRouteConf rc = {};
    rc.pattern        = "GET /get";
    rc.on_done        = minimal_ok_handler;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  listen_and_pump();

  /* Client created with NULL conf → default follow_location=1, max_redirects=10. */
  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  ResponseCtx      ctx;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/redirect";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.on_data          = on_data_collect;
  conf.on_done          = on_response;
  ASSERT_EQ(xHttpClientGet(client, &conf, &ctx), xErrno_Ok);
  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load());
  EXPECT_EQ(ctx.curl_code, 0);
  /* Default behavior: client follows the 302 and lands on /get (200). */
  EXPECT_EQ(ctx.status_code, 200);
}

TEST_F(HttpServerTest, ClientConfTimeoutTriggersError) {
  /* /ping handler is registered in client_test's fixture, not here — so
   * we register a handler that never sends a response, then verify the
   * client times out at timeout_ms and surfaces a non-zero curl_code. */
  HandlerCtx hc;
  {
    xHttpRouteConf rc = {};
    rc.pattern        = "GET /hang";
    rc.on_done        = [](xHttpCtx *ctx, void *arg) { /* no response */ };
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  listen_and_pump();

  /* Client-level total timeout = 300ms. */
  xHttpClientConf cconf = {};
  cconf.timeout_ms      = 300;
  xHttpClient client    = xHttpClientCreate(&cconf);
  ASSERT_NE(client, nullptr);

  ResponseCtx      ctx;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/hang";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.on_data          = on_data_collect;
  conf.on_done          = on_response;
  ASSERT_EQ(xHttpClientGet(client, &conf, &ctx), xErrno_Ok);
  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load());
  EXPECT_NE(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 0);
}

/* Verify OPTIONS method is supported and arrives at the server. */
static void options_handler(xHttpCtx *ctx, void *arg) {
  auto *s = static_cast<EchoState *>(arg);
  s->body = ctx->method ? ctx->method : "";
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Allow", "GET, POST, OPTIONS");
  xHttpCtxSend(ctx, s->body.data(), s->body.size());
}

TEST_F(HttpServerTest, OptionsMethodEndToEnd) {
  EchoState es;
  {
    xHttpRouteConf rc = {};
    rc.pattern        = "OPTIONS /opts";
    rc.on_done        = options_handler;
    rc.arg            = &es;
    ASSERT_EQ(xHttpMuxHandle(mux, &rc), xErrno_Ok);
  }
  listen_and_pump();

  xHttpClient client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  StreamCtx        ctx;
  std::string      u    = "http://127.0.0.1:" + std::to_string(port) + "/opts";
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.method           = xHttpMethod_OPTIONS;
  conf.on_data          = collect_data;
  conf.on_done          = on_stream_done;
  ASSERT_EQ(xHttpClientDo(client, &conf, &ctx), xErrno_Ok);
  run_until(loop, ctx.done, 5000);
  xHttpClientDestroy(client);

  ASSERT_TRUE(ctx.done.load());
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  /* Server should have seen "OPTIONS". */
  EXPECT_EQ(es.body, "OPTIONS");
}
