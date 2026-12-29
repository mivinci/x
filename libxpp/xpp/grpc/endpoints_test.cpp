/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "endpoints.h"

#include <cstddef>
#include <future>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/grpc/status.h>
#include <xpp/http/client.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/test/server.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace xpp {
namespace grpc {
namespace {

Vec<String> origins(const char *first, const char *second = nullptr) {
  Vec<String> values;
  values.push(String::from_utf8(first).unwrap());
  if (second) values.push(String::from_utf8(second).unwrap());
  return values;
}

void expect_pick(const Endpoints &endpoints, const char *expected) {
  const auto picked = endpoints.pick();
  ASSERT_TRUE(picked) << "Expected " << expected << ", got " << picked.unwrap_err().message();
  EXPECT_EQ(*picked, expected);
}

TEST(GrpcEndpoints, CopiesShareRotationAndWithdrawal) {
  Endpoints  discovery;
  const auto calls = discovery;
  EXPECT_EQ(calls.size(), 0u);
  auto empty = calls.pick();
  ASSERT_TRUE(empty.is_err());
  EXPECT_EQ(empty.unwrap_err().code(), Code::Unavailable);

  ASSERT_TRUE(discovery.replace(origins("http://a:81/", "https://[::1]:443/")).is_ok());
  EXPECT_EQ(calls.size(), 2u);
  expect_pick(calls, "http://a:81");
  expect_pick(discovery, "https://[::1]:443");
  expect_pick(calls, "http://a:81");
  ASSERT_TRUE(discovery.replace({}).is_ok());
  EXPECT_EQ(calls.size(), 0u);
  auto withdrawn = calls.pick();
  ASSERT_TRUE(withdrawn.is_err());
  EXPECT_EQ(withdrawn.unwrap_err().code(), Code::Unavailable);
}

TEST(GrpcEndpoints, InvalidRefreshPreservesTheListAndCursor) {
  Endpoints endpoints;
  ASSERT_TRUE(endpoints.replace(origins("http://a", "http://b")).is_ok());
  expect_pick(endpoints, "http://a");
  const char *invalid[] = {"",
                           "host",
                           "ftp://host",
                           "http://user@host",
                           "http://host:0",
                           "https://[bad]",
                           "http://host:65536",
                           "http://host//",
                           "http://host/rpc",
                           "http://host?",
                           "http://host#fragment"};
  for (const char *origin : invalid) {
    SCOPED_TRACE(origin);
    auto result = endpoints.replace(origins("https://new", origin));
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.unwrap_err().code(), Code::InvalidArgument);
  }
  const char raw[]  = "http://host\0/path";
  auto       values = origins("https://new");
  values.push(String::from_utf8(raw, sizeof(raw) - 1).unwrap());
  auto rejected = endpoints.replace(std::move(values));
  ASSERT_TRUE(rejected.is_err());
  EXPECT_EQ(rejected.unwrap_err().code(), Code::InvalidArgument);
  EXPECT_EQ(endpoints.size(), 2u);
  expect_pick(endpoints, "http://b");
  expect_pick(endpoints, "http://a");
}

TEST(GrpcEndpoints, ConcurrentRefreshKeepsTheSelectedHttpOriginAlive) {
  EventLoop          loop;
  WaitScope          scope(loop);
  http::test::Server server([](http::Request request) {
    EXPECT_EQ(request.url(), "/sample.Service/Call");
    return http::Response::ok("original");
  });
  Endpoints          discovery;
  const auto         calls = discovery;
  Vec<String>        initial;
  initial.push(server.url());
  ASSERT_TRUE(discovery.replace(std::move(initial)).is_ok());

  std::promise<void> selected, published;
  auto               start = selected.get_future();
  auto               ready = published.get_future();
  std::thread        refresh([&] {
    start.wait();
    EXPECT_TRUE(discovery.replace(origins("http://a")).is_ok());
    published.set_value();
    for (size_t i = 0; i < 100; ++i) {
      EXPECT_TRUE(discovery.replace(origins("http://b", "http://c")).is_ok());
      EXPECT_TRUE(discovery.replace(origins("http://a")).is_ok());
    }
  });
  auto               held = calls.pick();
  selected.set_value();
  ready.wait();
  for (size_t i = 0; i < 500; ++i) {
    auto pick = calls.pick();
    EXPECT_TRUE(pick && (*pick == "http://a" || *pick == "http://b" || *pick == "http://c"));
    const auto count = calls.size();
    EXPECT_TRUE(count == 1 || count == 2);
  }
  refresh.join();
  expect_pick(calls, "http://a");

  ASSERT_TRUE(held.is_ok());
  held->push_str("/sample.Service/Call");
  auto client = http::Client::builder().proxy("").http2_prior_knowledge().timeout(5000).build();
  ASSERT_TRUE(client.is_ok());
  auto response = client->post(std::move(held).unwrap()).await();
  ASSERT_TRUE(response.is_ok());
  auto body = response->text().await();
  ASSERT_TRUE(body.is_ok());
  EXPECT_EQ(body.unwrap(), "original");
}

} // namespace
} // namespace grpc
} // namespace xpp
