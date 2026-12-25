/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * http_convenience_test.cpp — Phase 6: Client convenience methods +
 * top-level xpp::http::get/post/... against the local test::Server.
 */

#include <gtest/gtest.h>
#include <xpp/c_string.h>
#include <xpp/event.h>
#include <xpp/http/client.h>
#include <xpp/http/test/server.h>

namespace xpp {
namespace http {
namespace {

/* ───────────────────────────────────────────────────────────────────
 *  Client convenience methods
 * ─────────────────────────────────────────────────────────────────── */

TEST(ClientConvenienceTest, VerbsRoundTrip) {
  EventLoop loop;
  WaitScope scope(loop);

  // Echo the request method + body back so we can verify the verb.
  test::TestResponseSpec spec;
  spec.status              = StatusCode::Ok;
  spec.echo_request_method = true;
  spec.echo_request_body   = true;

  test::Server server(spec);
  auto         client = Client::builder().build().unwrap();

  // GET
  {
    auto r = client.get(test::url_for(server.port(), "/a")).await();
    ASSERT_TRUE(r.is_ok());
    auto resp = std::move(r).unwrap();
    auto m    = resp.headers().get(String::from_utf8("x-echo-method").unwrap());
    ASSERT_TRUE(m.is_some());
    EXPECT_EQ(m.unwrap(), String::from_utf8("GET").unwrap());
  }
  // POST with body
  {
    auto r = client.post(test::url_for(server.port(), "/b"), "hello").await();
    ASSERT_TRUE(r.is_ok());
    auto resp = std::move(r).unwrap();
    auto m    = resp.headers().get(String::from_utf8("x-echo-method").unwrap());
    ASSERT_TRUE(m.is_some());
    EXPECT_EQ(m.unwrap(), String::from_utf8("POST").unwrap());
    auto body = resp.bytes().await().unwrap();
    EXPECT_EQ(body.to_string().unwrap(), String::from_utf8("hello").unwrap());
  }
  // PUT with body
  {
    auto r = client.put(test::url_for(server.port(), "/c"), Bytes::from("p")).await();
    ASSERT_TRUE(r.is_ok());
    auto m = r.unwrap().headers().get(String::from_utf8("x-echo-method").unwrap());
    ASSERT_TRUE(m.is_some());
    EXPECT_EQ(m.unwrap(), String::from_utf8("PUT").unwrap());
  }
  // DELETE (del)
  {
    auto r = client.del(test::url_for(server.port(), "/d")).await();
    ASSERT_TRUE(r.is_ok());
    auto m = r.unwrap().headers().get(String::from_utf8("x-echo-method").unwrap());
    ASSERT_TRUE(m.is_some());
    EXPECT_EQ(m.unwrap(), String::from_utf8("DELETE").unwrap());
  }
  // PATCH with body
  {
    auto r = client.patch(test::url_for(server.port(), "/e"), "x").await();
    ASSERT_TRUE(r.is_ok());
    auto m = r.unwrap().headers().get(String::from_utf8("x-echo-method").unwrap());
    ASSERT_TRUE(m.is_some());
    EXPECT_EQ(m.unwrap(), String::from_utf8("PATCH").unwrap());
  }
  // HEAD
  {
    auto r = client.head(test::url_for(server.port(), "/f")).await();
    ASSERT_TRUE(r.is_ok());
    auto m = r.unwrap().headers().get(String::from_utf8("x-echo-method").unwrap());
    ASSERT_TRUE(m.is_some());
    EXPECT_EQ(m.unwrap(), String::from_utf8("HEAD").unwrap());
  }
}

TEST(ClientConvenienceTest, UrlOverloadsCompileAndRoundTrip) {
  EventLoop loop;
  WaitScope scope(loop);

  test::TestResponseSpec spec;
  spec.status = StatusCode::Ok;
  test::Server server(spec);
  auto         client = Client::builder().build().unwrap();

  auto url     = server.url();
  auto backing = CString::from_string(url).unwrap();
  ASSERT_TRUE(client.get(backing.c_str()).await().is_ok());
  ASSERT_TRUE(client.get(url).await().is_ok());
  // post with Body / String / Vec / const char*
  ASSERT_TRUE(client.post(url, Body::from("b")).await().is_ok());
  ASSERT_TRUE(client.post(url, String::from_utf8("s").unwrap()).await().is_ok());
  Vec<uint8_t> v;
  v.push('v');
  ASSERT_TRUE(client.post(url, std::move(v)).await().is_ok());
#if __cpp_lib_string_view
  std::string_view sv(backing.c_str(), url.len());
  ASSERT_TRUE(client.get(sv).await().is_ok());
#endif
}

} // namespace
} // namespace http
} // namespace xpp
