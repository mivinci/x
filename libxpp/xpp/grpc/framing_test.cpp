/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "framing.h"

#include <cstddef>
#include <cstdint>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/grpc/protocol.h>
#include <xpp/grpc/status.h>
#include <xpp/grpc/test/message.h>
#include <xpp/http/body.h>
#include <xpp/http/client.h>
#include <xpp/http/error.h>
#include <xpp/http/header.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/test/server.h>
#include <xpp/http/version.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
#include <xpp/promise/context.h>
#include <xpp/promise/waker.h>
#include <xpp/result.h>
#include <xpp/stream/receiver.h>
#include <xpp/stream/source.h>
#include <xpp/string.h>
#include <xpp/sync/mpsc.h>
#include <xpp/vec.h>

namespace xpp {
namespace grpc {
namespace {

using Packet = test::Message;

TEST(GrpcTransport, PreservesThePeerResetReason) {
  const struct {
    uint32_t reset;
    Code     code;
  } cases[] = {{0, Code::Internal},  {1, Code::Internal},           {7, Code::Unavailable},
               {8, Code::Cancelled}, {11, Code::ResourceExhausted}, {12, Code::PermissionDenied}};
  for (auto item : cases) {
    auto failure = http::Error::h2_reset(item.reset, String::from_utf8("reset").unwrap());
    auto status  = _::transport_status(failure);
    EXPECT_EQ(status.code(), item.code);
    EXPECT_EQ(status.message(), "reset");
  }
}

template <size_t N> Bytes wire(const char (&data)[N]) {
  return Bytes::from(data, N - 1);
}

class GrpcFraming : public ::testing::Test {
protected:
  EventLoop loop;
  WaitScope scope{loop};
};

TEST_F(GrpcFraming, PayloadLimitExcludesPrefixAndProtobufBytesBorrowTheFrame) {
  // A one-byte tag, two-byte varint and 253 bytes make a 256-byte payload.
  const Packet packet{http::test::payload_of(253, 'x')};
  auto         frame = _::encode_frame(packet, 256);
  ASSERT_TRUE(frame);
  ASSERT_EQ(frame->size(), 261u);
  EXPECT_EQ(frame->slice(0, 8), wire("\0\0\0\1\0\x0a\xfd\x01"));
  auto decoded = _::decode_message<Packet>(frame->slice_from(5));
  ASSERT_TRUE(decoded);
  EXPECT_EQ(decoded->data.data(), frame->data() + 8);
  EXPECT_EQ(decoded->data, packet.data);
  auto large = _::encode_frame(packet, 255);
  ASSERT_TRUE(large.is_err());
  EXPECT_EQ(large.unwrap_err().code(), Code::ResourceExhausted);
  auto malformed = _::decode_message<Packet>(wire("\x0a\x02x"));
  ASSERT_TRUE(malformed.is_err());
  EXPECT_EQ(malformed.unwrap_err().code(), Code::Internal);
}

TEST_F(GrpcFraming, EmptyFrameIsAnItemEvenWithZeroLimit) {
  auto frame = _::encode_frame(Packet{}, 0);
  ASSERT_TRUE(frame);
  EXPECT_EQ(*frame, wire("\0\0\0\0\0"));
  auto input = _::frames(http::Body::from(std::move(frame).unwrap()), 0);
  auto item  = input.next_result().await();
  ASSERT_TRUE(item && item.unwrap());
  EXPECT_TRUE(item.unwrap().unwrap().empty());
  EXPECT_TRUE(_::decode_message<Packet>(item.unwrap().unwrap()));
  EXPECT_FALSE(input.next().await());
  EXPECT_FALSE(_::frames(http::Body::empty(), 0).next().await());
}

TEST_F(GrpcFraming, EverySplitRetainsContiguousPayloadsAndTheFollowingFrame) {
  const auto bytes = wire("\0\0\0\0\3abc\0\0\0\0\1z");
  for (size_t split = 0; split <= 8; ++split) {
    SCOPED_TRACE(split);
    auto pipe = sync::mpsc::channel<Bytes>(3);
    ASSERT_TRUE(pipe.first.try_send(bytes.slice(0, split)));
    ASSERT_TRUE(pipe.first.try_send(Bytes()));
    ASSERT_TRUE(pipe.first.try_send(bytes.slice_from(split)));
    pipe.first.close();
    auto input = _::frames(http::Body::from_channel(std::move(pipe.second)), 3);
    auto first = input.next_result().await();
    ASSERT_TRUE(first && first.unwrap());
    const auto &payload = first.unwrap().unwrap();
    EXPECT_EQ(payload, Bytes::from("abc"));
    if (split <= 5 || split == 8) EXPECT_EQ(payload.data(), bytes.data() + 5);
    auto second = input.next_result().await();
    ASSERT_TRUE(second && second.unwrap());
    EXPECT_EQ(second.unwrap().unwrap().data(), bytes.data() + 13);
    EXPECT_EQ(second.unwrap().unwrap(), Bytes::from("z"));
    EXPECT_FALSE(input.next().await());
  }
}

TEST_F(GrpcFraming, CancellingAfterEveryByteDetachesTheWaiterAndRetainsProgress) {
  int            wakes = 0;
  PromiseContext cx(
    PromiseWaker::create_with_wake_cb([](void *arg) { ++*static_cast<int *>(arg); }, &wakes));
  auto       pipe  = sync::mpsc::channel<http::Result<Bytes>>(1);
  auto       body  = http::Body::from_stream(stream::from_receiver(std::move(pipe.second)));
  auto       input = _::frames(std::move(body), 4);
  const auto bytes = wire("\0\0\0\0\4abcd");
  for (size_t i = 0; i + 1 < bytes.size(); ++i) {
    ASSERT_TRUE(pipe.first.try_send(ok(bytes.slice(i, 1))));
    auto next = xpp::_::_extract_node(input.next());
    ASSERT_FALSE(next->poll(cx));
  }
  ASSERT_TRUE(pipe.first.try_send(ok(bytes.slice_from(bytes.size() - 1))));
  pipe.first.close();
  loop.run(RunMode::NoWait);
  EXPECT_EQ(wakes, 0);
  auto item = input.next_result().await();
  ASSERT_TRUE(item && item.unwrap());
  EXPECT_EQ(item.unwrap().unwrap(), Bytes::from("abcd"));
  EXPECT_FALSE(input.next().await());
}

TEST_F(GrpcFraming, PackedFramesYieldAndResumeAtTheNextPrefix) {
  const size_t count = 2 * xpp::_::StreamBudget::kOperations + 1;
  Vec<uint8_t> bytes;
  bytes.resize(count * 6, 0);
  for (size_t i = 0; i < count; ++i) {
    bytes[6 * i + 4] = 1;
    bytes[6 * i + 5] = static_cast<uint8_t>(i);
  }
  const auto packed = Bytes::from(std::move(bytes));
  size_t     seen   = 0;
  auto       input  = _::frames(http::Body::from(packed), 1).filter([&](const Result<Bytes> &item) {
    if (!item || item->size() != 1 || seen >= count) return true;
    EXPECT_EQ(item->data(), packed.data() + 6 * seen + 5);
    EXPECT_EQ((*item)[0], static_cast<uint8_t>(seen));
    ++seen;
    return false;
  });
  ASSERT_FALSE(timeout(0, input.next()).await());
  // The body spent one operation delivering the packed chunk.
  EXPECT_EQ(seen, xpp::_::StreamBudget::kOperations - 1);
  auto end = timeout(2000, input.next()).await();
  ASSERT_TRUE(end);
  EXPECT_FALSE(end.unwrap());
  EXPECT_EQ(seen, count);
}

TEST_F(GrpcFraming, InvalidPrefixesFailBeforeWaitingForPayloadAndReleaseTheBody) {
  const struct {
    Bytes prefix;
    Code  code;
  } cases[] = {
    {wire("\1\0\0\0\1"), Code::Unimplemented},
    {wire("\2\0\0\0\1"), Code::Internal},
    {wire("\0\0\0\0\4"), Code::ResourceExhausted},
    {wire("\0\xff\xff\xff\xff"), Code::ResourceExhausted},
  };
  for (const auto &item : cases) {
    auto pipe = sync::mpsc::channel<Bytes>(1);
    ASSERT_TRUE(pipe.first.try_send(item.prefix));
    auto input   = _::frames(http::Body::from_channel(std::move(pipe.second)), 3);
    auto failure = timeout(0, input.next_result()).await();
    ASSERT_TRUE(failure && failure.unwrap().is_err());
    EXPECT_EQ(failure.unwrap().unwrap_err().code(), item.code);
    auto late = pipe.first.try_send(Bytes::from("late"));
    ASSERT_TRUE(late.is_err());
    EXPECT_EQ(late.unwrap_err().kind, sync::mpsc::TrySendError<Bytes>::Closed);
    EXPECT_FALSE(input.next().await());
  }
}

TEST_F(GrpcFraming, EveryTruncationIsInternalOnce) {
  const auto frame = wire("\0\0\0\0\3abc");
  for (size_t len = 1; len < frame.size(); ++len) {
    SCOPED_TRACE(len);
    auto input   = _::frames(http::Body::from(frame.slice(0, len)), 3);
    auto failure = input.next_result().await();
    ASSERT_TRUE(failure.is_err());
    EXPECT_EQ(failure.unwrap_err().code(), Code::Internal);
    EXPECT_FALSE(input.next().await());
    EXPECT_FALSE(input.next().await());
  }
}

TEST_F(GrpcFraming, TransportFailureWinsOverAnIncompleteFrame) {
  for (auto kind : {http::Error::Kind::Io, http::Error::Kind::Timeout}) {
    auto pipe = sync::mpsc::channel<http::Result<Bytes>>(2);
    ASSERT_TRUE(pipe.first.try_send(ok(wire("\0\0\0\0\1x\0\0\0\0\2y"))));
    ASSERT_TRUE(pipe.first.try_send(err(http::Error(kind, String::from_utf8("lost").unwrap()))));
    pipe.first.close();
    auto body  = http::Body::from_stream(stream::from_receiver(std::move(pipe.second)));
    auto input = _::frames(std::move(body), 2);
    auto first = input.next_result().await();
    ASSERT_TRUE(first && first.unwrap());
    EXPECT_EQ(first.unwrap().unwrap(), Bytes::from("x"));
    auto failure = input.next_result().await();
    ASSERT_TRUE(failure.is_err());
    EXPECT_EQ(failure.unwrap_err().code(),
              kind == http::Error::Kind::Timeout ? Code::DeadlineExceeded : Code::Unavailable);
    EXPECT_EQ(failure.unwrap_err().message(), "lost");
    EXPECT_FALSE(input.next().await());
  }
}

TEST_F(GrpcFraming, Http2TransactionDecodesBeforeReadingFinalStatus) {
  http::test::Server server([](http::Request request) {
    EXPECT_EQ(request.version(), http::Version::H2);
    http::HeaderMap trailers;
    _::write_status(trailers, Status());
    return http::Response::builder()
      .header("content-type", "application/grpc+proto")
      .trailers(std::move(trailers))
      .body(request.into_body());
  });

  auto client = http::Client::builder()
                  .http2_prior_knowledge()
                  .proxy("")
                  .timeout(5000)
                  .header("te", "trailers")
                  .header("content-type", "application/grpc+proto")
                  .build();
  ASSERT_TRUE(client);
  auto frame = _::encode_frame(Packet{wire("a\0b")}, 5);
  ASSERT_TRUE(frame);
  auto url   = http::test::url_for(server.port(), "/example.Echo/Call");
  auto reply = client->post(url, std::move(frame).unwrap()).await();
  ASSERT_TRUE(reply);
  auto input   = _::frames(reply->into_body(), 5);
  auto payload = input.next_result().await();
  ASSERT_TRUE(payload && payload.unwrap());
  auto decoded = _::decode_message<Packet>(payload.unwrap().unwrap());
  ASSERT_TRUE(decoded);
  EXPECT_EQ(decoded->data, wire("a\0b"));
  EXPECT_FALSE(input.next().await());
  EXPECT_TRUE(
    _::read_status(reply->status_code(), reply->headers(), reply->trailers(), true).is_ok());
}

} // namespace
} // namespace grpc
} // namespace xpp
