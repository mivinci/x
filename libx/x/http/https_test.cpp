/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * https_test.cpp - HTTPS integration tests (xhttp client + server TLS)
 *
 * Tests the xHttpClient TLS configuration (xTlsConf) against
 * the xHttpServer TLS listener, covering:
 *   - Client TLS config API (parameter validation)
 *   - HTTPS GET / POST / Do / SSE
 *   - Custom CA path, DNS and IP subject alternative names
 *   - Self-signed certificate rejection (verify enabled)
 *   - Wrong CA path
 *   - Mutual TLS (mTLS) with plain and password-protected client keys
 *   - Concurrent HTTPS requests
 */

#include "server_private.h"
#include "server_test_helper.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <x/http/client.h>
#include <x/http/server.h>

/* ═══════════════════════════════════════════════════════════════════════════
 *  Helpers
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* find_free_port / pump_until / pump_until_count removed — use the
 * shared helpers from server_test_helper.h instead. */

/* ═══════════════════════════════════════════════════════════════════════════
 *  Client TLS config API tests (no TLS backend required)
 * ═══════════════════════════════════════════════════════════════════════════
 */

TEST(HttpsClientConfig, CreateWithTlsConfigDoesNotCrash) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  xHttpClientConf conf = {};
  xTlsConf        tls  = {};
  tls.skip_verify      = 1;
  conf.tls             = &tls;
  xHttpClient c        = xHttpClientCreate(&conf);
  EXPECT_NE(c, nullptr);
  xHttpClientDestroy(c);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(HttpsClientConfig, SetTlsNullConfResetsToDefaults) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  /* Create with TLS config */
  xTlsConf tls         = {};
  tls.ca               = "/tmp/ca.pem";
  tls.skip_verify      = 1;
  xHttpClientConf conf = {};
  conf.tls             = &tls;
  xHttpClient client   = xHttpClientCreate(&conf);
  ASSERT_NE(client, nullptr);

  /* Recreate with defaults (NULL conf) */
  xHttpClientDestroy(client);
  client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  /* Should not crash on subsequent use */
  xHttpClientDestroy(client);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(HttpsClientConfig, SetTlsWithAllFields) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  xTlsConf tls         = {};
  tls.ca               = "/tmp/ca.pem";
  tls.cert             = "/tmp/client.pem";
  tls.key              = "/tmp/client-key.pem";
  tls.key_password     = "secret";
  tls.skip_verify      = 0;
  xHttpClientConf conf = {};
  conf.tls             = &tls;
  xHttpClient client   = xHttpClientCreate(&conf);
  ASSERT_NE(client, nullptr);

  /* Overwrite with different config by recreating */
  xHttpClientDestroy(client);
  xTlsConf tls2         = {};
  tls2.skip_verify      = 1;
  xHttpClientConf conf2 = {};
  conf2.tls             = &tls2;
  client                = xHttpClientCreate(&conf2);
  ASSERT_NE(client, nullptr);

  xHttpClientDestroy(client);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  HTTPS integration tests (require a TLS backend)
 * ═══════════════════════════════════════════════════════════════════════════
 */

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)

/* ── Response context ──────────────────────────────────────────────────── */

namespace {

struct RespCtx {
  std::atomic<bool> done{false};
  long              status_code{0};
  int               curl_code{-1};
  xHttpVersion      version{xHttpVersion_Default};
  std::string       body{};
  std::string       headers{};
  std::string       curl_error{};
  /* Upload state — used when on_read is set */
  std::string upload_data{};
  size_t      upload_offset{0};
};

static void on_resp(xHttpCtx *ctx, void *arg) {
  auto *c        = static_cast<RespCtx *>(arg);
  c->status_code = ctx->status_code;
  c->curl_code   = ctx->curl_code;
  c->version     = ctx->http_version;
  if (ctx->headers && ctx->headers_len > 0) c->headers.assign(ctx->headers, ctx->headers_len);
  if (ctx->curl_error) c->curl_error = ctx->curl_error;
  c->done.store(true, std::memory_order_release);
}

static int on_data_collect(const char *data, size_t len, void *arg) {
  auto *c = static_cast<RespCtx *>(arg);
  c->body.append(data, len);
  return 0;
}

static size_t on_read_provide(char *buf, size_t bufsize, void *arg) {
  auto  *c         = static_cast<RespCtx *>(arg);
  size_t remaining = c->upload_data.size() - c->upload_offset;
  if (remaining == 0) return 0; /* EOF */
  size_t n = bufsize < remaining ? bufsize : remaining;
  memcpy(buf, c->upload_data.data() + c->upload_offset, n);
  c->upload_offset += n;
  return n;
}

struct SseCtx {
  RespCtx                  upload;
  std::vector<std::string> events;
  std::vector<std::string> data;
  std::atomic<bool>        done{false};
  int                      done_curl_code{-1};
};

static int on_sse_ev(const xSseEvent *ev, void *arg) {
  auto *ctx = static_cast<SseCtx *>(arg);
  ctx->events.emplace_back(ev->event ? ev->event : "");
  ctx->data.emplace_back(ev->data ? ev->data : "");
  return 0;
}

static void on_sse_end(int curl_code, void *arg) {
  auto *ctx           = static_cast<SseCtx *>(arg);
  ctx->done_curl_code = curl_code;
  ctx->done.store(true, std::memory_order_release);
}

static void expect_sse(xEventLoop loop, SseCtx &ctx) {
  run_until(loop, ctx.done, 5000);
  ASSERT_TRUE(ctx.done.load());
  ASSERT_EQ(ctx.done_curl_code, xHttpClientError_Ok);
  ASSERT_EQ(ctx.data.size(), 2u);
  EXPECT_EQ(ctx.data[0], "hello-tls");
  EXPECT_EQ(ctx.events[1], "custom");
  EXPECT_EQ(ctx.data[1], "world-tls");
}

/* ── Handlers ──────────────────────────────────────────────────────────── */

struct EchoBodyCtx {
  std::string body;
};

static int echo_on_data(const char *data, size_t len, void *arg) {
  auto *c = static_cast<EchoBodyCtx *>(arg);
  c->body.append(data, len);
  return 0;
}

static void echo_handler(xHttpCtx *ctx, void *arg) {
  auto *c = static_cast<EchoBodyCtx *>(arg);
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
  if (c && !c->body.empty()) {
    xHttpCtxSend(ctx, c->body.data(), c->body.size());
  } else {
    const char *msg = "Hello HTTPS!";
    xHttpCtxSend(ctx, msg, strlen(msg));
  }
}

static void sse_handler(xHttpCtx *ctx, void *arg) {
  (void)arg;
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/event-stream");
  xHttpCtxSetHeader(ctx, "Cache-Control", "no-cache");

  const char *ev1 = "data: hello-tls\n\n";
  const char *ev2 = "event: custom\ndata: world-tls\n\n";
  EXPECT_EQ(xHttpCtxWrite(ctx, ev1, strlen(ev1)), xErrno_Ok);
  EXPECT_EQ(xHttpCtxWrite(ctx, ev2, strlen(ev2)), xErrno_Ok);
  EXPECT_EQ(xHttpCtxEndStream(ctx), xErrno_Ok);
}

} // namespace

/* ── Test fixture ──────────────────────────────────────────────────────── */

class HttpsLoopTest : public ::testing::Test {
protected:
  // The openssl executable only creates test material. Both peers use the
  // configured xnet backend. Share files within a suite, never TLS contexts.
  static std::string cert_dir;

  static void make_cert_dir() {
    char dir[] = "./xhttps-XXXXXX";
    ASSERT_NE(mkdtemp(dir), nullptr);
    cert_dir = dir;
  }

  static int openssl(const std::string &args) {
    const auto cmd = "cd " + cert_dir + " && openssl " + args + " 2>/dev/null";
    return std::system(cmd.c_str());
  }

  static void TearDownTestSuite() {
    if (cert_dir.empty()) return;
    for (const char *name : {"server.pem", "server.key", "server.csr", "client.pem", "client.key",
                             "client.csr", "encrypted.key", "ca.pem", "ca.key", "other.pem",
                             "other.key", "untrusted.pem", "extensions.cnf"}) {
      unlink((cert_dir + "/" + name).c_str());
    }
    EXPECT_EQ(rmdir(cert_dir.c_str()), 0);
    cert_dir.clear();
  }

  const std::string cert_path = cert_dir + "/server.pem";
  const std::string key_path  = cert_dir + "/server.key";

  xEventLoop  server_loop = nullptr;
  xHttpServer server      = nullptr;
  xHttpMux    mux         = nullptr;
  uint16_t    tls_port    = 0;
  std::thread loop_thread;
  xEventLoop  client_loop = nullptr;
  xHttpClient client      = nullptr;

  void SetUp() override {
    server_loop = xEventLoopCreate();
    ASSERT_NE(server_loop, nullptr);
    mux = xHttpMuxCreate();
    ASSERT_NE(mux, nullptr);

    xHttpServerConf sconf = {};
    sconf.resolve         = xHttpMuxResolve;
    sconf.router          = mux;
    xEventLoopEnter(server_loop);
    server = xHttpServerCreate(&sconf);
    xEventLoopLeave();
    ASSERT_NE(server, nullptr);

    client_loop = xEventLoopCreate();
    ASSERT_NE(client_loop, nullptr);
    xEventLoopEnter(client_loop);
    client = xHttpClientCreate(nullptr);
    ASSERT_NE(client, nullptr);
  }

  void start_server(const xTlsConf &config) {
    // Socket registration uses the current loop. Restore the client's
    // binding before submitting requests from the test thread.
    xEventLoopEnter(server_loop);
    xErrno err = xHttpServerListenTls(server, "127.0.0.1", 0, &config);
    tls_port   = xHttpServerPort(server);
    xEventLoopLeave();
    ASSERT_EQ(err, xErrno_Ok);
    ASSERT_GT(tls_port, 0);
    run_server();
  }

  void run_server() {
    loop_thread = std::thread([this] {
      xEventLoopEnter(server_loop);
      xEventLoopRun(server_loop, X_RUN_DEFAULT);
      xHttpServerDestroy(server);
      xEventLoopLeave();
    });
  }

  void TearDown() override {
    if (loop_thread.joinable()) {
      xEventLoopStop(server_loop);
      loop_thread.join();
    } else if (server) {
      xEventLoopEnter(server_loop);
      xHttpServerDestroy(server);
      xEventLoopLeave();
    }
    if (client) xHttpClientDestroy(client);
    if (mux) xHttpMuxDestroy(mux);
    if (client_loop) {
      xEventLoopLeave();
      xEventLoopDestroy(client_loop);
    }
    if (server_loop) xEventLoopDestroy(server_loop);
  }

  void route(const char *pattern, xHttpDoneFunc on_done, void *arg = nullptr) {
    xHttpRouteConf conf = {};
    conf.pattern        = pattern;
    conf.on_done        = on_done;
    conf.arg            = arg;
    ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  }

  std::string url(const std::string &path, const std::string &host = "localhost") {
    return "https://" + host + ":" + std::to_string(tls_port) + path;
  }

  void create_client(const xTlsConf *tls) {
    xHttpClientDestroy(client);
    xHttpClientConf conf = {};
    conf.tls             = tls;
    client               = xHttpClientCreate(&conf);
    ASSERT_NE(client, nullptr);
  }

  void get(const std::string &target, RespCtx &response,
           xHttpVersion version = xHttpVersion_Default) {
    xHttpRequestConf conf = {};
    conf.url              = target.c_str();
    conf.http_version     = version;
    conf.timeout_ms       = 4000;
    conf.on_data          = on_data_collect;
    conf.on_done          = on_resp;
    ASSERT_EQ(xHttpClientGet(client, &conf, &response), xErrno_Ok);
    run_until(client_loop, response.done, 5000);
    if (!response.done.load()) {
      // Destruction calls on_done for pending requests. Keep its argument alive.
      xHttpClientDestroy(client);
      client = nullptr;
      FAIL() << "Request timed out: " << target;
    }
  }

  void expect_success(const std::string &target, xHttpVersion version = xHttpVersion_Default) {
    RespCtx response;
    ASSERT_NO_FATAL_FAILURE(get(target, response, version));
    EXPECT_EQ(response.curl_code, xHttpClientError_Ok) << response.curl_error;
    if (version != xHttpVersion_Default) EXPECT_EQ(response.version, version);
    EXPECT_EQ(response.status_code, 200);
    EXPECT_EQ(response.body, "Hello HTTPS!");
  }

  void expect_tls_failure(const std::string &target) {
    RespCtx response;
    ASSERT_NO_FATAL_FAILURE(get(target, response));
    EXPECT_TRUE(response.curl_code == xHttpClientError_Tls ||
                response.curl_code == xHttpClientError_Certificate)
      << response.curl_code << " " << response.curl_error;
    EXPECT_EQ(response.status_code, 0);
    EXPECT_TRUE(response.body.empty());
  }
};

std::string HttpsLoopTest::cert_dir;

class HttpsIntegrationTest : public HttpsLoopTest {
protected:
  const std::string ca_cert_path = cert_path;
  EchoBodyCtx       echo_ctx;

  static void SetUpTestSuite() {
    ASSERT_NO_FATAL_FAILURE(make_cert_dir());
    // 127.0.0.1 appears as a DNS name. The IP SAN covers a different address.
    ASSERT_EQ(openssl("req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost "
                      "-addext subjectAltName=DNS:localhost,DNS:127.0.0.1,IP:127.0.0.2 "
                      "-keyout server.key -out server.pem"),
              0)
      << "Failed to generate self-signed certificate";
  }

  void route_with_data(const char *pattern, xHttpDataFunc on_data, xHttpDoneFunc on_done,
                       void *arg) {
    xHttpRouteConf conf = {};
    conf.pattern        = pattern;
    conf.on_data        = on_data;
    conf.on_done        = on_done;
    conf.arg            = arg;
    ASSERT_EQ(xHttpMuxHandle(mux, &conf), xErrno_Ok);
  }

  /** Start TLS server and background event loop. */
  void listen_tls_and_start() {
    xTlsConf config    = {};
    config.cert        = cert_path.c_str();
    config.key         = key_path.c_str();
    config.skip_verify = 1;
    start_server(config);
  }

  /** Configure client to skip TLS verification (for self-signed certs). */
  void client_skip_verify() {
    xTlsConf tls    = {};
    tls.skip_verify = 1;
    create_client(&tls);
  }

  /** Configure client with a specific CA path. */
  void client_set_ca(const std::string &ca) {
    xTlsConf tls = {};
    tls.ca       = ca.c_str();
    create_client(&tls);
  }
};

/* ── HTTPS GET with skip_verify ────────────────────────────────────────── */

TEST_F(HttpsIntegrationTest, GetWithSkipVerify) {
  route("GET /hello", echo_handler, nullptr);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  client_skip_verify();

  RespCtx          ctx{};
  std::string      u    = url("/hello");
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.on_data          = on_data_collect;
  conf.on_done          = on_resp;
  xErrno err            = xHttpClientGet(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(client_loop, ctx.done, 5000);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_EQ(ctx.body, "Hello HTTPS!");
}

static void expect_tls_nodelay(xHttpCtx *ctx) {
  auto     *stream = static_cast<xHttpStream_ *>(ctx->internal_);
  int       value  = 0;
  socklen_t len    = sizeof(value);
  ASSERT_EQ(getsockopt(xSocketFd(stream->conn->sock), IPPROTO_TCP, TCP_NODELAY, &value, &len), 0);
  EXPECT_NE(value, 0);
}

TEST_F(HttpsIntegrationTest, MultiRecordResponseSendsTheShortTailWithoutNagle) {
  route(
    "GET /large",
    [](xHttpCtx *ctx, void *) {
      expect_tls_nodelay(ctx);
      const std::string body(64 * 1024, 'x');
      EXPECT_EQ(xHttpCtxSend(ctx, body.data(), body.size()), xErrno_Ok);
    },
    nullptr);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  client_set_ca(ca_cert_path);

  RespCtx          response{};
  auto             target = url("/large");
  xHttpRequestConf req    = {};
  req.url                 = target.c_str();
  req.on_data             = on_data_collect;
  req.on_done             = on_resp;
  ASSERT_EQ(xHttpClientGet(client, &req, &response), xErrno_Ok);
  run_until(client_loop, response.done, 5000);
  ASSERT_TRUE(response.done);
  EXPECT_EQ(response.curl_code, 0);
  EXPECT_EQ(response.status_code, 200);
  EXPECT_EQ(response.body, std::string(64 * 1024, 'x'));
}

TEST_F(HttpsIntegrationTest, AdoptTlsListenerAndDrainFromRequestHandler) {
  route(
    "GET /finish",
    [](xHttpCtx *ctx, void *arg) {
      expect_tls_nodelay(ctx);
      EXPECT_EQ(xHttpServerShutdown(static_cast<xHttpServer>(arg), nullptr, nullptr), xErrno_Ok);
      EXPECT_EQ(xHttpCtxSend(ctx, "finished", 8), xErrno_Ok);
    },
    server);

  const char *protocols[] = {"h2", "http/1.1", nullptr};
  xTlsConf    config      = {};
  config.cert             = cert_path.c_str();
  config.key              = key_path.c_str();
  config.skip_verify      = 1; // One-way TLS. The client verifies the local server certificate.
  config.alpn             = protocols;
  xTcpListenerConf conf   = {};
  conf.tls_ctx            = xTlsCtxCreate(&config);
  ASSERT_NE(conf.tls_ctx, nullptr);
  xEventLoopEnter(server_loop);
  auto unexpected = [](xTcpListener, xTcpConn tcp, const sockaddr *, socklen_t, void *) {
    xTcpConnClose(tcp);
    ADD_FAILURE() << "HTTP should own the listener";
  };
  auto listener = xTcpListenerCreate("127.0.0.1", 0, &conf, unexpected, nullptr);
  xTlsCtxDestroy(conf.tls_ctx);
  EXPECT_EQ(xTcpListenerSetCallback(listener, nullptr, nullptr), xErrno_InvalidArg);
  auto rc = xHttpServerListenOn(server, listener);
  if (rc != xErrno_Ok) xTcpListenerDestroy(listener);
  tls_port = xHttpServerPort(server);
  xEventLoopLeave();
  ASSERT_EQ(rc, xErrno_Ok);
  ASSERT_GT(tls_port, 0);
  run_server();

  client_set_ca(ca_cert_path);
  RespCtx          response{};
  auto             target = url("/finish");
  xHttpRequestConf req    = {};
  req.url                 = target.c_str();
  req.on_data             = on_data_collect;
  req.on_done             = on_resp;
  ASSERT_EQ(xHttpClientGet(client, &req, &response), xErrno_Ok);
  run_until(client_loop, response.done, 5000);
  ASSERT_TRUE(response.done);
  EXPECT_EQ(response.curl_code, 0);
  EXPECT_EQ(response.status_code, 200);
  EXPECT_EQ(response.body, "finished");
}

/* ── HTTPS POST with skip_verify ───────────────────────────────────────── */

TEST_F(HttpsIntegrationTest, PostWithSkipVerify) {
  route_with_data("POST /echo", echo_on_data, echo_handler, &echo_ctx);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  client_skip_verify();

  RespCtx     ctx{};
  const char *body = "request-body-data";
  ctx.upload_data.assign(body, strlen(body));
  std::string      u    = url("/echo");
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.on_read          = on_read_provide;
  conf.content_length   = strlen(body);
  conf.on_data          = on_data_collect;
  conf.on_done          = on_resp;
  xErrno err            = xHttpClientPost(client, &conf, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(client_loop, ctx.done, 5000);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_EQ(ctx.body, "request-body-data");
}

TEST_F(HttpsIntegrationTest, PausedUploadResumesAcrossTlsRecords) {
  struct Upload {
    xHttpCtx   *ctx;
    xTimer      resume = nullptr;
    std::string body;
  };
  xHttpRouteConf route = {};
  route.pattern        = "POST /upload";
  route.on_request     = [](xHttpCtx *ctx, void *) {
    auto *upload = new Upload();
    upload->ctx  = ctx;
    xHttpCtxSetUser(ctx, upload);
    return 0;
  };
  route.on_data = [](const char *data, size_t len, void *arg) {
    auto &upload = *static_cast<Upload *>(arg);
    if (upload.body.empty()) {
      EXPECT_EQ(xHttpCtxPauseBody(upload.ctx), xErrno_Ok);
      upload.resume = xTimerStart(
        [](void *arg) {
          auto &pending  = *static_cast<Upload *>(arg);
          pending.resume = nullptr;
          EXPECT_EQ(xHttpCtxResumeBody(pending.ctx), xErrno_Ok);
        },
        arg, nullptr, 1, 0);
      EXPECT_NE(upload.resume, nullptr);
    }
    upload.body.append(data, len);
    return 0;
  };
  route.on_done = [](xHttpCtx *ctx, void *arg) {
    const auto &upload = *static_cast<Upload *>(arg);
    EXPECT_EQ(upload.resume, nullptr);
    xHttpCtxSend(ctx, upload.body.data(), upload.body.size());
  };
  route.on_close = [](xHttpCtx *ctx, void *) {
    auto *upload = static_cast<Upload *>(xHttpCtxUser(ctx));
    if (upload->resume) xTimerStop(upload->resume);
    delete upload;
  };
  ASSERT_EQ(xHttpMuxHandle(mux, &route), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  client_set_ca(ca_cert_path);

  RespCtx ctx;
  ctx.upload_data.resize(128 * 1024 + 7);
  for (size_t i = 0; i < ctx.upload_data.size(); ++i)
    ctx.upload_data[i] = static_cast<char>(i % 251);
  auto             target = url("/upload");
  xHttpRequestConf conf   = {};
  conf.url                = target.c_str();
  conf.http_version       = xHttpVersion_H1;
  conf.timeout_ms         = 4000;
  conf.on_read            = on_read_provide;
  conf.on_data            = on_data_collect;
  conf.on_done            = on_resp;
  ASSERT_EQ(xHttpClientPost(client, &conf, &ctx), xErrno_Ok);
  run_until(client_loop, ctx.done, 5000);
  ASSERT_TRUE(ctx.done.load());
  ASSERT_EQ(ctx.curl_code, 0) << ctx.curl_error;
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_EQ(ctx.body, ctx.upload_data);
}

/* ── HTTPS Do (generic) with custom headers ────────────────────────────── */

TEST_F(HttpsIntegrationTest, DoWithCustomHeaders) {
  route_with_data("PUT /data", echo_on_data, echo_handler, &echo_ctx);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  client_skip_verify();

  RespCtx     ctx{};
  const char *hdrs[] = {"X-Custom: test-value", NULL};
  const char *body   = "put-body";
  ctx.upload_data.assign(body, strlen(body));
  std::string req_url = url("/data");

  xHttpRequestConf config;
  memset(&config, 0, sizeof(config));
  config.url            = req_url.c_str();
  config.method         = xHttpMethod_PUT;
  config.on_read        = on_read_provide;
  config.content_length = strlen(body);
  config.headers        = hdrs;
  config.on_data        = on_data_collect;
  config.on_done        = on_resp;

  xErrno err = xHttpClientDo(client, &config, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(client_loop, ctx.done, 5000);

  ASSERT_TRUE(ctx.done.load()) << "Request timed out";
  EXPECT_EQ(ctx.curl_code, 0);
  EXPECT_EQ(ctx.status_code, 200);
  EXPECT_EQ(ctx.body, "put-body");
}

/* ── HTTPS SSE ─────────────────────────────────────────────────────────── */

TEST_F(HttpsIntegrationTest, SseOverHttps) {
  route("GET /events", sse_handler, nullptr);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  ASSERT_NO_FATAL_FAILURE(client_set_ca(ca_cert_path));

  SseCtx ctx;
  ASSERT_EQ(xHttpClientGetSse(client, url("/events").c_str(), on_sse_ev, on_sse_end, &ctx),
            xErrno_Ok);
  expect_sse(client_loop, ctx);
}

/* ── HTTPS with correct CA path (no skip_verify) ────────────────────── */
TEST_F(HttpsIntegrationTest, GetWithCorrectCaPath) {
  route("GET /hello", echo_handler, nullptr);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  ASSERT_NO_FATAL_FAILURE(client_set_ca(ca_cert_path));
  expect_success(url("/hello"));
}

TEST_F(HttpsIntegrationTest, IpAddressRequiresMatchingIpSubjectAltName) {
  route("GET /hello", echo_handler);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  ASSERT_NO_FATAL_FAILURE(client_set_ca(ca_cert_path));
  expect_tls_failure(url("/hello", "127.0.0.1"));
}

/* ── HTTPS without skip_verify + self-signed cert → should fail ────────── */

TEST_F(HttpsIntegrationTest, SelfSignedCertRejectedWithoutSkipVerify) {
  route("GET /hello", echo_handler, nullptr);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  ASSERT_NO_FATAL_FAILURE(create_client(nullptr));
  expect_tls_failure(url("/hello"));
}

/* ── HTTPS with wrong CA path → should fail ────────────────────────────── */

TEST_F(HttpsIntegrationTest, WrongCaPathFails) {
  route("GET /hello", echo_handler, nullptr);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  ASSERT_NO_FATAL_FAILURE(client_set_ca(cert_dir + "/missing.pem"));
  expect_tls_failure(url("/hello"));
}

/* ── Multiple concurrent HTTPS requests ────────────────────────────────── */

TEST_F(HttpsIntegrationTest, ConcurrentHttpsRequests) {
  route("GET /hello", echo_handler, nullptr);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  client_skip_verify();

  constexpr int    N = 5;
  std::atomic<int> done_count{0};

  std::string u = url("/hello");

  struct MultiCtx {
    std::atomic<int> *counter;
    long              status_code{0};
    int               curl_code{-1};
    std::string       body;
  };
  std::vector<MultiCtx> ctxs(N);
  for (auto &c : ctxs)
    c.counter = &done_count;

  auto multi_on_data = [](const char *data, size_t len, void *arg) {
    auto *ctx = static_cast<MultiCtx *>(arg);
    ctx->body.append(data, len);
    return 0;
  };
  auto multi_cb = [](xHttpCtx *c, void *arg) {
    auto *ctx        = static_cast<MultiCtx *>(arg);
    ctx->status_code = c->status_code;
    ctx->curl_code   = c->curl_code;
    ctx->counter->fetch_add(1, std::memory_order_release);
  };

  for (int i = 0; i < N; i++) {
    xHttpRequestConf conf = {};
    conf.url              = u.c_str();
    conf.on_data          = multi_on_data;
    conf.on_done          = multi_cb;
    xErrno err            = xHttpClientGet(client, &conf, &ctxs[i]);
    ASSERT_EQ(err, xErrno_Ok);
  }

  run_until_count(client_loop, done_count, N, 10000);

  EXPECT_EQ(done_count.load(), N);
  for (int i = 0; i < N; i++) {
    EXPECT_EQ(ctxs[i].curl_code, 0) << "Request " << i << " failed";
    EXPECT_EQ(ctxs[i].status_code, 200) << "Request " << i << " bad status";
    EXPECT_EQ(ctxs[i].body, "Hello HTTPS!") << "Request " << i << " bad body";
  }
}

/* ── mTLS: server requires client cert, client provides it ─────────────── */

class HttpsMtlsTest : public HttpsLoopTest {
protected:
  const std::string ca_cert       = cert_dir + "/ca.pem";
  const std::string other_ca      = cert_dir + "/other.pem";
  const std::string client_cert   = cert_dir + "/client.pem";
  const std::string client_key    = cert_dir + "/client.key";
  const std::string encrypted_key = cert_dir + "/encrypted.key";
  xTlsConf          client_tls    = {};

  static void SetUpTestSuite() {
    ASSERT_NO_FATAL_FAILURE(make_cert_dir());
    ASSERT_EQ(openssl("req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=TestCA "
                      "-addext basicConstraints=critical,CA:TRUE -keyout ca.key -out ca.pem"),
              0)
      << "Failed to generate CA certificate";
    ASSERT_EQ(openssl("req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=OtherCA "
                      "-addext basicConstraints=critical,CA:TRUE -keyout other.key -out other.pem"),
              0)
      << "Failed to generate unrelated CA certificate";

    std::ofstream extensions(cert_dir + "/extensions.cnf");
    extensions << "[server]\nsubjectAltName=DNS:localhost,IP:127.0.0.1\n"
                  "extendedKeyUsage=serverAuth\n[client]\nextendedKeyUsage=clientAuth\n";
    extensions.close();
    ASSERT_TRUE(extensions);

    ASSERT_EQ(openssl("req -newkey rsa:2048 -nodes -subj /CN=localhost "
                      "-keyout server.key -out server.csr"),
              0);
    ASSERT_EQ(openssl("x509 -req -in server.csr -CA ca.pem -CAkey ca.key -set_serial 1 -days 1 "
                      "-extfile extensions.cnf -extensions server -out server.pem"),
              0);
    ASSERT_EQ(openssl("req -newkey rsa:2048 -nodes -subj /CN=TestClient "
                      "-keyout client.key -out client.csr"),
              0);
    ASSERT_EQ(openssl("x509 -req -in client.csr -CA ca.pem -CAkey ca.key -set_serial 2 -days 1 "
                      "-extfile extensions.cnf -extensions client -out client.pem"),
              0);
    ASSERT_EQ(openssl("x509 -req -in client.csr -CA other.pem -CAkey other.key -set_serial 3 "
                      "-days 1 -extfile extensions.cnf -extensions client -out untrusted.pem"),
              0);
    ASSERT_EQ(openssl("pkcs8 -topk8 -in client.key -v2 aes-256-cbc -passout pass:test-password "
                      "-out encrypted.key"),
              0);
  }

  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(HttpsLoopTest::SetUp());
    ASSERT_NO_FATAL_FAILURE(route("GET /secure", echo_handler));
    xTlsConf config = {};
    config.cert     = cert_path.c_str();
    config.key      = key_path.c_str();
    config.ca       = ca_cert.c_str();
    ASSERT_NO_FATAL_FAILURE(start_server(config));

    client_tls.ca   = ca_cert.c_str();
    client_tls.cert = client_cert.c_str();
    client_tls.key  = client_key.c_str();
  }

  void expect_client_rejected() {
    ASSERT_NO_FATAL_FAILURE(create_client(&client_tls));
    // TLS 1.3 can deliver the server's rejection during the first read or write.
    RespCtx response;
    ASSERT_NO_FATAL_FAILURE(get(url("/secure"), response));
    const int code = response.curl_code;
    EXPECT_TRUE(code == xHttpClientError_Tls || code == xHttpClientError_Certificate ||
                code == xHttpClientError_Send || code == xHttpClientError_Receive ||
                code == xHttpClientError_Empty)
      << code << " " << response.curl_error;
    EXPECT_EQ(response.status_code, 0);
    EXPECT_TRUE(response.body.empty());
  }
};

TEST_F(HttpsMtlsTest, MtlsWithClientCert) {
  ASSERT_NO_FATAL_FAILURE(create_client(&client_tls));
  expect_success(url("/secure"));
}

TEST_F(HttpsMtlsTest, MtlsMissingClientCertFails) {
  client_tls.cert = nullptr;
  client_tls.key  = nullptr;
  expect_client_rejected();
}

TEST_F(HttpsMtlsTest, ServerRejectsClientCertFromUntrustedCa) {
  const auto untrusted = cert_dir + "/untrusted.pem";
  client_tls.cert      = untrusted.c_str();
  expect_client_rejected();
}

TEST_F(HttpsMtlsTest, EncryptedClientKeyUsesCopiedPassword) {
  char password[]         = "test-password";
  client_tls.key          = encrypted_key.c_str();
  client_tls.key_password = password;
  ASSERT_NO_FATAL_FAILURE(create_client(&client_tls));
  // Negotiate H2 first. Forcing H1 next requires another TLS handshake
  // with the same copied credentials, even with an idle H2 connection.
  password[0] = '\0';
  ASSERT_NO_FATAL_FAILURE(expect_success(url("/secure"), xHttpVersion_H2));
  expect_success(url("/secure"), xHttpVersion_H1);
}

TEST_F(HttpsMtlsTest, EncryptedClientKeyRejectsWrongPassword) {
  client_tls.key          = encrypted_key.c_str();
  client_tls.key_password = "wrong-password";
  ASSERT_NO_FATAL_FAILURE(create_client(&client_tls));
  expect_tls_failure(url("/secure"));
}

TEST_F(HttpsMtlsTest, EncryptedClientKeyRequiresPassword) {
  client_tls.key = encrypted_key.c_str();
  ASSERT_NO_FATAL_FAILURE(create_client(&client_tls));
  expect_tls_failure(url("/secure"));
}

TEST_F(HttpsMtlsTest, UnrelatedCaRejectsServerDespiteValidClientCert) {
  client_tls.ca = other_ca.c_str();
  ASSERT_NO_FATAL_FAILURE(create_client(&client_tls));
  ASSERT_NO_FATAL_FAILURE(expect_tls_failure(url("/secure")));
  expect_tls_failure(url("/secure", "127.0.0.1"));
}

TEST_F(HttpsMtlsTest, IpAddressMatchesIpSubjectAltName) {
  ASSERT_NO_FATAL_FAILURE(create_client(&client_tls));
  expect_success(url("/secure", "127.0.0.1"));
}

/* ── HTTPS with per-request timeout ────────────────────────────────────── */

TEST_F(HttpsIntegrationTest, HttpsRequestTimeout) {
  // Complete the local handshake but leave the response pending.
  route("GET /timeout", [](xHttpCtx *, void *) {});
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  client_skip_verify();

  RespCtx ctx{};

  std::string      endpoint = url("/timeout");
  xHttpRequestConf config;
  memset(&config, 0, sizeof(config));
  config.url        = endpoint.c_str();
  config.method     = xHttpMethod_GET;
  config.timeout_ms = 500; /* 500ms timeout */
  config.on_data    = on_data_collect;
  config.on_done    = on_resp;

  xErrno err = xHttpClientDo(client, &config, &ctx);
  ASSERT_EQ(err, xErrno_Ok);

  run_until(client_loop, ctx.done, 3000);

  ASSERT_TRUE(ctx.done.load()) << "Request did not time out as expected";
  EXPECT_EQ(ctx.curl_code, xHttpClientError_Timeout);
}

/* ── HTTPS DoSse (POST SSE) ───────────────────────────────────────────── */

TEST_F(HttpsIntegrationTest, DoSseOverHttps) {
  route("POST /sse", sse_handler, nullptr);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  ASSERT_NO_FATAL_FAILURE(client_set_ca(ca_cert_path));

  SseCtx ctx;
  ctx.upload.upload_data     = "{\"prompt\":\"test\"}";
  const char      *headers[] = {"Content-Type: application/json", nullptr};
  auto             target    = url("/sse");
  xHttpRequestConf config    = {};
  config.url                 = target.c_str();
  config.method              = xHttpMethod_POST;
  config.headers             = headers;
  config.content_length      = ctx.upload.upload_data.size();
  config.on_read             = [](char *dst, size_t size, void *arg) {
    auto &sse = *static_cast<SseCtx *>(arg);
    return on_read_provide(dst, size, &sse.upload);
  };
  ASSERT_EQ(xHttpClientDoSse(client, &config, on_sse_ev, on_sse_end, &ctx), xErrno_Ok);
  expect_sse(client_loop, ctx);
  EXPECT_EQ(ctx.upload.upload_offset, ctx.upload.upload_data.size());
}

/* ── Destroy client with in-flight HTTPS request ────────────────────── */
TEST_F(HttpsIntegrationTest, DestroyWithInflightHttpsRequest) {
  route("GET /hello", echo_handler, nullptr);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());
  client_skip_verify();

  std::atomic<bool> cb_called{false};
  auto              cb = [](xHttpCtx *, void *arg) {
    auto *flag = static_cast<std::atomic<bool> *>(arg);
    flag->store(true, std::memory_order_release);
  };

  std::string      u    = url("/hello");
  xHttpRequestConf conf = {};
  conf.url              = u.c_str();
  conf.on_done          = cb;
  xErrno err            = xHttpClientGet(client, &conf, &cb_called);
  ASSERT_EQ(err, xErrno_Ok);

  /* Pump briefly to let the client start the TLS handshake */
  run_for(client_loop, 100);

  /* Destroy while request may be in flight — must not crash */
  xHttpClientDestroy(client);
  client = nullptr; /* prevent double-free in TearDown */
}

/* ── Reset TLS config between requests ─────────────────────────────────── */

TEST_F(HttpsIntegrationTest, ResetTlsConfigBetweenRequests) {
  route("GET /hello", echo_handler, nullptr);
  ASSERT_NO_FATAL_FAILURE(listen_tls_and_start());

  /* First request: skip verify → should succeed */
  {
    xTlsConf tls    = {};
    tls.skip_verify = 1;
    create_client(&tls);
  }

  RespCtx          ctx1{};
  std::string      u1    = url("/hello");
  xHttpRequestConf conf1 = {};
  conf1.url              = u1.c_str();
  conf1.on_data          = on_data_collect;
  conf1.on_done          = on_resp;
  xErrno err             = xHttpClientGet(client, &conf1, &ctx1);
  ASSERT_EQ(err, xErrno_Ok);
  run_until(client_loop, ctx1.done, 5000);
  ASSERT_TRUE(ctx1.done.load());
  EXPECT_EQ(ctx1.curl_code, 0);
  EXPECT_EQ(ctx1.status_code, 200);

  /* Reset to defaults (verify enabled) → self-signed should fail */
  create_client(nullptr);

  RespCtx          ctx2{};
  std::string      u2    = url("/hello");
  xHttpRequestConf conf2 = {};
  conf2.url              = u2.c_str();
  conf2.on_data          = on_data_collect;
  conf2.on_done          = on_resp;
  err                    = xHttpClientGet(client, &conf2, &ctx2);
  ASSERT_EQ(err, xErrno_Ok);
  run_until(client_loop, ctx2.done, 5000);
  ASSERT_TRUE(ctx2.done.load());
  EXPECT_NE(ctx2.curl_code, 0);
  EXPECT_EQ(ctx2.status_code, 0);
}

#else /* No TLS backend */

TEST(HttpsIntegration, SkippedNoTlsBackend) {
  GTEST_SKIP() << "No TLS backend available, HTTPS tests skipped";
}

#endif /* X_HAS_OPENSSL || X_HAS_MBEDTLS */
