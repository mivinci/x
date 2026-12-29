/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "metadata.h"

#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/grpc/status.h>
#include <xpp/http/client.h>
#include <xpp/http/header.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/test/server.h>
#include <xpp/http/version.h>
#include <xpp/string.h>

namespace xpp {
namespace grpc {
namespace {

void expect_invalid(Result<void> result) {
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().code(), Code::InvalidArgument);
}

TEST(GrpcMetadata, RejectsReservedNamesAndSkipsTransportFields) {
  Metadata metadata;
  EXPECT_TRUE(metadata.empty());
  http::HeaderMap fields;
  const char     *reserved[] = {":authority",
                                ":status",
                                "host",
                                "te",
                                "content-type",
                                "content-length",
                                "user-agent",
                                "accept",
                                "accept-encoding",
                                "content-encoding",
                                "transfer-encoding",
                                "trailer",
                                "connection",
                                "keep-alive",
                                "upgrade",
                                "http2-settings",
                                "proxy-connection",
                                "proxy-authorization",
                                "proxy-authenticate",
                                "alt-svc",
                                "expect",
                                "grpc-status",
                                "grpc-message",
                                "grpc-timeout",
                                "grpc-future"};
  for (const char *key : reserved) {
    SCOPED_TRACE(key);
    expect_invalid(metadata.insert(key, "value"));
    fields.insert(key, "value");
  }
  expect_invalid(metadata.insert_bin("grpc-custom-bin", Bytes()));
  fields.insert("Grpc-Status-Details-Bin", "not user data");
  const auto parsed = Metadata::from_headers(fields);
  ASSERT_TRUE(parsed.is_ok());
  EXPECT_TRUE(parsed->empty());
  http::HeaderMap target;
  target.insert("grpc-status", "0");
  parsed->append_to(target);
  EXPECT_EQ(target.size(), 1u);
}

TEST(GrpcMetadata, RejectsInvalidNamesAndValuesWithoutChangingMetadata) {
  Metadata    metadata;
  const char *keys[] = {"", "Upper", "a b", "x:y", "x/y", "x!", "x\n", "雪", "\xff", "token-bin"};
  for (const char *key : keys) {
    SCOPED_TRACE(key);
    expect_invalid(metadata.insert(key, "ok"));
  }
  const char *values[] = {"", " start", "end ", "a\tb", "x\r\ninjected: 1", "\x7f", "雪", "\xff"};
  for (const char *value : values)
    expect_invalid(metadata.insert("tag", value));
  expect_invalid(metadata.insert(nullptr, "ok"));
  expect_invalid(metadata.insert("tag", nullptr));
  expect_invalid(metadata.insert_bin(nullptr, Bytes()));
  expect_invalid(metadata.insert_bin("tag", Bytes()));
  expect_invalid(metadata.insert_bin("-bin", Bytes()));
  expect_invalid(metadata.insert_bin("\xff-bin", Bytes()));
  expect_invalid(metadata.insert_bin("bad name-bin", Bytes()));
  auto nul = String::from_utf8("a\0b", 3).unwrap();
  auto tag = String::from_utf8("tag").unwrap();
  expect_invalid(metadata.insert(nul, tag));
  expect_invalid(metadata.insert(tag, nul));
  EXPECT_TRUE(metadata.empty());
}

TEST(GrpcMetadata, CopiesOwnMixedDuplicatesAndPreserveWireOrder) {
  Metadata   metadata;
  const auto first = Bytes::from("\0\xff", 2);
  const auto last  = Bytes::from("\xfb\xff\0", 3);
  ASSERT_TRUE(metadata.insert_bin("id-bin", first).is_ok());
  ASSERT_TRUE(metadata.insert("x_1.tag", "a,b").is_ok());
  ASSERT_TRUE(metadata.insert_bin("id-bin", Bytes()).is_ok());
  ASSERT_TRUE(metadata.insert_bin("id-bin", last).is_ok());
  auto key  = String::from_utf8("x_1.tag").unwrap();
  auto text = String::from_utf8("second ~").unwrap();
  ASSERT_TRUE(metadata.insert(std::move(key), std::move(text)).is_ok());
  const Metadata copy = metadata;
  metadata            = Metadata();
  http::HeaderMap wire;
  wire.insert("content-type", "application/grpc");
  copy.append_to(wire);
  ASSERT_EQ(wire.size(), 6u);
  EXPECT_EQ(wire.values()[0], "application/grpc");
  EXPECT_EQ(wire.values()[1], "AP8");
  EXPECT_EQ(wire.values()[2], "a,b");
  EXPECT_TRUE(wire.values()[3].empty());
  EXPECT_EQ(wire.values()[4], "+/8A");
  EXPECT_EQ(wire.values()[5], "second ~");

  const auto parsed = Metadata::from_headers(wire);
  ASSERT_TRUE(parsed.is_ok());
  wire.clear();
  EXPECT_FALSE(parsed->empty());
  EXPECT_TRUE(parsed->get("id-bin").is_none());
  EXPECT_TRUE(parsed->get_all("ID-BIN").empty());
  EXPECT_TRUE(parsed->get_bin("x_1.tag").is_none());
  EXPECT_TRUE(parsed->get_all_bin("missing-bin").empty());
  ASSERT_TRUE(parsed->get("x_1.tag").is_some());
  EXPECT_EQ(parsed->get("x_1.tag").unwrap(), "a,b");
  auto tags = parsed->get_all("X_1.TAG");
  ASSERT_EQ(tags.size(), 2u);
  auto it = tags.begin();
  EXPECT_EQ(*it, "a,b");
  EXPECT_EQ(*++it, "second ~");
  const auto id = parsed->get_bin("ID-BIN");
  ASSERT_TRUE(id.is_some());
  EXPECT_EQ(id.unwrap(), first);
  const auto ids = parsed->get_all_bin("id-bin");
  ASSERT_EQ(ids.size(), 3u);
  EXPECT_EQ(ids[0], first);
  EXPECT_TRUE(ids[1].empty());
  EXPECT_EQ(ids[2], last);
}

TEST(GrpcMetadata, RejectsBadWireDataAndDropsUnsupportedHttpText) {
  const char *invalid[] = {"A",  "YQ=", "YWJj=", "==",      "A=AA",   "AA===",
                           "_w", "-w",  "AA, !", "AA, A A", "AA\r\n", "AA, AA==, A"};
  for (const char *value : invalid) {
    SCOPED_TRACE(value);
    http::HeaderMap wire;
    wire.insert("id-bin", value);
    auto parsed = Metadata::from_headers(wire);
    ASSERT_TRUE(parsed.is_err());
    EXPECT_EQ(parsed.unwrap_err().code(), Code::InvalidArgument);
  }
  http::HeaderMap wire;
  wire.insert("x-tag", "雪");
  wire.insert("authorization", "Bearer abc");
  auto parsed = Metadata::from_headers(wire);
  ASSERT_TRUE(parsed.is_ok());
  EXPECT_TRUE(parsed->get("x-tag").is_none());
  EXPECT_TRUE(parsed->get("authorization").is_some());
  wire.insert("tag", "ok\r\nbad: value");
  EXPECT_TRUE(Metadata::from_headers(wire).is_err());
  wire.clear();
  wire.insert("bad!", "ok");
  EXPECT_TRUE(Metadata::from_headers(wire).is_err());
  wire.clear();
  wire.insert(String::from_utf8("id-bin").unwrap(), String::from_utf8("AA\0A", 4).unwrap());
  EXPECT_TRUE(Metadata::from_headers(wire).is_err());
}

TEST(GrpcMetadata, SplitsJoinedBinaryRequestValuesAndEchoesHttp2Trailers) {
  EventLoop          loop;
  WaitScope          scope(loop);
  http::test::Server server([](http::Request request) {
    EXPECT_EQ(request.version(), http::Version::H2);
    auto metadata = Metadata::from_headers(request.headers());
    if (!metadata) return http::Response::builder().status(400).body();
    EXPECT_TRUE(metadata->insert_bin("empty-bin", Bytes()).is_ok());
    http::HeaderMap trailers;
    trailers.insert("grpc-status", "0");
    metadata->append_to(trailers);
    EXPECT_EQ(trailers.size(), 6u);
    return http::Response::builder()
      .header("content-type", "application/grpc")
      .trailers(std::move(trailers))
      .body(http::test::payload_of(5, 0));
  });

  auto client = http::Client::builder()
                  .proxy("")
                  .http2_prior_knowledge()
                  .timeout(5000)
                  .header("te", "trailers")
                  .header("content-type", "application/grpc")
                  .header("id-bin", "AA==, AP8,\tYQ")
                  .header("id-bin", "Yg==")
                  .build();
  ASSERT_TRUE(client.is_ok());
  auto response = client->post(http::test::url_for(server.port(), "/sample.Service/Call")).await();
  ASSERT_TRUE(response.is_ok());
  ASSERT_TRUE(response->bytes().await().is_ok());
  const auto parsed = Metadata::from_headers(response->trailers());
  ASSERT_TRUE(parsed.is_ok());
  const auto empty = parsed->get_bin("empty-bin");
  ASSERT_TRUE(empty.is_some());
  EXPECT_TRUE(empty.unwrap().empty());
  const auto ids = parsed->get_all_bin("id-bin");
  ASSERT_EQ(ids.size(), 4u);
  EXPECT_EQ(ids[0], Bytes::from("\0", 1));
  EXPECT_EQ(ids[1], Bytes::from("\0\xff", 2));
  EXPECT_EQ(ids[2], Bytes::from("a"));
  EXPECT_EQ(ids[3], Bytes::from("b"));
}

} // namespace
} // namespace grpc
} // namespace xpp
