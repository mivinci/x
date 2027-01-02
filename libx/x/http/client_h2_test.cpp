/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <arpa/inet.h>
#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <initializer_list>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <xpp/test.h>
#include <nghttp2/nghttp2.h>

#include <x/base/base64.h>
#include <x/base/test_helper.h>
#include <x/http/client.h>
#include <x/net/tcp.h>

namespace {

constexpr char post_body[] = "post bytes";

int wait_for_count(std::atomic<int> &count, int target) {
  run_until_count(xEventLoopCurrent(), count, target, 3000);
  return count.load();
}

nghttp2_nv field(const char *name, const char *value) {
  return {reinterpret_cast<uint8_t *>(const_cast<char *>(name)),
          reinterpret_cast<uint8_t *>(const_cast<char *>(value)), std::strlen(name),
          std::strlen(value), NGHTTP2_NV_FLAG_NONE};
}

// The same socket can start with the H2 preface or one HTTP/1.1 Upgrade offer.
struct Peer {
  struct Request {
    std::string method, path, body;
    std::string response;
    size_t      sent       = 0;
    bool        end_stream = true;
  };

  xTcpConn                   tcp     = nullptr;
  nghttp2_session           *session = nullptr;
  std::map<int32_t, Request> streams;
  std::atomic<int>           requests{0};
  std::atomic<int>           resets{0};
  nghttp2_rst_stream         reset = {};
  std::atomic<bool>          pong{false};

  std::string          offer, pending;
  std::vector<uint8_t> settings;

  void flush() {
    // Send the 101 and the first H2 frames together to exercise the parser handoff.
    while (session) {
      const uint8_t *data;
      ssize_t        n = nghttp2_session_mem_send(session, &data);
      ASSERT_GE(n, 0);
      if (!n) break;
      pending.append(reinterpret_cast<const char *>(data), static_cast<size_t>(n));
    }
    if (!pending.empty()) {
      ssize_t n = xTcpConnSend(tcp, pending.data(), pending.size());
      if (n > 0)
        pending.erase(0, static_cast<size_t>(n));
      else
        ASSERT_TRUE(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR));
    }
    int mask = pending.empty() ? xEvent_Read : xEvent_Read | xEvent_Write;
    ASSERT_EQ(xSocketSetMask(xTcpConnSocket(tcp), mask), xErrno_Ok);
  }

  static void ready(xSocket sock, xEventMask mask, void *arg) {
    auto &peer = *static_cast<Peer *>(arg);
    if (mask & xEvent_Read) {
      uint8_t buf[4096];
      ssize_t n = xTcpConnRecv(peer.tcp, buf, sizeof(buf));
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
      if (n <= 0) {
        EXPECT_EQ(n, 0);
        EXPECT_EQ(xSocketSetMask(sock, 0), xErrno_Ok);
        return;
      }
      if (peer.session) {
        ASSERT_EQ(nghttp2_session_mem_recv(peer.session, buf, static_cast<size_t>(n)), n);
      } else {
        ASSERT_LE(peer.offer.size() + static_cast<size_t>(n), sizeof(buf));
        peer.offer.append(reinterpret_cast<const char *>(buf), static_cast<size_t>(n));
        size_t end = peer.offer.find("\r\n\r\n");
        if (end != std::string::npos && peer.offer.size() >= end + 4 + sizeof(post_body) - 1)
          ++peer.requests;
      }
    }
    peer.flush();
  }

  void start(xTcpConn conn, bool upgrade) {
    tcp = conn;
    ASSERT_EQ(xSocketSetCallback(xTcpConnSocket(tcp), ready, this), xErrno_Ok);
    if (upgrade) return;
    ASSERT_NO_FATAL_FAILURE(start_h2());
    flush();
  }

  void start_h2() {
    nghttp2_session_callbacks *callbacks = nullptr;
    ASSERT_EQ(nghttp2_session_callbacks_new(&callbacks), 0);
    nghttp2_session_callbacks_set_on_header_callback(
      callbacks, [](nghttp2_session *, const nghttp2_frame *frame, const uint8_t *name, size_t nlen,
                    const uint8_t *value, size_t vlen, uint8_t, void *arg) {
        auto       &request = static_cast<Peer *>(arg)->streams[frame->hd.stream_id];
        const char *text    = reinterpret_cast<const char *>(value);
        if (nlen == 5 && !std::memcmp(name, ":path", 5)) request.path.assign(text, vlen);
        if (nlen == 7 && !std::memcmp(name, ":method", 7)) request.method.assign(text, vlen);
        return 0;
      });
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(
      callbacks,
      [](nghttp2_session *, uint8_t, int32_t id, const uint8_t *data, size_t len, void *arg) {
        static_cast<Peer *>(arg)->streams[id].body.append(reinterpret_cast<const char *>(data),
                                                          len);
        return 0;
      });
    nghttp2_session_callbacks_set_on_frame_recv_callback(
      callbacks, [](nghttp2_session *, const nghttp2_frame *frame, void *arg) {
        auto &peer = *static_cast<Peer *>(arg);
        if ((frame->hd.type == NGHTTP2_HEADERS || frame->hd.type == NGHTTP2_DATA) &&
            (frame->hd.flags & NGHTTP2_FLAG_END_STREAM))
          ++peer.requests;
        if (frame->hd.type == NGHTTP2_PING && (frame->hd.flags & NGHTTP2_FLAG_ACK))
          peer.pong = true;
        if (frame->hd.type == NGHTTP2_RST_STREAM) {
          peer.reset = frame->rst_stream;
          ++peer.resets;
        }
        return 0;
      });
    int rc = nghttp2_session_server_new(&session, callbacks, this);
    nghttp2_session_callbacks_del(callbacks);
    ASSERT_EQ(rc, 0);
    if (!settings.empty()) {
      ASSERT_EQ(nghttp2_session_upgrade2(session, settings.data(), settings.size(), 0, nullptr), 0);
      pending = "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: h2c\r\n\r\n";
    }
    ASSERT_EQ(nghttp2_submit_settings(session, NGHTTP2_FLAG_NONE, nullptr, 0), 0);
  }

  void limit_streams(uint32_t limit) {
    nghttp2_settings_entry setting = {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, limit};
    ASSERT_EQ(nghttp2_submit_settings(session, NGHTTP2_FLAG_NONE, &setting, 1), 0);
    flush();
  }

  void refuse(int32_t id) {
    ASSERT_EQ(nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE, id, NGHTTP2_REFUSED_STREAM), 0);
    flush();
  }

  void headers(int32_t id, std::initializer_list<nghttp2_nv> fields, bool end_stream = true) {
    uint8_t flags = end_stream ? NGHTTP2_FLAG_END_STREAM : NGHTTP2_FLAG_NONE;
    ASSERT_EQ(
      nghttp2_submit_headers(session, flags, id, nullptr, fields.begin(), fields.size(), nullptr),
      0);
    flush();
  }

  void reply(int32_t id, const char *status, nghttp2_data_provider *body = nullptr) {
    auto code = field(":status", status);
    ASSERT_EQ(nghttp2_submit_response(session, id, &code, 1, body), 0);
    flush();
  }

  void reply_data(int32_t id, std::string data, bool end_stream = true) {
    auto &stream               = streams.at(id);
    stream.response            = std::move(data);
    stream.end_stream          = end_stream;
    nghttp2_data_provider body = {};
    body.source.ptr            = &stream;
    body.read_callback = [](nghttp2_session *, int32_t, uint8_t *buf, size_t len, uint32_t *flags,
                            nghttp2_data_source *source, void *) -> ssize_t {
      auto  &s = *static_cast<Request *>(source->ptr);
      size_t n = std::min(len, s.response.size() - s.sent);
      std::memcpy(buf, s.response.data() + s.sent, n);
      s.sent += n;
      if (s.sent == s.response.size()) {
        *flags = NGHTTP2_DATA_FLAG_EOF;
        if (!s.end_stream) *flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;
      }
      return static_cast<ssize_t>(n);
    };
    reply(id, "200", &body);
  }
};

struct Result {
  std::atomic<int>  done{0};
  std::atomic<bool> paused{false};
  int               responses = 0;
  int               error     = -1;
  int64_t           reset_code = -1;
  long              status    = 0;
  xHttpVersion      version   = xHttpVersion_Default;
  std::string       headers, body, paused_chunk, trailers;
  size_t            pause_after = std::string::npos;
};

struct HttpClientH2Test : xpp::test::Fixture {
  xEventLoop   loop       = nullptr;
  xTcpListener listener   = nullptr;
  xHttpClient  client     = nullptr;
  xHttpVersion preference = xHttpVersion_Default;
  std::string  origin;
  Peer         peers[2];
  int          connections = 0;
  Result       first, second, third, fast;

  void set_up() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    listener = xTcpListenerCreate(
      "127.0.0.1", 0, nullptr,
      [](xTcpListener, xTcpConn conn, const sockaddr *, socklen_t, void *arg) {
        auto &test = *static_cast<HttpClientH2Test *>(arg);
        if (test.connections >= 2) {
          xTcpConnClose(conn);
          FAIL() << "Unexpected extra connection";
        }
        test.peers[test.connections++].start(conn, test.preference == xHttpVersion_H2);
      },
      this);
    ASSERT_NE(listener, nullptr);
    sockaddr_in addr = {};
    socklen_t   len  = sizeof(addr);
    ASSERT_EQ(getsockname(xSocketFd(xTcpListenerSocket(listener)),
                          reinterpret_cast<sockaddr *>(&addr), &len),
              0);
    origin = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port));
  }

  void tear_down() override {
    xHttpClientDestroy(client);
    xTcpListenerDestroy(listener);
    for (auto &peer : peers) {
      xTcpConnClose(peer.tcp);
      nghttp2_session_del(peer.session);
    }
    xEventLoopLeave();
    if (loop) xEventLoopDestroy(loop);
  }

  void create_client(unsigned connection_limit = 1, unsigned stream_limit = 2) {
    xHttpClientConf conf            = {};
    conf.http_version               = xHttpVersion_H2C;
    conf.follow_location            = 1;
    conf.no_proxy                   = "*";
    conf.timeout_ms                 = 5000;
    conf.max_connections            = connection_limit;
    conf.max_connections_per_origin = connection_limit;
    conf.max_concurrent_streams     = stream_limit;
    client                          = xHttpClientCreate(&conf);
    ASSERT_NE(client, nullptr);
  }

  xErrno submit(const char *path, Result &result, xHttpMethod method = xHttpMethod_GET) {
    auto             url  = origin + path;
    xHttpRequestConf conf = {};
    conf.url              = url.c_str();
    conf.method           = method;
    conf.http_version     = preference;
    conf.on_response      = [](xHttpCtx *ctx, void *arg) {
      auto &r = *static_cast<Result *>(arg);
      EXPECT_EQ(++r.responses, 1);
      EXPECT_EQ(ctx->trailers, nullptr);
      EXPECT_EQ(ctx->trailers_len, 0u);
      r.headers.assign(ctx->headers, ctx->headers_len);
      r.version = ctx->http_version;
      r.status  = ctx->status_code;
      return 0;
    };
    conf.on_data = [](const char *data, size_t len, void *arg) {
      auto &r = *static_cast<Result *>(arg);
      EXPECT_EQ(r.status, 200);
      if (r.body.size() >= r.pause_after) {
        EXPECT_FALSE(r.paused.exchange(true));
        r.paused_chunk.assign(data, len);
        return 1;
      }
      if (!r.paused_chunk.empty()) {
        EXPECT_EQ(std::string(data, len), r.paused_chunk);
        r.paused_chunk.clear();
      }
      r.body.append(data, len);
      return 0;
    };
    conf.on_done = [](xHttpCtx *ctx, void *arg) {
      auto &r = *static_cast<Result *>(arg);
      EXPECT_EQ(r.responses, 1);
      EXPECT_EQ(++r.done, 1);
      EXPECT_EQ(ctx->http_version, r.version);
      if (ctx->h2_reset) r.reset_code = ctx->h2_reset_code;
      EXPECT_EQ(std::string(ctx->headers, ctx->headers_len), r.headers);
      EXPECT_EQ(ctx->headers[ctx->headers_len], '\0');
      if (!ctx->curl_code && ctx->trailers_len) {
        ASSERT_NE(ctx->trailers, nullptr);
        EXPECT_EQ(ctx->trailers[ctx->trailers_len], '\0');
        r.trailers.assign(ctx->trailers, ctx->trailers_len);
      } else {
        EXPECT_EQ(ctx->trailers, nullptr);
        EXPECT_EQ(ctx->trailers_len, 0u);
      }
      if (!ctx->curl_code) EXPECT_EQ(ctx->status_code, r.status);
      r.error  = ctx->curl_code;
      r.status = ctx->status_code;
    };
    if (method == xHttpMethod_GET) return xHttpClientGet(client, &conf, &result);
    const char *body = method == xHttpMethod_PUT ? "put bytes" : post_body;
    return xHttpClientDoBytes(client, &conf, body, std::strlen(body), &result);
  }

  void expect_done(Result &result, long status, int error = xHttpClientError_Ok,
                   xHttpVersion version = xHttpVersion_H2) {
    EXPECT_EQ(wait_for_count(result.done, 1), 1);
    EXPECT_EQ(result.error, error);
    EXPECT_EQ(result.status, status);
    EXPECT_EQ(result.version, version);
  }

  void offer_upgrade() {
    preference = xHttpVersion_H2;
    ASSERT_NO_FATAL_FAILURE(create_client());
    ASSERT_EQ(submit("/upgrade", first, xHttpMethod_POST), xErrno_Ok);
    ASSERT_EQ(wait_for_count(peers[0].requests, 1), 1);
    const auto &wire = peers[0].offer;
    size_t      end  = wire.find("\r\n\r\n");
    ASSERT_NE(end, std::string::npos);
    ASSERT_EQ(wire.find("POST /upgrade HTTP/1.1\r\n"), 0u);
    ASSERT_NE(wire.find("\r\nConnection: Upgrade, HTTP2-Settings\r\n"), std::string::npos) << wire;
    EXPECT_NE(wire.find("\r\nUpgrade: h2c\r\n"), std::string::npos);
    const auto length = std::to_string(sizeof(post_body) - 1);
    EXPECT_NE(wire.find("\r\nContent-Length: " + length + "\r\n"), std::string::npos);
    EXPECT_EQ(wire.substr(end + 4), post_body);
    EXPECT_EQ(first.responses, 0);

    const std::string prefix = "\r\nHTTP2-Settings: ";
    size_t            start  = wire.find(prefix);
    ASSERT_NE(start, std::string::npos);
    ASSERT_EQ(wire.rfind(prefix), start);
    start += prefix.size();
    auto encoded = wire.substr(start, wire.find("\r\n", start) - start);
    ASSERT_FALSE(encoded.empty());
    ASSERT_EQ(encoded.find_first_of("+/="), std::string::npos);
    auto &settings = peers[0].settings;
    settings.resize(XBASE64_DECODE_MAXLEN(encoded.size()));
    size_t size = settings.size();
    ASSERT_EQ(xBase64Decode(encoded.data(), encoded.size(), settings.data(), &size), 0);
    ASSERT_EQ(size % 6, 0u);
    settings.resize(size);
  }
};

TEST_F(HttpClientH2Test, UpgradeAdoptsPostAsStreamOneAndReusesConnectionForStreamThree) {
  ASSERT_NO_FATAL_FAILURE(offer_upgrade());
  auto &peer = peers[0];
  ASSERT_NO_FATAL_FAILURE(peer.start_h2());
  peer.reply(1, "201");
  expect_done(first, 201);

  ASSERT_EQ(submit("/next", second), xErrno_Ok);
  ASSERT_EQ(wait_for_count(peer.requests, 2), 2);
  ASSERT_EQ(peer.streams.size(), 1u);
  ASSERT_EQ(peer.streams[3].method, "GET");
  EXPECT_EQ(peer.streams[3].path, "/next");
  peer.reply(3, "204");
  expect_done(second, 204);
  EXPECT_EQ(first.done.load(), 1);
  EXPECT_EQ(connections, 1);
}

TEST_F(HttpClientH2Test, DeclinedUpgradeDeliversHttp1ResponseOnce) {
  ASSERT_NO_FATAL_FAILURE(offer_upgrade());
  auto &peer   = peers[0];
  peer.pending = "HTTP/1.1 200 OK\r\nContent-Length: 8\r\n\r\nfallback";
  peer.flush();
  expect_done(first, 200, xHttpClientError_Ok, xHttpVersion_H1);
  EXPECT_EQ(first.body, "fallback");
  EXPECT_EQ(peer.requests.load(), 1);
  peer.offer.clear();
  ASSERT_EQ(submit("/second", second, xHttpMethod_POST), xErrno_Ok);
  ASSERT_EQ(wait_for_count(peer.requests, 2), 2);
  EXPECT_EQ(peer.offer.find("POST /second HTTP/1.1\r\n"), 0u);
  EXPECT_EQ(peer.offer.find("Upgrade:"), std::string::npos);
  peer.pending = "HTTP/1.1 204 No Content\r\n\r\n";
  peer.flush();
  expect_done(second, 204, xHttpClientError_Ok, xHttpVersion_H1);
  EXPECT_EQ(connections, 1);
}

TEST_F(HttpClientH2Test, H2cGoawayRetriesOnlyStreamsAboveLastAccepted) {
  ASSERT_NO_FATAL_FAILURE(create_client(2));
  ASSERT_EQ(submit("/accepted", first), xErrno_Ok);
  ASSERT_EQ(submit("/retry", second), xErrno_Ok);
  auto &original = peers[0];
  ASSERT_EQ(wait_for_count(original.requests, 2), 2);
  ASSERT_EQ(connections, 1);
  EXPECT_EQ(original.streams[1].path, "/accepted");
  EXPECT_EQ(original.streams[3].path, "/retry");

  ASSERT_EQ(
    nghttp2_submit_goaway(original.session, NGHTTP2_FLAG_NONE, 1, NGHTTP2_NO_ERROR, nullptr, 0), 0);
  original.flush();
  auto &replacement = peers[1];
  ASSERT_EQ(wait_for_count(replacement.requests, 1), 1);
  ASSERT_EQ(replacement.streams[1].path, "/retry");
  replacement.reply(1, "204");
  expect_done(second, 204);
  EXPECT_EQ(first.done.load(), 0);
  original.reply(1, "200");
  expect_done(first, 200);
  EXPECT_EQ(original.requests.load(), 2);
  EXPECT_EQ(replacement.requests.load(), 1);
}

TEST_F(HttpClientH2Test, RefusedStreamRewindsPutOnceAndNeverReplaysPost) {
  ASSERT_NO_FATAL_FAILURE(create_client());
  ASSERT_EQ(submit("/put", first, xHttpMethod_PUT), xErrno_Ok);
  ASSERT_EQ(submit("/post", second, xHttpMethod_POST), xErrno_Ok);
  auto &peer = peers[0];
  ASSERT_EQ(wait_for_count(peer.requests, 2), 2);
  EXPECT_EQ(peer.streams[1].method, "PUT");
  EXPECT_EQ(peer.streams[1].body, "put bytes");
  EXPECT_EQ(peer.streams[3].method, "POST");
  EXPECT_EQ(peer.streams[3].body, "post bytes");
  peer.refuse(1);
  peer.refuse(3);
  expect_done(second, 0, xHttpClientError_Receive);
  ASSERT_EQ(wait_for_count(peer.requests, 3), 3);
  EXPECT_EQ(peer.streams[5].method, "PUT");
  EXPECT_EQ(peer.streams[5].path, "/put");
  EXPECT_EQ(peer.streams[5].body, "put bytes");
  peer.refuse(5);
  expect_done(first, 0, xHttpClientError_Receive);
  EXPECT_EQ(peer.requests.load(), 3);
  EXPECT_EQ(connections, 1);
}

TEST_F(HttpClientH2Test, ZeroStreamCreditWaitsForSettingsOnTheSameConnection) {
  ASSERT_NO_FATAL_FAILURE(create_client());
  ASSERT_EQ(submit("/warm", first), xErrno_Ok);
  auto &peer = peers[0];
  ASSERT_EQ(wait_for_count(peer.requests, 1), 1);
  peer.limit_streams(0);
  peer.reply(1, "204");
  expect_done(first, 204);
  ASSERT_EQ(submit("/queued", second), xErrno_Ok);
  ASSERT_EQ(nghttp2_submit_ping(peer.session, NGHTTP2_FLAG_NONE, nullptr), 0);
  peer.flush();
  run_until(loop, peer.pong);
  ASSERT_TRUE(peer.pong.load());
  EXPECT_EQ(peer.requests.load(), 1);
  peer.limit_streams(1);
  ASSERT_EQ(wait_for_count(peer.requests, 2), 2);
  EXPECT_EQ(peer.streams[3].path, "/queued");
  peer.reply(3, "200");
  expect_done(second, 200);
  EXPECT_EQ(connections, 1);
}

TEST_F(HttpClientH2Test, PeerSettingsReleaseQueuedStreamWhileSiblingStaysOpen) {
  ASSERT_NO_FATAL_FAILURE(create_client());
  ASSERT_EQ(submit("/warm", first), xErrno_Ok);
  auto &peer = peers[0];
  ASSERT_EQ(wait_for_count(peer.requests, 1), 1);
  peer.limit_streams(1);
  peer.reply(1, "204");
  expect_done(first, 204);

  ASSERT_EQ(submit("/held", second), xErrno_Ok);
  ASSERT_EQ(submit("/queued", third), xErrno_Ok);
  ASSERT_EQ(wait_for_count(peer.requests, 2), 2);
  ASSERT_EQ(peer.streams[3].path, "/held");
  // A round trip proves the connection is live while the next stream waits.
  ASSERT_EQ(nghttp2_submit_ping(peer.session, NGHTTP2_FLAG_NONE, nullptr), 0);
  peer.flush();
  run_until(loop, peer.pong);
  ASSERT_TRUE(peer.pong.load());
  EXPECT_EQ(peer.streams.size(), 2u);
  peer.limit_streams(2);
  ASSERT_EQ(wait_for_count(peer.requests, 3), 3);
  ASSERT_EQ(peer.streams[5].path, "/queued");
  peer.reply(5, "204");
  expect_done(third, 204);
  EXPECT_EQ(second.done.load(), 0);
  peer.reply(3, "200");
  expect_done(second, 200);
  EXPECT_EQ(connections, 1);
}

TEST_F(HttpClientH2Test, TrailersSurviveStreamCloseUntilAllPausedDataIsAccepted) {
  ASSERT_NO_FATAL_FAILURE(create_client());
  first.pause_after = 0;
  ASSERT_EQ(submit("/paused", first), xErrno_Ok);
  ASSERT_EQ(submit("/sibling", second), xErrno_Ok);
  auto &peer = peers[0];
  ASSERT_EQ(wait_for_count(peer.requests, 2), 2);

  peer.headers(1, {field(":status", "103"), field("x-hint", "early")}, false);
  peer.reply_data(1, std::string(32769, 'a'), false);
  peer.headers(1, {field("x-tag", "one"), field("x-empty", ""), field("x-tag", "two")});
  // The sibling completes after the first stream's END_STREAM, before its DATA is replayed.
  peer.headers(3, {field(":status", "200"), field("x-tag", "initial")}, false);
  peer.headers(3, {field("x-tag", "sibling")});
  expect_done(second, 200);
  EXPECT_EQ(second.headers, "HTTP/2 200\r\nx-tag: initial\r\n\r\n");
  EXPECT_EQ(second.trailers, "x-tag: sibling\r\n");
  ASSERT_TRUE(first.paused.load());
  EXPECT_EQ(first.done.load(), 0);
  EXPECT_EQ(first.headers, "HTTP/2 200\r\n\r\n");

  first.paused      = false;
  first.pause_after = 1;
  ASSERT_EQ(xHttpClientResume(client, &first), xErrno_Ok);
  ASSERT_TRUE(first.paused.load());
  EXPECT_EQ(first.done.load(), 0);
  first.pause_after = std::string::npos;
  ASSERT_EQ(xHttpClientResume(client, &first), xErrno_Ok);
  expect_done(first, 200);
  EXPECT_EQ(first.body, peer.streams.at(1).response);
  EXPECT_EQ(first.trailers, "x-tag: one\r\nx-empty: \r\nx-tag: two\r\n");
}

TEST_F(HttpClientH2Test, TrailersOnlyResponseKeepsAllFieldsInInitialHeaders) {
  ASSERT_NO_FATAL_FAILURE(create_client());
  ASSERT_EQ(submit("/denied", first, xHttpMethod_POST), xErrno_Ok);
  auto &peer = peers[0];
  ASSERT_EQ(wait_for_count(peer.requests, 1), 1);
  peer.headers(1, {field(":status", "200"), field("content-type", "application/grpc"),
                   field("grpc-status", "7"), field("grpc-message", "denied")});
  expect_done(first, 200);
  EXPECT_EQ(first.headers, "HTTP/2 200\r\ncontent-type: application/grpc\r\n"
                           "grpc-status: 7\r\ngrpc-message: denied\r\n\r\n");
  EXPECT_TRUE(first.body.empty());
  EXPECT_TRUE(first.trailers.empty());
}

TEST_F(HttpClientH2Test, OnlyInitialLocationCanRedirect) {
  ASSERT_NO_FATAL_FAILURE(create_client());
  ASSERT_EQ(submit("/start", first), xErrno_Ok);
  auto &peer = peers[0];
  ASSERT_EQ(wait_for_count(peer.requests, 1), 1);
  peer.headers(1, {field(":status", "302"), field("location", "/next")}, false);
  peer.headers(1, {field("location", "/ignored")});
  ASSERT_EQ(wait_for_count(peer.requests, 2), 2);
  ASSERT_EQ(peer.streams.at(3).path, "/next");
  peer.headers(3, {field(":status", "302")}, false);
  peer.headers(3, {field("location", "/last")});
  expect_done(first, 302);
  EXPECT_EQ(first.headers, "HTTP/2 302\r\n\r\n");
  EXPECT_EQ(first.trailers, "location: /last\r\n");
  EXPECT_EQ(peer.requests.load(), 2);
}

TEST_F(HttpClientH2Test, CancelAfterTrailersAndResetBeforeEndDiscardPausedData) {
  ASSERT_NO_FATAL_FAILURE(create_client());
  first.pause_after = second.pause_after = 0;
  ASSERT_EQ(submit("/cancel", first), xErrno_Ok);
  ASSERT_EQ(submit("/reset", second), xErrno_Ok);
  auto &peer = peers[0];
  ASSERT_EQ(wait_for_count(peer.requests, 2), 2);
  peer.reply_data(1, "a", false);
  peer.headers(1, {field("x-end", "received")});
  peer.reply_data(3, "b", false);
  ASSERT_EQ(nghttp2_submit_rst_stream(peer.session, NGHTTP2_FLAG_NONE, 3, NGHTTP2_CANCEL), 0);
  peer.flush();
  expect_done(second, 0, xHttpClientError_H2);
  EXPECT_EQ(second.reset_code, NGHTTP2_CANCEL);
  EXPECT_TRUE(second.paused.load());
  ASSERT_TRUE(first.paused.load());
  EXPECT_EQ(first.done.load(), 0);
  ASSERT_EQ(xHttpClientCancel(client, &first), xErrno_Ok);
  expect_done(first, 0, xHttpClientError_Aborted);
  EXPECT_EQ(first.reset_code, -1);
  EXPECT_EQ(xHttpClientResume(client, &first), xErrno_Unknown);
  EXPECT_EQ(xHttpClientResume(client, &second), xErrno_Unknown);
}

TEST_F(HttpClientH2Test, InvalidTrailerRejectsTheWholeBlock) {
  ASSERT_NO_FATAL_FAILURE(create_client());
  ASSERT_EQ(submit("/invalid", first), xErrno_Ok);
  ASSERT_EQ(submit("/framing", second), xErrno_Ok);
  auto &peer = peers[0];
  ASSERT_EQ(wait_for_count(peer.requests, 2), 2);
  peer.reply_data(1, "data", false);
  peer.headers(1, {field("x-good", "one"), field("x-bad", "two\r\ninjected: three")});
  // A first Content-Length in trailers can pass nghttp2's duplicate-field checks.
  peer.headers(3, {field(":status", "200")}, false);
  peer.headers(3, {field("x-good", "two"), field("content-length", "0")});
  expect_done(first, 0, xHttpClientError_Protocol);
  EXPECT_EQ(first.body, "data");
  expect_done(second, 0, xHttpClientError_Protocol);
  EXPECT_EQ(second.headers, "HTTP/2 200\r\n\r\n");
}

TEST_F(HttpClientH2Test, TrailerLimitCountsDecodedBytesIndependentlyOfInitialHeaders) {
  ASSERT_NO_FATAL_FAILURE(create_client());
  ASSERT_EQ(submit("/limit", first), xErrno_Ok);
  ASSERT_EQ(submit("/oversized", second), xErrno_Ok);
  auto &peer = peers[0];
  ASSERT_EQ(wait_for_count(peer.requests, 2), 2);
  auto limit =
    nghttp2_session_get_remote_settings(peer.session, NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE);
  ASSERT_EQ(limit, 65536u);
  // Each field costs its one-byte name, the value and 32 bytes of HTTP/2 overhead.
  std::string value(limit / 2 - 1 - 32, 'v');
  peer.headers(1, {field(":status", "200")}, false);
  peer.headers(1, {field("x", value.c_str()), field("y", value.c_str())});
  expect_done(first, 200);
  EXPECT_TRUE(first.trailers == "x: " + value + "\r\ny: " + value + "\r\n");

  peer.headers(3, {field(":status", "200")}, false);
  peer.headers(3, {field("x", value.c_str()), field("y", (value + "v").c_str())});
  expect_done(second, 0, xHttpClientError_Protocol);
}

TEST_F(HttpClientH2Test, AdaptiveReceiveWindowReplaysPausedBodiesAfterFastSibling) {
  ASSERT_NO_FATAL_FAILURE(create_client(1, 4));
  struct {
    int32_t id;
    Result &result;
  } slow[] = {{1, first}, {3, second}, {5, third}};
  for (auto &s : slow) {
    s.result.pause_after = 32 * 1024;
    ASSERT_EQ(submit("/slow", s.result), xErrno_Ok);
  }
  auto &peer = peers[0];
  ASSERT_EQ(wait_for_count(peer.requests, 3), 3);
  const auto initial_window =
    nghttp2_session_get_remote_settings(peer.session, NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE);
  for (auto &s : slow) {
    std::string data(640 * 1024 + s.id, '\0');
    for (size_t i = 0; i < data.size(); ++i)
      data[i] = static_cast<char>((i + i / 4096 + s.id) % 251);
    peer.reply_data(s.id, std::move(data));
  }
  for (auto &s : slow) {
    run_until(loop, s.result.paused, 3000);
    ASSERT_TRUE(s.result.paused.load());
    ASSERT_GE(s.result.body.size(), s.result.pause_after);
  }

  // The sibling's DATA follows the bytes queued with the slow streams' extra credit.
  ASSERT_EQ(submit("/fast", fast), xErrno_Ok);
  ASSERT_EQ(wait_for_count(peer.requests, 4), 4);
  ASSERT_EQ(peer.streams[7].path, "/fast");
  peer.reply_data(7, "fast");
  expect_done(fast, 200);
  ASSERT_EQ(fast.body, "fast");

  // Only a window increase allows more than the initial credit to be outstanding.
  size_t max_withheld = 0;
  for (auto &s : slow) {
    const auto &stream = peer.streams.at(s.id);
    ASSERT_EQ(s.result.done.load(), 0);
    ASSERT_GT(stream.sent, s.result.body.size());
    EXPECT_LT(stream.sent, stream.response.size());
    max_withheld = std::max(max_withheld, stream.sent - s.result.body.size());
  }
  EXPECT_GT(max_withheld, initial_window);

  for (auto &s : slow) {
    s.result.pause_after = std::string::npos;
    ASSERT_EQ(xHttpClientResume(client, &s.result), xErrno_Ok);
  }
  for (auto &s : slow) {
    SCOPED_TRACE(s.id);
    expect_done(s.result, 200);
    const auto &expected = peer.streams.at(s.id).response;
    ASSERT_EQ(s.result.body.size(), expected.size());
    EXPECT_TRUE(s.result.body == expected);
  }
  EXPECT_EQ(peer.requests.load(), 4);
  EXPECT_EQ(peer.resets.load(), 0);
  EXPECT_EQ(connections, 1);
}

TEST_F(HttpClientH2Test, CancelPausedStreamFlushesResetBeforeSiblingResponds) {
  ASSERT_NO_FATAL_FAILURE(create_client());
  first.pause_after = 0;
  ASSERT_EQ(submit("/slow", first), xErrno_Ok);
  ASSERT_EQ(submit("/waiting", second), xErrno_Ok);
  auto &peer = peers[0];
  ASSERT_EQ(wait_for_count(peer.requests, 2), 2);
  ASSERT_EQ(peer.streams[1].path, "/slow");
  ASSERT_EQ(peer.streams[3].path, "/waiting");

  peer.reply_data(1, "x", false);
  run_until(loop, first.paused);
  ASSERT_TRUE(first.paused.load());
  EXPECT_EQ(first.paused_chunk, "x");
  ASSERT_EQ(first.done.load(), 0);
  ASSERT_EQ(peer.resets.load(), 0);
  ASSERT_EQ(xHttpClientCancel(client, &first), xErrno_Ok);
  // Keep the peer silent until the reset arrives, even on the sibling.
  ASSERT_EQ(wait_for_count(peer.resets, 1), 1);
  EXPECT_EQ(peer.reset.hd.stream_id, 1);
  EXPECT_EQ(peer.reset.error_code, NGHTTP2_CANCEL);
  expect_done(first, 0, xHttpClientError_Aborted);
  EXPECT_EQ(second.done.load(), 0);
  peer.reply(3, "200");
  expect_done(second, 200);
  EXPECT_EQ(peer.resets.load(), 1);
  EXPECT_EQ(connections, 1);
}

} // namespace
