/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "protocol.h"

#include <cstdint>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/grpc/status.h>
#include <xpp/http/client.h>
#include <xpp/http/header.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/test/server.h>
#include <xpp/http/version.h>
#include <xpp/result.h>
#include <xpp/string.h>

namespace xpp {
namespace grpc {
namespace {

TEST(GrpcStatus, OwnsItsMessageAcrossCopiesAndResults) {
  Status status;
  EXPECT_TRUE(status.is_ok());
  EXPECT_EQ(status.code(), Code::Ok);
  EXPECT_TRUE(status.message().empty());

  status = Status(Code::NotFound, String::from_utf8("missing").unwrap());
  const Result<int> result(err, status);
  status = Status(Code::Cancelled);
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().code(), Code::NotFound);
  EXPECT_EQ(result.unwrap_err().message(), "missing");
  EXPECT_FALSE(status.is_ok());
  EXPECT_TRUE(status.message().empty());
}

TEST(GrpcProtocol, CanonicalWireCodes) {
  const struct {
    Code        code;
    const char *wire;
  } cases[] = {
    {Code::Ok, "0"},
    {Code::Cancelled, "1"},
    {Code::Unknown, "2"},
    {Code::InvalidArgument, "3"},
    {Code::DeadlineExceeded, "4"},
    {Code::NotFound, "5"},
    {Code::AlreadyExists, "6"},
    {Code::PermissionDenied, "7"},
    {Code::ResourceExhausted, "8"},
    {Code::FailedPrecondition, "9"},
    {Code::Aborted, "10"},
    {Code::OutOfRange, "11"},
    {Code::Unimplemented, "12"},
    {Code::Internal, "13"},
    {Code::Unavailable, "14"},
    {Code::DataLoss, "15"},
    {Code::Unauthenticated, "16"},
  };
  http::HeaderMap headers, trailers;
  headers.insert("content-type", "application/grpc+proto");
  for (const auto &item : cases) {
    SCOPED_TRACE(item.wire);
    _::write_status(trailers, Status(item.code));
    ASSERT_EQ(trailers.size(), 1u);
    ASSERT_TRUE(trailers.contains("grpc-status"));
    EXPECT_EQ(trailers.get("grpc-status").unwrap(), item.wire);
    const auto status = _::read_status(200, headers, trailers, true);
    EXPECT_EQ(status.code(), item.code);
    EXPECT_EQ(status.is_ok(), item.code == Code::Ok);
    EXPECT_TRUE(status.message().empty());
  }
}

TEST(GrpcProtocol, TrailersOnlyErrorMustEndTheResponse) {
  auto response = http::Response::builder()
                    .header("Content-Type", "application/grpc")
                    .header("Grpc-Status", "7")
                    .header("Grpc-Message", "access%20denied")
                    .body();
  const auto status = _::read_status(response.status_code(), response.headers(),
                                     response.trailers(), response.has_body());
  EXPECT_EQ(status.code(), Code::PermissionDenied);
  EXPECT_EQ(status.message(), "access denied");
  EXPECT_EQ(_::read_status(200, response.headers(), {}, true).code(), Code::Unknown);
  http::HeaderMap trailers;
  trailers.insert("extra", "value");
  EXPECT_EQ(_::read_status(200, response.headers(), trailers, false).code(), Code::Unknown);
}

TEST(GrpcProtocol, ReadsHttp2TrailersAfterTheResponseBody) {
  EventLoop loop;
  WaitScope scope(loop);

  http::test::Server server([](http::Request request) {
    EXPECT_EQ(request.version(), http::Version::H2);
    const auto timeout = request.headers().get("grpc-timeout").and_then(_::parse_timeout);
    EXPECT_TRUE(timeout && timeout.unwrap() == 100001000);
    http::HeaderMap trailers;
    _::write_status(trailers, Status(Code::DataLoss, " 50% lost "));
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
                  .header(String::from_utf8("grpc-timeout").unwrap(), _::format_timeout(100000001))
                  .build();
  ASSERT_TRUE(client.is_ok());
  auto call = client->post(http::test::url_for(server.port(), "/sample.Service/Call")).await();
  ASSERT_TRUE(call.is_ok());
  EXPECT_EQ(call->version(), http::Version::H2);
  const auto type = call->header("content-type");
  ASSERT_TRUE(type && _::is_grpc_content_type(type.unwrap()));
  const auto body = call->bytes().await();
  ASSERT_TRUE(body.is_ok());
  EXPECT_EQ(body.unwrap(), http::test::payload_of(5, 0));
  EXPECT_FALSE(call->headers().contains("grpc-status"));
  const auto status =
    _::read_status(call->status_code(), call->headers(), call->trailers(), !body.unwrap().empty());
  EXPECT_EQ(status.code(), Code::DataLoss);
  EXPECT_EQ(status.message(), " 50% lost ");
}

TEST(GrpcProtocol, MapsHttpStatusWhenGrpcStatusIsMissing) {
  const struct {
    unsigned http;
    Code     code;
  } cases[] = {
    {400, Code::Internal},      {401, Code::Unauthenticated}, {403, Code::PermissionDenied},
    {404, Code::Unimplemented}, {429, Code::Unavailable},     {502, Code::Unavailable},
    {503, Code::Unavailable},   {504, Code::Unavailable},     {200, Code::Unknown},
    {418, Code::Unknown},       {500, Code::Unknown},
  };
  for (const auto &item : cases) {
    SCOPED_TRACE(item.http);
    const auto status = _::read_status(item.http, {}, {}, false);
    EXPECT_EQ(status.code(), item.code);
    EXPECT_TRUE(status.message().contains("grpc-status"));
  }
  http::HeaderMap trailers;
  trailers.insert("grpc-status", "5");
  EXPECT_EQ(_::read_status(503, {}, trailers, false).code(), Code::NotFound);
}

TEST(GrpcProtocol, RejectsMalformedAndDuplicateStatuses) {
  const char *invalid[] = {"",   "00", "01",  "-1", "+0",         " 0",
                           "0 ", "0x", "0,0", "17", "4294967296", "18446744073709551616"};
  for (const char *value : invalid) {
    SCOPED_TRACE(value);
    http::HeaderMap trailers;
    trailers.insert("grpc-status", value);
    EXPECT_EQ(_::read_status(200, {}, trailers, true).code(), Code::Unknown);
    EXPECT_EQ(_::read_status(404, {}, trailers, true).code(), Code::Unimplemented);
  }

  http::HeaderMap headers, trailers;
  headers.insert("grpc-status", "0");
  trailers.insert("grpc-status", "0");
  EXPECT_EQ(_::read_status(200, headers, trailers, false).code(), Code::Unknown);
  EXPECT_EQ(_::read_status(403, headers, trailers, false).code(), Code::PermissionDenied);
  EXPECT_EQ(_::read_status(200, headers, {}, true).code(), Code::Unknown);
  EXPECT_EQ(_::read_status(503, headers, {}, true).code(), Code::Unavailable);
  headers.insert("Grpc-Status", "0");
  trailers.insert("Grpc-Status", "7");
  EXPECT_EQ(_::read_status(200, headers, {}, false).code(), Code::Unknown);
  EXPECT_EQ(_::read_status(200, {}, trailers, true).code(), Code::Unknown);
  EXPECT_EQ(_::read_status(401, headers, {}, false).code(), Code::Unauthenticated);
  EXPECT_EQ(_::read_status(400, {}, trailers, true).code(), Code::Internal);
}

TEST(GrpcProtocol, EscapesUtf8OctetsAndReplacesStaleFields) {
  const char      raw[]   = " $%&+ ~\0\r\n\x7f雪 ";
  const auto      message = String::from_utf8(raw, sizeof(raw) - 1).unwrap();
  http::HeaderMap trailers;
  trailers.insert("grpc-status", "0");
  trailers.insert("tag", "first");
  trailers.insert("Grpc-Message", "stale");
  trailers.insert("grpc-status", "1");
  trailers.insert("tag", "second");
  _::write_status(trailers, Status(Code::InvalidArgument, message));
  ASSERT_EQ(trailers.get_all("grpc-message").size(), 1u);
  EXPECT_EQ(trailers.get("grpc-message").unwrap(), "%20$%25&+%20~%00%0D%0A%7F%E9%9B%AA%20");
  const auto status = _::read_status(200, {}, trailers, true);
  EXPECT_EQ(status.code(), Code::InvalidArgument);
  EXPECT_EQ(status.message(), message);
  _::write_status(trailers, Status());
  EXPECT_FALSE(trailers.contains("grpc-message"));
  EXPECT_TRUE(_::read_status(200, {}, trailers, true).is_ok());
  const auto tags = trailers.get_all("tag");
  ASSERT_EQ(tags.size(), 2u);
  auto it = tags.begin();
  EXPECT_EQ(*it, "first");
  EXPECT_EQ(*++it, "second");
}

TEST(GrpcProtocol, ContinuesAfterBadEscapesAndRepairsInvalidUtf8) {
  http::HeaderMap trailers;
  trailers.insert("grpc-status", "13");
  trailers.insert("grpc-message", "%zz%2g%20%ff+%e9%9b%aa%2520%a%");
  const auto status = _::read_status(200, {}, trailers, true);
  EXPECT_EQ(status.code(), Code::Internal);
  EXPECT_EQ(status.message(), "%zz%2g \uFFFD+雪%20%a%");
}

TEST(GrpcProtocol, MatchesGrpcMediaTypeAtTokenBoundaries) {
  const char *valid[] = {"application/grpc", "application/grpc+proto", "application/grpc+json",
                         "Application/GRPC+custom-v1; charset=utf-8", " \tapplication/grpc ;v=1"};
  for (const char *type : valid)
    EXPECT_TRUE(_::is_grpc_content_type(String::from_utf8(type).unwrap())) << type;
  const char *invalid[] = {"",
                           "text/plain",
                           "application/grpc-web",
                           "application/grpcx",
                           "application/grpc+",
                           "application/grpc+;v=1",
                           "application/grpc+bad type",
                           "application/grpc+proto, text/plain"};
  for (const char *type : invalid)
    EXPECT_FALSE(_::is_grpc_content_type(String::from_utf8(type).unwrap())) << type;
}

TEST(GrpcProtocol, ParsesPositiveTimeoutsAndSaturatesAtUint64Max) {
  const struct {
    const char *wire;
    uint64_t    ns;
  } cases[] = {
    {"1n", 1},
    {"00000001u", 1000},
    {"1m", 1000000},
    {"1S", 1000000000},
    {"1M", 60000000000},
    {"1H", 3600000000000},
    {"99999999M", 5999999940000000000ULL},
    {"5124095H", 18446742000000000000ULL},
    {"5124096H", UINT64_MAX},
    {"99999999H", UINT64_MAX},
  };
  for (const auto &item : cases) {
    SCOPED_TRACE(item.wire);
    const auto parsed = _::parse_timeout(String::from_utf8(item.wire).unwrap());
    ASSERT_TRUE(parsed.is_some());
    EXPECT_EQ(parsed.unwrap(), item.ns);
  }
  const char *invalid[] = {"",   "S",   "1",   "0n",  "00000000H", "123456789n", "1s",  "1h",  "1U",
                           "1N", "1ms", "-1m", "+1m", " 1S",       "1 S",        "1S ", "1.5S"};
  for (const char *wire : invalid)
    EXPECT_TRUE(_::parse_timeout(String::from_utf8(wire).unwrap()).is_none()) << wire;
}

TEST(GrpcProtocol, RoundsTimeoutUpAtEachUnitBoundary) {
  const struct {
    uint64_t    ns;
    const char *wire;
  } cases[] = {
    {0, "1n"},
    {1, "1n"},
    {99999999, "99999999n"},
    {100000000, "100000u"},
    {100000001, "100001u"},
    {99999999000, "99999999u"},
    {99999999001, "100000m"},
    {99999999000000, "99999999m"},
    {99999999000001, "100000S"},
    {99999999000000000, "99999999S"},
    {99999999000000001, "1666667M"},
    {5999999940000000000ULL, "99999999M"},
    {5999999940000000001ULL, "1666667H"},
    {UINT64_MAX, "5124096H"},
  };
  for (const auto &item : cases) {
    SCOPED_TRACE(item.ns);
    const auto wire = _::format_timeout(item.ns);
    EXPECT_EQ(wire, item.wire);
    const auto parsed = _::parse_timeout(wire);
    ASSERT_TRUE(parsed.is_some());
    EXPECT_GE(parsed.unwrap(), item.ns);
  }
}

} // namespace
} // namespace grpc
} // namespace xpp
