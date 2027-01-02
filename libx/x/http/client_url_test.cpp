/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <string>
#include <vector>

#include <xpp/test.h>

#include <x/base/test_helper.h>
#include <x/http/client.h>
#include <x/http/server.h>

namespace {

struct Origin {
  struct Request {
    std::string target, headers;

    explicit Request(const xHttpCtx *ctx) : target(ctx->url), headers("\r\n") {
      // Only field names are case-insensitive. Preserve credential values verbatim.
      bool name = true;
      for (const char *p = ctx->headers; *p; ++p) {
        if (*p == ':') name = false;
        if (*p == '\n') name = true;
        headers += name && *p >= 'A' && *p <= 'Z' ? static_cast<char>(*p + 'a' - 'A') : *p;
      }
    }

    bool has(const std::string &field) const {
      return headers.find("\r\n" + field) != std::string::npos;
    }
  };

  xHttpServer              server = nullptr;
  xHttpRouteInfo           route  = {};
  std::string              authority;
  std::vector<std::string> locations;
  std::vector<Request>     requests;

  void listen() {
    route.arg     = this;
    route.on_done = [](xHttpCtx *ctx, void *arg) {
      auto &origin = *static_cast<Origin *>(arg);
      // A fragment-only redirect requests the same target twice.
      size_t hop = origin.requests.size();
      origin.requests.emplace_back(ctx);
      if (hop < origin.locations.size()) {
        xHttpCtxSetStatus(ctx, 302);
        EXPECT_EQ(xHttpCtxSetHeader(ctx, "Location", origin.locations[hop].c_str()), xErrno_Ok);
      }
      EXPECT_EQ(xHttpCtxSend(ctx, nullptr, 0), xErrno_Ok);
    };
    xHttpServerConf conf = {};
    conf.router          = &route;
    conf.resolve         = [](void *router, xHttpCtx *) {
      return static_cast<const xHttpRouteInfo *>(router);
    };
    server = xHttpServerCreate(&conf);
    ASSERT_NE(server, nullptr);
    ASSERT_EQ(xHttpServerListen(server, "127.0.0.1", 0), xErrno_Ok);
    ASSERT_NE(xHttpServerPort(server), 0);
    authority = "127.0.0.1:" + std::to_string(xHttpServerPort(server));
  }
};

struct HttpClientUrlTest : xpp::test::Fixture {
  xEventLoop  loop   = nullptr;
  xHttpClient client = nullptr;
  Origin      origin, other;
  int         completions = 0;
  int         error       = -1;
  long        status      = 0;
  std::string effective;

  void set_up() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    ASSERT_NO_FATAL_FAILURE(origin.listen());
    xHttpClientConf conf = {};
    conf.http_version    = xHttpVersion_H1;
    conf.follow_location = 1;
    conf.no_proxy        = "*";
    conf.timeout_ms      = 3000;
    client               = xHttpClientCreate(&conf);
    ASSERT_NE(client, nullptr);
  }

  void tear_down() override {
    xHttpClientDestroy(client);
    xHttpServerDestroy(other.server);
    xHttpServerDestroy(origin.server);
    if (loop) {
      xEventLoopLeave();
      xEventLoopDestroy(loop);
    }
  }

  void get(const char **headers = nullptr) {
    origin.requests.clear();
    other.requests.clear();
    completions          = 0;
    std::string      url = "http://" + origin.authority + "/a/b/start?old=1";
    xHttpRequestConf req = {};
    req.url              = url.c_str();
    req.headers          = headers;
    req.on_done          = [](xHttpCtx *ctx, void *arg) {
      auto &test     = *static_cast<HttpClientUrlTest *>(arg);
      test.error     = ctx->curl_code;
      test.status    = ctx->status_code;
      test.effective = ctx->url ? ctx->url : "";
      ++test.completions;
      if (xEventLoopRunDepth()) xEventLoopStop(test.loop);
    };
    ASSERT_EQ(xHttpClientGet(client, &req, this), xErrno_Ok);
    if (!completions) run_for(loop, 4000);
    ASSERT_EQ(completions, 1);
    ASSERT_FALSE(origin.requests.empty());
    EXPECT_EQ(origin.requests.front().target, "/a/b/start?old=1");
  }
};

TEST_F(HttpClientUrlTest, DistinguishesExplicitEmptyFieldsFromSuppressedDefaults) {
  origin.locations      = {"/next"};
  const char *headers[] = {"Accept:", "X-Skip: ", "X-Empty;", "X-Other: foo;", nullptr};
  ASSERT_NO_FATAL_FAILURE(get(headers));
  ASSERT_EQ(error, xHttpClientError_Ok);
  ASSERT_EQ(origin.requests.size(), 2u);
  for (const auto &req : origin.requests) {
    EXPECT_FALSE(req.has("accept:"));
    EXPECT_FALSE(req.has("x-skip:"));
    EXPECT_TRUE(req.has("x-empty: \r\n"));
    EXPECT_TRUE(req.has("x-other: foo;\r\n"));
  }
}

TEST_F(HttpClientUrlTest, ResolvesLocationAgainstTheRequestUri) {
  const std::string base = "http://" + origin.authority;
  const struct {
    std::string location, target;
  } cases[] = {
    {"next", "/a/b/next"},
    {"../next?new=2#discard", "/a/next?new=2"},
    {"/root/./x/../end", "/root/end"},
    {"../../../end", "/end"},
    {"..", "/a/"},
    {"./%2e%2e//file%2Fname", "/a/b/%2e%2e//file%2Fname"},
    {"?q=/../x#discard", "/a/b/start?q=/../x"},
    {"?", "/a/b/start?"},
    {"#discard", "/a/b/start?old=1"},
    {base, "/"},
    {base + "?new=2#discard", "/?new=2"},
  };
  for (const auto &test : cases) {
    SCOPED_TRACE(test.location);
    origin.locations = {test.location};
    ASSERT_NO_FATAL_FAILURE(get());
    EXPECT_EQ(error, xHttpClientError_Ok);
    EXPECT_EQ(status, 200);
    EXPECT_EQ(effective, base + test.target);
    ASSERT_EQ(origin.requests.size(), 2u);
    EXPECT_EQ(origin.requests.back().target, test.target);
  }
}

TEST_F(HttpClientUrlTest, ChangingPortRebuildsHostAndStripsCredentials) {
  ASSERT_NO_FATAL_FAILURE(other.listen());
  origin.locations      = {"same", "//" + other.authority + "/dir/./landing?new=2#discard"};
  other.locations       = {"final"};
  const char *headers[] = {"Host: 127.0.0.1", "aUtHoRiZaTiOn: Bearer Private",
                           "Cookie: id=one",  "Cookie2: id=two",
                           "X-Trace: keep",   nullptr};
  ASSERT_NO_FATAL_FAILURE(get(headers));
  EXPECT_EQ(error, xHttpClientError_Ok);
  EXPECT_EQ(status, 200);
  EXPECT_EQ(effective, "http://" + other.authority + "/dir/final");
  ASSERT_EQ(origin.requests.size(), 2u);
  EXPECT_EQ(origin.requests.back().target, "/a/b/same");
  for (const auto &req : origin.requests) {
    SCOPED_TRACE(req.target);
    EXPECT_TRUE(req.has("host: 127.0.0.1\r\n"));
    EXPECT_TRUE(req.has("authorization: Bearer Private\r\n"));
    EXPECT_TRUE(req.has("cookie: id=one\r\n"));
    EXPECT_TRUE(req.has("cookie2: id=two\r\n"));
  }
  ASSERT_EQ(other.requests.size(), 2u);
  EXPECT_EQ(other.requests.front().target, "/dir/landing?new=2");
  EXPECT_EQ(other.requests.back().target, "/dir/final");
  for (const auto &req : other.requests) {
    SCOPED_TRACE(req.target);
    EXPECT_TRUE(req.has("host: " + other.authority + "\r\n"));
    EXPECT_FALSE(req.has("host: 127.0.0.1\r\n"));
    EXPECT_FALSE(req.has("authorization:"));
    EXPECT_FALSE(req.has("cookie:"));
    EXPECT_FALSE(req.has("cookie2:"));
    EXPECT_TRUE(req.has("x-trace: keep\r\n"));
  }
}

TEST_F(HttpClientUrlTest, InvalidLocationFailsBeforeAnotherRequest) {
  const std::string targets[] = {"/bad%2",
                                 "bad path",
                                 "/bad\\path",
                                 "//127.0.0.1:65536/",
                                 "//user@" + origin.authority,
                                 "ftp://" + origin.authority};
  for (const auto &target : targets) {
    SCOPED_TRACE(target);
    origin.locations = {target};
    ASSERT_NO_FATAL_FAILURE(get());
    EXPECT_EQ(error, xHttpClientError_Url);
    EXPECT_EQ(status, 0);
    EXPECT_EQ(origin.requests.size(), 1u);
  }
}

} // namespace
