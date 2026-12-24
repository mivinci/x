/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifdef X_HAS_HTTP3

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <set>
#include <string>

#include <gtest/gtest.h>

#include <x/http/client.h>
#include <x/http/client_pool.h>
#include <x/http/server_private.h>
#include <x/http/server_test_helper.h>
#include <x/quic/quic.h>
#include <x/quic/test_cert.h>

namespace {

constexpr int request_timeout_ms = 10000;

// Vary the bytes across block boundaries so misplaced chunks are detectable.
std::string payload(size_t size, unsigned seed) {
  std::string bytes(size, '\0');
  for (size_t i = 0; i < bytes.size(); ++i)
    bytes[i] = static_cast<char>((i + i / 4096 + i / 1048576 + seed) % 251);
  return bytes;
}

void expect_bytes(const std::string &actual, const std::string &expected) {
  ASSERT_EQ(actual.size(), expected.size());
  auto mismatch = std::mismatch(actual.begin(), actual.end(), expected.begin());
  EXPECT_TRUE(mismatch.first == actual.end())
    << "First differing byte at offset " << mismatch.first - actual.begin();
}

struct Endpoint {
  int              hits      = 0;
  int              completed = 0;
  std::atomic<int> closed{0};
  xHttpConn_      *connection = nullptr;
  int64_t          stream_id  = -1;
  xHttpVersion     version    = xHttpVersion_Default;
  std::string      method;
  std::string      headers;
  std::string      upload;
  std::string      reply;
  std::string      location;
  bool             echo   = false;
  xHttpCtx        *writer = nullptr;

  void expect_request(const char *verb, xHttpVersion protocol = xHttpVersion_H3) const {
    EXPECT_EQ(hits, 1);
    EXPECT_EQ(completed, 1);
    EXPECT_EQ(method, verb);
    EXPECT_EQ(version, protocol);
  }
};

struct Response {
  int               responses = 0;
  int               reads     = 0;
  std::atomic<int>  completions{0};
  std::atomic<bool> paused{false};
  std::string       chunk;
  std::string       body;
  long              status  = 0;
  int               error   = -1;
  xHttpVersion      version = xHttpVersion_Default;

  static int collect(const char *data, size_t len, void *arg) {
    auto &r = *static_cast<Response *>(arg);
    EXPECT_EQ(r.responses, 1);
    EXPECT_EQ(r.completions.load(), 0);
    r.body.append(data, len);
    return 0;
  }

  static int pause_first(const char *data, size_t len, void *arg) {
    auto &r = *static_cast<Response *>(arg);
    if (!r.paused) {
      EXPECT_EQ(r.responses, 1);
      EXPECT_EQ(r.completions.load(), 0);
      r.chunk.assign(data, len);
      r.paused = true;
      return 1;
    }
    if (r.body.empty()) EXPECT_EQ(std::string(data, len), r.chunk);
    return collect(data, len, arg);
  }
};

struct HttpClientH3Test : HttpServerTest {
  quic_test::Certificate certificate;
  xHttpClient            client = nullptr;
  std::string            origin;
  // Keep callback arguments and borrowed bytes alive through teardown on assertion failure.
  Endpoint    source, target, warm;
  Response    response, other;
  std::string upload;

  void SetUp() override {
    start(xHttpServerListenHttp3, 0);
  }

  xTlsConf server_tls() {
    xTlsConf tls    = {};
    tls.cert        = certificate.cert;
    tls.key         = certificate.key;
    tls.skip_verify = 1; // The server accepts clients without a certificate.
    return tls;
  }

  void start(decltype(&xHttpServerListenHttp3) listen, size_t limit) {
    ASSERT_NO_FATAL_FAILURE(HttpServerTest::SetUp());
    ASSERT_TRUE(xHttpClientSupportsHttp3());
    ASSERT_TRUE(certificate.create());
    auto tls = server_tls();
    ASSERT_EQ(listen(server, "127.0.0.1", 0, &tls), xErrno_Ok);
    port = xHttpServerPort(server);
    ASSERT_NE(port, 0);
    origin = "https://127.0.0.1:" + std::to_string(port);
    create_client(limit);
  }

  void create_client(size_t limit) {
    xTlsConf trust                  = {};
    trust.ca                        = certificate.cert;
    xHttpClientConf conf            = {};
    conf.tls                        = &trust;
    conf.no_proxy                   = "*";
    conf.follow_location            = 1;
    conf.timeout_ms                 = request_timeout_ms;
    conf.max_connections            = limit;
    conf.max_connections_per_origin = limit;
    client                          = xHttpClientCreate(&conf);
    ASSERT_NE(client, nullptr);
  }

  void TearDown() override {
    xHttpClientDestroy(client);
    HttpServerTest::TearDown();
  }

  void serve(const char *path, Endpoint &endpoint, xHttpMux routes = nullptr) {
    xHttpRouteConf route = {};
    route.pattern        = path;
    route.arg            = &endpoint;
    route.on_request     = [](xHttpCtx *ctx, void *arg) {
      auto &e      = *static_cast<Endpoint *>(arg);
      auto *stream = static_cast<xHttpStream_ *>(ctx->internal_);
      ++e.hits;
      e.connection = stream->conn;
      e.stream_id  = stream->stream_id;
      e.method     = ctx->method;
      e.headers.assign(ctx->headers, ctx->headers_len);
      e.version = ctx->http_version;
      if (e.echo) e.writer = ctx;
      return 0;
    };
    route.on_data = [](const char *data, size_t len, void *arg) {
      auto &e = *static_cast<Endpoint *>(arg);
      e.upload.append(data, len);
      if (e.writer) EXPECT_EQ(xHttpCtxWrite(e.writer, data, len), xErrno_Ok);
      return 0;
    };
    route.on_done = [](xHttpCtx *ctx, void *arg) {
      auto &e = *static_cast<Endpoint *>(arg);
      ++e.completed;
      if (e.echo && !e.upload.empty()) {
        EXPECT_EQ(xHttpCtxEndStream(ctx), xErrno_Ok);
        return;
      }
      if (!e.location.empty()) {
        xHttpCtxSetStatus(ctx, 307);
        EXPECT_EQ(xHttpCtxSetHeader(ctx, "Location", e.location.c_str()), xErrno_Ok);
      }
      EXPECT_EQ(xHttpCtxSend(ctx, e.reply.data(), e.reply.size()), xErrno_Ok);
    };
    route.on_close = [](xHttpCtx *, void *arg) {
      auto &e  = *static_cast<Endpoint *>(arg);
      e.writer = nullptr;
      ++e.closed;
    };
    ASSERT_EQ(xHttpMuxHandle(routes ? routes : mux, &route), xErrno_Ok);
  }

  xHttpRequestConf request(const std::string &url) {
    xHttpRequestConf conf = {};
    conf.url              = url.c_str();
    conf.http_version     = xHttpVersion_H3Only;
    conf.on_response      = [](xHttpCtx *ctx, void *arg) {
      auto &r = *static_cast<Response *>(arg);
      EXPECT_EQ(++r.responses, 1);
      r.version = ctx->http_version;
      r.status  = ctx->status_code;
      return 0;
    };
    conf.on_data = Response::collect;
    conf.on_done = [](xHttpCtx *ctx, void *arg) {
      auto &r = *static_cast<Response *>(arg);
      EXPECT_EQ(r.responses, 1);
      EXPECT_EQ(++r.completions, 1);
      EXPECT_EQ(ctx->http_version, r.version);
      r.error = ctx->curl_code;
    };
    return conf;
  }

  void expect_success(Response &r, const std::string &bytes,
                      xHttpVersion protocol = xHttpVersion_H3) {
    run_until_count(loop, r.completions, 1, request_timeout_ms + 1000);
    ASSERT_EQ(r.completions.load(), 1);
    ASSERT_EQ(r.error, xHttpClientError_Ok);
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.version, protocol);
    expect_bytes(r.body, bytes);
  }

  void start_paused() {
    source.reply = payload(256 * 1024 + 37, 1);
    serve("/slow", source);
    auto url     = origin + "/slow";
    auto conf    = request(url);
    conf.on_data = Response::pause_first;
    ASSERT_EQ(xHttpClientGet(client, &conf, &response), xErrno_Ok);
    run_until(loop, response.paused);
    ASSERT_TRUE(response.paused) << "Transfer result " << response.error;
    ASSERT_FALSE(response.chunk.empty());
    EXPECT_EQ(response.version, xHttpVersion_H3);
    EXPECT_EQ(response.status, 200);
    ASSERT_EQ(response.completions.load(), 0);
    ASSERT_EQ(source.closed.load(), 0);
    source.expect_request("GET");
    EXPECT_EQ(source.stream_id, 0);
  }

  void get_sibling() {
    serve("/fast", target);
    auto url  = origin + "/fast";
    auto conf = request(url);
    ASSERT_EQ(xHttpClientGet(client, &conf, &other), xErrno_Ok);
    expect_success(other, target.reply);
    target.expect_request("GET");
    EXPECT_EQ(target.connection, source.connection);
    EXPECT_GT(target.stream_id, source.stream_id);
  }

  void get_over_tcp(const std::string &base) {
    warm.reply = "tcp";
    serve("/warm", warm);
    auto url          = base + "/warm";
    auto conf         = request(url);
    conf.http_version = xHttpVersion_H1;
    ASSERT_EQ(xHttpClientGet(client, &conf, &other), xErrno_Ok);
    expect_success(other, warm.reply, xHttpVersion_H1);
    warm.expect_request("GET", xHttpVersion_H1);
  }
};

struct HttpClientH3PortsTest : HttpClientH3Test {
  struct Exchange {
    Endpoint route;
    Response result;
  };
  struct Peer {
    xHttpMux    routes = nullptr;
    std::string base;
    Exchange    held, sibling, next;
  } peers[2];
  xHttpServer        second = nullptr;
  std::set<uint64_t> released;

  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(HttpClientH3Test::SetUp());
    peers[0].routes = mux;
    peers[0].base   = origin;
    peers[1].routes = xHttpMuxCreate();
    ASSERT_NE(peers[1].routes, nullptr);
    xHttpServerConf conf = {};
    conf.resolve         = xHttpMuxResolve;
    conf.router          = peers[1].routes;
    second               = xHttpServerCreate(&conf);
    ASSERT_NE(second, nullptr);
    auto tls = server_tls();
    ASSERT_EQ(xHttpServerListenHttp3(second, "127.0.0.1", 0, &tls), xErrno_Ok);
    auto second_port = xHttpServerPort(second);
    ASSERT_NE(second_port, 0);
    ASSERT_NE(second_port, port);
    peers[1].base = "https://127.0.0.1:" + std::to_string(second_port);

    xHttpPoolHooks hooks = {};
    hooks.arg            = &released;
    hooks.release        = [](void *arg, uint64_t key) {
      EXPECT_TRUE(static_cast<std::set<uint64_t> *>(arg)->insert(key).second);
    };
    xHttpClientSetPoolHooks(client, &hooks);
  }

  void TearDown() override {
    xHttpServerDestroy(second);
    xHttpMuxDestroy(peers[1].routes);
    HttpClientH3Test::TearDown();
  }

  void submit(Peer &peer, const char *path, Exchange &exchange, bool pause = false) {
    auto url             = peer.base + path;
    exchange.route.reply = url;
    auto conf            = request(url);
    if (pause) {
      exchange.route.reply += payload(256 * 1024, peer.routes == mux ? 1 : 2);
      conf.on_data = Response::pause_first;
    }
    ASSERT_NO_FATAL_FAILURE(serve(path, exchange.route, peer.routes));
    ASSERT_EQ(xHttpClientGet(client, &conf, &exchange.result), xErrno_Ok);
  }

  void finish(Exchange &exchange) {
    ASSERT_NO_FATAL_FAILURE(expect_success(exchange.result, exchange.route.reply));
    exchange.route.expect_request("GET");
    run_until_count(loop, exchange.route.closed, 1, 3000);
    ASSERT_EQ(exchange.route.closed.load(), 1);
  }
};

TEST_F(HttpClientH3PortsTest, ReusesBothDestinationsDuringAndAfterPausedTransfers) {
  // Pin the second destination while the first still needs receive credit.
  for (auto &peer : peers) {
    ASSERT_NO_FATAL_FAILURE(submit(peer, "/held", peer.held, true));
    run_until(loop, peer.held.result.paused);
    ASSERT_TRUE(peer.held.result.paused) << peer.base;
    EXPECT_EQ(peer.held.route.stream_id, 0);
  }
  ASSERT_NE(peers[0].held.route.connection, peers[1].held.route.connection);
  for (auto &peer : peers)
    ASSERT_NO_FATAL_FAILURE(submit(peer, "/sibling", peer.sibling));
  for (auto &peer : peers) {
    ASSERT_NO_FATAL_FAILURE(finish(peer.sibling));
    EXPECT_EQ(peer.sibling.route.connection, peer.held.route.connection);
    EXPECT_GT(peer.sibling.route.stream_id, peer.held.route.stream_id);
    EXPECT_EQ(peer.held.result.completions.load(), 0);
    EXPECT_EQ(peer.held.route.closed.load(), 0);
  }
  for (auto &peer : peers)
    ASSERT_EQ(xHttpClientResume(client, &peer.held.result), xErrno_Ok);
  for (auto &peer : peers)
    ASSERT_NO_FATAL_FAILURE(finish(peer.held));
  for (auto &peer : peers) {
    ASSERT_NO_FATAL_FAILURE(submit(peer, "/next", peer.next));
    ASSERT_NO_FATAL_FAILURE(finish(peer.next));
    EXPECT_EQ(peer.next.route.connection, peer.held.route.connection);
    EXPECT_GT(peer.next.route.stream_id, peer.sibling.route.stream_id);
  }
  EXPECT_TRUE(released.empty());
  xHttpClientDestroy(client);
  client = nullptr;
  EXPECT_EQ(released.size(), 2u);

  // Both servers must receive CONNECTION_CLOSE before their own teardown.
  for (auto listener : {server, second}) {
    auto *peer = static_cast<xHttpServer_ *>(listener);
    for (int i = 0; i < 200 && peer->conns; ++i)
      run_for(loop, 5);
    EXPECT_EQ(peer->conns, nullptr);
  }
}

// The HTTP server's TCP listener is IPv4-only. Serve one GET directly on IPv6 QUIC.
struct HttpClientH3IPv6Test : HttpClientH3Test {
  xQuicEndpoint endpoint = nullptr;
  xQuicConn     conn     = nullptr;
  xQuicStream   control  = nullptr;
  xQuicStream   stream   = nullptr;

  void SetUp() override {
    addrinfo hints = {}, *addresses = nullptr;
    hints.ai_socktype = SOCK_DGRAM;
    int rc            = getaddrinfo("localhost", nullptr, &hints, &addresses);
    if (rc == EAI_NONAME) GTEST_SKIP() << "localhost does not resolve";
    ASSERT_EQ(rc, 0) << gai_strerror(rc);
    int error = EADDRNOTAVAIL;
    for (auto *addr = addresses; addr; addr = addr->ai_next) {
      if (addr->ai_family != AF_INET6) continue;
      auto *ip = reinterpret_cast<const sockaddr_in6 *>(addr->ai_addr);
      if (!IN6_IS_ADDR_LOOPBACK(&ip->sin6_addr)) continue;
      int fd = socket(AF_INET6, SOCK_DGRAM, 0);
      error  = (fd >= 0 && bind(fd, addr->ai_addr, addr->ai_addrlen) == 0) ? 0 : errno;
      if (fd >= 0) close(fd);
      break;
    }
    freeaddrinfo(addresses);
    if (error == EAFNOSUPPORT || error == EPROTONOSUPPORT || error == EADDRNOTAVAIL)
      GTEST_SKIP() << "localhost requires a usable ::1 address";
    ASSERT_EQ(error, 0);

    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    ASSERT_TRUE(certificate.create());
    const char *alpn[] = {"h3", nullptr};
    xTlsConf    tls    = {};
    tls.alpn           = alpn;
    tls.cert           = certificate.cert;
    tls.key            = certificate.key;
    ASSERT_EQ(xQuicEndpointBind("::1", 0, xQuicRole_Server, &tls, nullptr, &endpoint), xErrno_Ok);
    xQuicEndpointSetNotify(endpoint, respond, this);
    origin = "https://localhost:" + std::to_string(xQuicEndpointPort(endpoint));
    create_client(0);
  }

  void TearDown() override {
    xQuicStreamDestroy(stream);
    xQuicStreamDestroy(control);
    xQuicConnDestroy(conn);
    xQuicEndpointDestroy(endpoint);
    HttpClientH3Test::TearDown();
  }

  static void respond(void *arg, unsigned) {
    auto  &s = *static_cast<HttpClientH3IPv6Test *>(arg);
    size_t n = 0;
    if (!s.conn) {
      ASSERT_EQ(xQuicEndpointAccept(s.endpoint, &s.conn), xErrno_Ok);
      ASSERT_STREQ(xQuicConnAlpn(s.conn), "h3");
      xQuicEndpointSetNotify(s.endpoint, nullptr, nullptr);
      ASSERT_EQ(xQuicConnOpen(s.conn, xQuicDirection_Uni, &s.control), xErrno_Ok);
      ASSERT_EQ(xQuicStreamWrite(s.control, "\x00\x04\x00", 3, &n), xErrno_Ok); // SETTINGS
      ASSERT_EQ(n, 3u);
      xQuicConnSetNotify(s.conn, respond, arg);
    }
    auto rc = xQuicConnAccept(s.conn, xQuicDirection_Bidi, &s.stream);
    if (rc == xErrno_Again) return;
    ASSERT_EQ(rc, xErrno_Ok);
    xQuicConnSetNotify(s.conn, nullptr, nullptr);
    // Static QPACK :status 200 followed by DATA "ok".
    ASSERT_EQ(xQuicStreamWrite(s.stream, "\x01\x03\x00\x00\xd9\x00\x02ok", 9, &n), xErrno_Ok);
    ASSERT_EQ(n, 9u);
    ASSERT_EQ(xQuicStreamFinish(s.stream), xErrno_Ok);
  }

  void get_localhost(xHttpVersion version) {
    auto conf         = request(origin);
    conf.http_version = version;
    conf.timeout_ms   = 2500;
    ASSERT_EQ(xHttpClientGet(client, &conf, &response), xErrno_Ok);
    expect_success(response, "ok");
    EXPECT_EQ(xQuicStreamId(stream), 0);
  }
};

TEST_F(HttpClientH3IPv6Test, StrictReachesIPv6OnlyLocalhost) {
  get_localhost(xHttpVersion_H3Only);
}

TEST_F(HttpClientH3IPv6Test, PreferredReachesIPv6OnlyLocalhost) {
  get_localhost(xHttpVersion_H3);
}

struct HttpClientH3FallbackTest : HttpClientH3Test {
  int      udp   = -1;
  int      slots = 0;
  Response strict;

  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(start(xHttpServerListenTls, 1));
    // A silent bound UDP socket avoids an immediate ICMP refusal.
    udp = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(udp, 0);
    sockaddr_in address     = {};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port        = htons(port);
    ASSERT_EQ(bind(udp, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);

    // Observe the pool's own budget decisions. Always grant the requested slot.
    xHttpPoolHooks hooks = {};
    hooks.arg            = &slots;
    hooks.acquire        = [](void *arg, uint64_t, int) {
      auto &active = *static_cast<int *>(arg);
      EXPECT_EQ(++active, 1);
      return 1;
    };
    hooks.release = [](void *arg, uint64_t) {
      auto &active = *static_cast<int *>(arg);
      EXPECT_EQ(--active, 0);
    };
    xHttpClientSetPoolHooks(client, &hooks);
  }

  void TearDown() override {
    HttpClientH3Test::TearDown();
    if (udp >= 0) close(udp);
  }

  int drain_udp() {
    int  packets = 0;
    char byte;
    while (recv(udp, &byte, 1, MSG_DONTWAIT) > 0)
      ++packets;
    return packets;
  }
};

TEST_F(HttpClientH3FallbackTest, OneSlotFallsBackToH2AndReusesItOnlyWhenAllowed) {
  source.reply = "fallback";
  target.reply = "reused";
  serve("/first", source);
  serve("/next", target);
  serve("/strict", warm);

  auto url          = origin + "/first";
  auto conf         = request(url);
  conf.http_version = xHttpVersion_H3;
  ASSERT_EQ(xHttpClientGet(client, &conf, &response), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(expect_success(response, source.reply, xHttpVersion_H2));
  EXPECT_GT(drain_udp(), 0);
  EXPECT_EQ(slots, 1);

  url      = origin + "/next";
  conf.url = url.c_str();
  ASSERT_EQ(xHttpClientGet(client, &conf, &other), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(expect_success(other, target.reply, xHttpVersion_H2));
  EXPECT_EQ(target.connection, source.connection);
  EXPECT_GT(target.stream_id, source.stream_id);
  EXPECT_EQ(drain_udp(), 0);

  // Strict H3 must reclaim the slot and attempt QUIC without reading the upload.
  url               = origin + "/strict";
  conf.url          = url.c_str();
  conf.http_version = xHttpVersion_H3Only;
  conf.timeout_ms   = 600;
  conf.on_read      = [](char *, size_t, void *arg) -> size_t {
    ++static_cast<Response *>(arg)->reads;
    return 0;
  };
  ASSERT_EQ(xHttpClientPost(client, &conf, &strict), xErrno_Ok);
  run_until_count(loop, strict.completions, 1, 3000);
  ASSERT_EQ(strict.completions.load(), 1);
  EXPECT_GT(drain_udp(), 0);
  EXPECT_EQ(strict.error, xHttpClientError_Timeout);
  EXPECT_EQ(strict.version, xHttpVersion_Default);
  EXPECT_EQ(strict.status, 0);
  EXPECT_TRUE(strict.body.empty());
  EXPECT_EQ(strict.reads, 0);
  EXPECT_EQ(warm.hits, 0);
  EXPECT_EQ(slots, 0);
  source.expect_request("GET", xHttpVersion_H2);
  target.expect_request("GET", xHttpVersion_H2);
}

TEST_F(HttpClientH3Test, DuplexEchoesBinaryBytesAcrossStreamWindows) {
  source.echo = true;
  serve("/echo", source);
  upload      = payload(256 * 1024 + 37, 0);
  auto url    = origin + "/echo";
  auto conf   = request(url);
  conf.method = xHttpMethod_POST;
  ASSERT_EQ(xHttpClientDoBytes(client, &conf, upload.data(), upload.size(), &response), xErrno_Ok);
  expect_success(response, upload);
  source.expect_request("POST");
  expect_bytes(source.upload, upload);
}

TEST_F(HttpClientH3Test, EmptyPostFinishesWithEmptyResponse) {
  serve("/empty", source);
  auto url    = origin + "/empty";
  auto conf   = request(url);
  conf.method = xHttpMethod_POST;
  ASSERT_EQ(xHttpClientDoBytes(client, &conf, nullptr, 0, &response), xErrno_Ok);
  expect_success(response, "");
  source.expect_request("POST");
  EXPECT_TRUE(source.upload.empty());
  EXPECT_NE(source.headers.find("content-length: 0\r\n"), std::string::npos);
}

TEST_F(HttpClientH3Test, DuplexResponseArrivesWhileUploadIsPaused) {
  source.echo = true;
  serve("/echo", source);
  auto url     = origin + "/echo";
  auto conf    = request(url);
  conf.on_data = Response::pause_first;
  conf.on_read = [](char *dst, size_t len, void *arg) -> size_t {
    auto &r = *static_cast<Response *>(arg);
    if (!len) return X_HTTP_READ_ABORT;
    switch (++r.reads) {
    case 1:
      *dst = 'a';
      return 1;
    case 2:
      return X_HTTP_READ_PAUSE;
    case 3:
      *dst = '\0';
      return 1;
    default:
      return 0;
    }
  };
  ASSERT_EQ(xHttpClientPost(client, &conf, &response), xErrno_Ok);
  run_until(loop, response.paused);
  ASSERT_TRUE(response.paused) << "Transfer result " << response.error;
  ASSERT_EQ(response.chunk, "a");
  EXPECT_EQ(source.completed, 0);
  ASSERT_EQ(xHttpClientResume(client, &response), xErrno_Ok);
  EXPECT_EQ(response.reads, 2);
  EXPECT_EQ(response.body, "a");
  ASSERT_EQ(xHttpClientResumeUpload(client, &response), xErrno_Ok);
  expect_success(response, std::string("a\0", 2));
  source.expect_request("POST");
  EXPECT_EQ(source.upload, std::string("a\0", 2));
  EXPECT_EQ(response.reads, 4);
}

TEST_F(HttpClientH3Test, EarlyRejectionStopsKnownLengthUploadAndKeepsSiblingUsable) {
  xHttpRouteConf route = {};
  route.pattern        = "/reject";
  route.arg            = &source;
  route.on_request     = [](xHttpCtx *ctx, void *arg) {
    auto &endpoint      = *static_cast<Endpoint *>(arg);
    auto *stream        = static_cast<xHttpStream_ *>(ctx->internal_);
    endpoint.connection = stream->conn;
    endpoint.stream_id  = stream->stream_id;
    xHttpCtxSetStatus(ctx, 413);
    EXPECT_EQ(xHttpCtxSend(ctx, "denied", 6), xErrno_Ok);
    return -1;
  };
  ASSERT_EQ(xHttpMuxHandle(mux, &route), xErrno_Ok);
  auto url            = origin + "/reject";
  auto conf           = request(url);
  conf.content_length = 128 * 1024;
  conf.on_data        = Response::pause_first;
  conf.on_read        = [](char *dst, size_t len, void *arg) -> size_t {
    auto &r = *static_cast<Response *>(arg);
    if (++r.reads != 1) return X_HTTP_READ_PAUSE;
    std::memset(dst, 'a', len);
    return len;
  };
  ASSERT_EQ(xHttpClientPost(client, &conf, &response), xErrno_Ok);
  run_until(loop, response.paused);
  ASSERT_TRUE(response.paused) << "Transfer result " << response.error;
  ASSERT_EQ(response.status, 413);
  ASSERT_EQ(response.reads, 2);
  // A late producer wake must preserve the paused error body.
  EXPECT_EQ(xHttpClientResumeUpload(client, &response), xErrno_Ok);
  ASSERT_EQ(xHttpClientResume(client, &response), xErrno_Ok);
  run_until_count(loop, response.completions, 1, request_timeout_ms + 1000);
  EXPECT_EQ(response.error, xHttpClientError_Ok);
  EXPECT_EQ(response.body, "denied");
  get_sibling();
  EXPECT_EQ(response.reads, 2);
  EXPECT_EQ(response.completions.load(), 1);
}

TEST_F(HttpClientH3Test, PausedResponseReplaysAfterSiblingCrossesStreamWindow) {
  // Exceed the 4.5 MiB connection window while stream zero withholds its credit.
  target.reply = payload(5 * 1024 * 1024 + 37, 73);
  ASSERT_NO_FATAL_FAILURE(start_paused());
  ASSERT_NO_FATAL_FAILURE(get_sibling());
  ASSERT_EQ(response.completions.load(), 0);
  EXPECT_TRUE(response.body.empty());
  EXPECT_EQ(source.closed.load(), 0);
  ASSERT_EQ(xHttpClientResume(client, &response), xErrno_Ok);
  expect_success(response, source.reply);
  EXPECT_EQ(other.completions.load(), 1);
}

TEST_F(HttpClientH3Test, CancelPausedResponseClosesStreamBeforeNextRequest) {
  ASSERT_NO_FATAL_FAILURE(start_paused());
  ASSERT_EQ(xHttpClientCancel(client, &response), xErrno_Ok);
  ASSERT_EQ(response.completions.load(), 1);
  EXPECT_EQ(response.error, xHttpClientError_Aborted);
  EXPECT_EQ(xHttpClientResume(client, &response), xErrno_Unknown);
  EXPECT_EQ(xHttpClientCancel(client, &response), xErrno_Unknown);
  run_until_count(loop, source.closed, 1, 5000);
  ASSERT_EQ(source.closed.load(), 1);
  target.reply = "after cancel";
  ASSERT_NO_FATAL_FAILURE(get_sibling());
  EXPECT_TRUE(response.body.empty());
  EXPECT_EQ(response.completions.load(), 1);
}

TEST_F(HttpClientH3Test, StrictRedirectReplaysBytesOnH3WithWarmTcpConnection) {
  ASSERT_NO_FATAL_FAILURE(get_over_tcp(origin));

  source.location = "/target";
  source.reply    = "discard this redirect body";
  target.echo     = true;
  serve("/redirect", source);
  serve("/target", target);
  upload.assign("post\0bytes", 10);
  auto url    = origin + "/redirect";
  auto conf   = request(url);
  conf.method = xHttpMethod_POST;
  ASSERT_EQ(xHttpClientDoBytes(client, &conf, upload.data(), upload.size(), &response), xErrno_Ok);
  expect_success(response, upload);
  source.expect_request("POST");
  target.expect_request("POST");
  EXPECT_EQ(source.upload, upload);
  EXPECT_EQ(target.upload, upload);
  EXPECT_EQ(target.connection, source.connection);
  EXPECT_GT(target.stream_id, source.stream_id);
}

TEST_F(HttpClientH3Test, StrictRedirectRejectsPlaintextBeforeTargetReceivesHeaders) {
  ASSERT_EQ(xHttpServerListen(server, "127.0.0.1", 0), xErrno_Ok);
  const auto plain_port = xHttpServerPort(server);
  ASSERT_NE(plain_port, 0);
  ASSERT_NE(plain_port, port);
  const auto plain = "http://127.0.0.1:" + std::to_string(plain_port);
  source.location  = plain + "/target";
  source.reply     = "discard this redirect body";
  serve("/redirect", source);
  serve("/target", target);
  auto url  = origin + "/redirect";
  auto conf = request(url);
  ASSERT_EQ(xHttpClientGet(client, &conf, &response), xErrno_Ok);
  run_until_count(loop, response.completions, 1, request_timeout_ms + 1000);
  ASSERT_EQ(response.completions.load(), 1);
  source.expect_request("GET");
  EXPECT_EQ(response.error, xHttpClientError_Unsupported);
  EXPECT_TRUE(response.body.empty());
  // Drive the loop through a successful request to the same plaintext listener.
  get_over_tcp(plain);
  EXPECT_EQ(target.hits, 0);
}

} // namespace

#endif // X_HAS_HTTP3
