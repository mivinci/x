/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <cstdio>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/grpc.h>
#include <xpp/grpc/test/message.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/http/test/server.h>
#include <xpp/net/tls.h>
#include <xpp/promise.h>
#include <xpp/stream.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task.h>

#if !defined(_WIN32) && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
#include <x/quic/test_cert.h>
#endif

namespace xpp {
namespace grpc {
namespace {

using test::Message;
using Reply              = Result<Message>;
constexpr char kMethod[] = "/example.Lookup/Get";

class GrpcUnary : public ::testing::Test {
protected:
  EventLoop loop;
  WaitScope wait{loop};

  Channel connect(const http::test::Server &server) {
    auto builder = http::Client::builder();
    builder.proxy("").max_connections(1).timeout(5000);
    return Channel::connect(server.url(), std::move(builder)).unwrap();
  }
};

TEST_F(GrpcUnary, FinalStatusWinsOverACompleteProtobufMessage) {
  http::test::Server server([](http::Request req) {
    auto reply = http::Response::builder();
    reply.header("content-type", "application/grpc+proto");
    http::HeaderMap fields;
    if (req.url() == "/missing") return reply.body(Bytes::from("\0\0\0\0\0", 5));
    if (req.url() == "/early") return reply.header("grpc-status", "7").body();
    if (req.url() == "/proxy") {
      fields.insert("grpc-status", "5");
      return reply.status(503).trailers(std::move(fields)).body();
    }
    if (req.url() == "/http") return reply.status(503).body();
    fields.insert("grpc-status", req.url() == "/late" ? "15" : "0");
    reply.trailers(std::move(fields));
    if (req.url() == "/empty") return reply.body();
    return reply.body(http::test::payload_of(req.url() == "/extra" ? 10 : 5, 0));
  });
  auto               client = connect(server);
  const struct {
    const char *path;
    Code        code;
  } cases[] = {{"/missing", Code::Unknown}, {"/early", Code::PermissionDenied},
               {"/late", Code::DataLoss},   {"/empty", Code::Internal},
               {"/extra", Code::Internal},  {"/proxy", Code::NotFound},
               {"/http", Code::Unavailable}};
  for (const auto &item : cases) {
    SCOPED_TRACE(item.path);
    auto reply = client.unary<Message>(item.path, Message{}).await();
    ASSERT_TRUE(reply.is_err());
    EXPECT_EQ(reply.unwrap_err().code(), item.code);
    EXPECT_TRUE(client.unary<Message>("/ok", Message{}).await());
  }
}

TEST_F(GrpcUnary, HeadersAndTrailersKeepDuplicateAndEmptyBinaryMetadata) {
  Server rpc;
  int    calls = 0;
  rpc.method<Message, Message, false, false>(kMethod, [&](Context &ctx, Message msg) {
    ++calls;
    EXPECT_TRUE(service_deadline_ns());
    EXPECT_TRUE(ctx.headers().insert("x-meta", "first"));
    EXPECT_TRUE(ctx.headers().insert("x-meta", "second"));
    auto values = ctx.metadata().get_all_bin("x-id-bin");
    EXPECT_EQ(values.len(), 2u);
    for (const auto &value : values)
      EXPECT_TRUE(ctx.trailers().insert_bin("x-id-bin", value));
    return task::yield_now().then([msg, &ctx] {
      EXPECT_TRUE(ctx.trailers().insert("x-meta", "last"));
      return msg;
    });
  });
  http::test::Server server([&](http::ServerBuilder &b) { b.router(rpc.router()); });
  CallOptions        options;
  options.timeout_ms = 4000;
  ASSERT_TRUE(options.metadata.insert_bin("x-id-bin", Bytes()));
  ASSERT_TRUE(options.metadata.insert_bin("x-id-bin", Bytes::from("\xff\0", 2)));
  int phase          = 0;
  options.on_headers = [&](Metadata fields) {
    EXPECT_EQ(phase++, 0);
    EXPECT_EQ(fields.get_all("x-meta").size(), 2u);
    const auto meta = fields.get("x-meta");
    ASSERT_TRUE(meta) << "Missing x-meta header";
    EXPECT_EQ(meta.unwrap(), "first");
  };
  options.on_trailers = [&](Metadata fields) {
    EXPECT_EQ(phase++, 1);
    const auto meta = fields.get("x-meta");
    ASSERT_TRUE(meta) << "Missing x-meta trailer";
    EXPECT_EQ(meta.unwrap(), "last");
    auto ids = fields.get_all_bin("x-id-bin");
    ASSERT_EQ(ids.len(), 2u);
    EXPECT_TRUE(ids[0].empty());
    EXPECT_EQ(ids[1], Bytes::from("\xff\0", 2));
  };
  auto pending =
    connect(server).unary<Message>(kMethod, Message{Bytes::from("data")}, std::move(options));
  EXPECT_EQ(calls, 0);
  auto result = pending.await();
  ASSERT_TRUE(result);
  EXPECT_EQ(result->data, Bytes::from("data"));
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(phase, 2);
}

TEST_F(GrpcUnary, RejectsBadEnvelopeAndUnsupportedCodecBeforeDispatch) {
  Server rpc;
  rpc.max_message_size(8);
  rpc.method<Message, Message, false, false>(kMethod, [](Message msg) {
    ADD_FAILURE() << "unexpected handler invocation";
    return msg;
  });
  http::test::Server server([&](http::ServerBuilder &b) { b.router(rpc.router()); });
  auto               http =
    http::Client::builder().proxy("").http2_prior_knowledge().timeout(5000).build().unwrap();
  auto url = http::test::url_for(server.port(), kMethod);
  const struct {
    const char *type;
    const char *data;
    size_t      size;
    const char *status;
  } cases[] = {{"application/grpc", "", 0, "13"},
               {"application/grpc", "\0\0\0\0\x09", 5, "8"},
               {"application/grpc", "\0\0\0\0\1\xff", 6, "13"},
               {"application/grpc", "\1\0\0\0\0", 5, "12"},
               {"application/grpc", "\0\0\0\0\0\0\0\0\0\0", 10, "13"},
               {"application/grpc+json", "", 0, nullptr}};
  for (auto item : cases) {
    auto request = http::Request::builder()
                     .method(http::Method::Post)
                     .url(url)
                     .header("te", "trailers")
                     .header("content-type", item.type)
                     .body(Bytes::from(item.data, item.size));
    ASSERT_TRUE(request);
    auto reply = http.send(std::move(request).unwrap()).await();
    if (item.status) {
      ASSERT_TRUE(reply);
      ASSERT_TRUE(reply->header("grpc-status"));
      EXPECT_EQ(reply->header("grpc-status").unwrap(), item.status);
    } else {
      ASSERT_FALSE(reply);
      ASSERT_TRUE(reply.unwrap_err().status());
      EXPECT_EQ(reply.unwrap_err().status().unwrap(), http::StatusCode::UnsupportedMediaType);
    }
  }
}

TEST_F(GrpcUnary, LimitsApplyToBufferedAndStreamingUploads) {
  Server rpc;
  rpc.method<Message, Message, false, false>(kMethod, [](Message message) { return message; });
  http::test::Server server([&](http::ServerBuilder &b) { b.router(rpc.router()); });
  auto               channel = connect(server);
  Message            message{Bytes::from("abc")};
  CallOptions        options;
  options.max_message_size = 4;
  auto rejected            = channel.unary<Message>(kMethod, message, options).await();
  ASSERT_FALSE(rejected);
  EXPECT_EQ(rejected.unwrap_err().code(), Code::ResourceExhausted);
  auto pipe = sync::mpsc::channel<Message>(1);
  ASSERT_TRUE(pipe.first.try_send(message));
  pipe.first.close();
  auto stream   = stream::from_receiver(std::move(pipe.second));
  auto uploaded = channel.unary<Message>(kMethod, std::move(stream), options).await();
  ASSERT_FALSE(uploaded);
  EXPECT_EQ(uploaded.unwrap_err().code(), Code::ResourceExhausted);
  options.max_message_size = 5;
  EXPECT_TRUE(channel.unary<Message>(kMethod, message, options).await());
}

#if !defined(_WIN32) && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
TEST_F(GrpcUnary, NegotiatesHttp2WithACustomTrustRoot) {
  quic_test::Certificate cert;
  ASSERT_TRUE(cert.create());
  Server rpc;
  rpc.method<Message, Message, false, false>(kMethod, [](Message message) { return message; });
  http::test::Server server([&](http::ServerBuilder &b) {
    // One-way TLS. Only the client verifies a certificate in this fixture.
    b.tls(net::TlsConfig::server(cert.cert, cert.key).with_skip_verify(true)).router(rpc.router());
  });
  char               origin[64];
  std::snprintf(origin, sizeof(origin), "https://127.0.0.1:%u",
                static_cast<unsigned>(server.port()));
  auto builder = http::Client::builder();
  builder.proxy("").tls(cert.cert).timeout(5000);
  auto channel = Channel::connect(origin, std::move(builder));
  ASSERT_TRUE(channel);
  auto reply = channel->unary<Message>(kMethod, Message{Bytes::from("tls")}).await();
  ASSERT_TRUE(reply) << reply.unwrap_err().message();
  EXPECT_EQ(reply->data, Bytes::from("tls"));
}
#endif

} // namespace
} // namespace grpc
} // namespace xpp
