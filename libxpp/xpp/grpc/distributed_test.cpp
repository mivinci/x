/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/grpc.h>
#include <xpp/grpc/test/message.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/http/test/server.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/service.h>
#include <xpp/stream.h>
#include <xpp/string.h>
#include <xpp/sync/mpsc.h>
#include <xpp/test.h>
#include <xpp/tracing.h>
#include <xpp/vec.h>

#include <x/base/error.h>

namespace xpp {
namespace grpc {
namespace {

namespace tr = xpp::tracing;
using test::Message;
using Reply = Result<Message>;

constexpr char kCollect[] = "/pkg.Echo/Collect";
constexpr char kWatch[]   = "/pkg.Echo/Watch";
constexpr char kChat[]    = "/pkg.Echo/Chat";
constexpr char kPing[]    = "/pkg.Echo/Ping";

struct RpcSpan {
  tr::Context      context;
  String           method;
  Option<uint64_t> status;
  unsigned         closes = 0;

  void expect_open() const {
    EXPECT_FALSE(status);
    EXPECT_EQ(closes, 0u);
  }
};

RpcSpan *find_span(Vec<RpcSpan> &spans, tr::SpanId id) {
  for (auto &rpc : spans)
    if (rpc.context.span_id == id) return &rpc;
  return nullptr;
}

struct Layer {
  Vec<RpcSpan> &spans;

  void on_new_span(const tr::SpanData &span) {
    EXPECT_NE(span.name, "http.client");
    EXPECT_NE(span.name, "http.server");
    if (span.name != "grpc.client" && span.name != "grpc.server") return;
    EXPECT_EQ(span.service, "service");
    EXPECT_EQ(span.name,
              span.context.role() == tr::SpanRole::GrpcServer ? "grpc.server" : "grpc.client");
    EXPECT_EQ(find_span(spans, span.context.span_id), nullptr);
    RpcSpan rpc;
    rpc.context = span.context;
    for (const auto &field : span.fields) {
      if (field.key != "rpc.method") continue;
      ASSERT_EQ(field.value.kind(), tr::Kind::String);
      const auto text   = field.value.as_string();
      auto       method = String::from_utf8(text.data(), text.size());
      ASSERT_TRUE(method);
      rpc.method = std::move(*method);
    }
    spans.push(std::move(rpc));
  }

  void on_record(tr::SpanId id, tr::Fields fields) {
    auto *rpc = find_span(spans, id);
    if (!rpc) return;
    for (const auto &field : fields) {
      if (field.key != "rpc.grpc.status_code") continue;
      ASSERT_EQ(field.value.kind(), tr::Kind::U64);
      rpc->expect_open();
      rpc->status = field.value.as_u64();
    }
  }

  void on_close(tr::SpanId id) {
    if (auto *rpc = find_span(spans, id)) ++rpc->closes;
  }
};

tr::Subscriber observe(Vec<RpcSpan> &spans) {
  auto built = tr::registry().distributed("service").with(Layer{spans}).build();
#if X_TRACING
  EXPECT_TRUE(built);
#else
  EXPECT_TRUE(built.is_err());
  if (!built) EXPECT_EQ(built.unwrap_err().raw_xerrno(), xErrno_NotSupported);
#endif
  return std::move(built).unwrap_or(tr::Subscriber{});
}

Stream<Message> two_messages() {
  auto queue = sync::mpsc::channel<Message>(2);
  EXPECT_TRUE(queue.first.try_send(Message{Bytes::from("first")}));
  EXPECT_TRUE(queue.first.try_send(Message{Bytes::from("last")}));
  queue.first.close();
  return stream::from_receiver(std::move(queue.second));
}

class GrpcDistributed : public xpp::test::Fixture {
protected:
  // The caller-driven runtime runs both endpoints and all span callbacks on this thread.
  Vec<RpcSpan>       spans;
  Runtime runtime = Runtime::builder().subscriber(observe(spans)).build().expect("runtime setup");
  http::test::Server h2;
  tr::Span           caller;

  void set_up() override {
    caller = runtime.block_on([] { return tr::span("caller"); });
    ASSERT_EQ(caller.context().trace_context().valid(), X_TRACING != 0);
  }

  Result<Channel> connect(Server &server) {
    return runtime.block_on([&] {
      h2 = http::test::Server([&](http::ServerBuilder &b) { b.router(server.router()); });
      http::ClientBuilder builder;
      builder.proxy("").max_connections_per_origin(1).timeout(5000);
      return Channel::connect(h2.url(), std::move(builder));
    });
  }

  void read(Messages<Message> &replies, const char *expected) {
    auto item = runtime.block_on([&] { return replies.next_result().instrument(caller); });
    ASSERT_TRUE(item);
    if (!expected) {
      EXPECT_FALSE(*item);
      return;
    }
    ASSERT_TRUE(*item);
    EXPECT_EQ(item->unwrap().data, Bytes::from(expected));
  }

  void expect_active(const char *method, tr::SpanRole role = tr::SpanRole::GrpcServer) {
    const auto current = tr::current_context();
    if (!X_TRACING) {
      EXPECT_EQ(current.span_id, 0u);
      return;
    }
    const auto *rpc = find_span(spans, current.span_id);
    ASSERT_NE(rpc, nullptr);
    EXPECT_EQ(rpc->method, method);
    EXPECT_EQ(current.role(), role);
    rpc->expect_open();
  }

  void expect_rpc(size_t index, const char *method, const tr::Span &parent, Code code) {
    SCOPED_TRACE(method);
    if (!X_TRACING) {
      EXPECT_TRUE(spans.empty());
      return;
    }
    ASSERT_LE(index + 2, spans.len());
    const auto &client = spans[index].context;
    const auto &server = spans[index + 1].context;
    EXPECT_EQ(client.role(), tr::SpanRole::GrpcClient);
    EXPECT_EQ(server.role(), tr::SpanRole::GrpcServer);
    EXPECT_FALSE(client.remote_parent());
    EXPECT_TRUE(server.remote_parent());
    EXPECT_EQ(client.parent_id, parent.id());
    EXPECT_EQ(server.parent_id, client.span_id);
    const auto trace = parent ? parent.context().trace_context() : client.trace_context();
    EXPECT_TRUE(trace.sampled());
    for (size_t i = index; i < index + 2; ++i) {
      const auto &rpc  = spans[i];
      const auto  wire = rpc.context.trace_context();
      EXPECT_TRUE(wire.valid());
      EXPECT_EQ(wire.trace_id_high, trace.trace_id_high);
      EXPECT_EQ(wire.trace_id_low, trace.trace_id_low);
      EXPECT_EQ(wire.flags, trace.flags);
      EXPECT_EQ(wire.span_id, rpc.context.span_id);
      EXPECT_NE(wire.span_id, parent.id());
      EXPECT_EQ(rpc.method, method);
      ASSERT_TRUE(rpc.status);
      EXPECT_EQ(rpc.status.unwrap(), static_cast<unsigned>(code));
      EXPECT_EQ(rpc.closes, 1u);
    }
  }
};

TEST_F(GrpcDistributed, ClientAndServerStreamsAreSiblingsThroughFinalStatus) {
  Server server;
  server.method<Message, Message, true, false>(kCollect, [this](Messages<Message> input) {
    return std::move(input)
      .fold(0,
            [this](int count, Reply item) {
              expect_active(kCollect);
              EXPECT_TRUE(item && item->data == Bytes::from(count ? "last" : "first"));
              return count + 1;
            })
      .then([](int count) {
        EXPECT_EQ(count, 2);
        return Message{Bytes::from("done")};
      });
  });
  server.method<Message, Message, false, true>(kWatch, [this](Message) {
    return two_messages().map([this](Message item) {
      expect_active(kWatch);
      return item;
    });
  });
  auto client = connect(server);
  ASSERT_TRUE(client);
  auto reply = runtime.block_on(
    [&] { return client->unary<Message>(kCollect, two_messages()).instrument(caller); });
  ASSERT_TRUE(reply);
  EXPECT_EQ(reply->data, Bytes::from("done"));
  auto replies = client->streaming<Message>(kWatch, Message{});
  read(replies, "first");
  read(replies, "last");
  read(replies, nullptr);
  EXPECT_EQ(spans.len(), X_TRACING ? 4u : 0u);
  expect_rpc(0, kCollect, caller, Code::Ok);
  expect_rpc(2, kWatch, caller, Code::Ok);
}

TEST_F(GrpcDistributed, RejectBeforeAdmissionRecordsOneServerStatusWithoutLeakingUnknownPaths) {
  Server server;
  server.method<Message, Message, false, false>(kPing, [](Message item) {
    ADD_FAILURE() << "invalid request reached handler";
    return item;
  });
  auto channel = connect(server);
  ASSERT_TRUE(channel);
  auto client = http::Client::builder().proxy("").http2_prior_knowledge().timeout(5000).build();
  ASSERT_TRUE(client);
  const struct {
    const char *path;
    const char *key;
    const char *value;
    Code        expected;
  } cases[] = {{kPing, "grpc-timeout", "bogus", Code::InvalidArgument},
               {kPing, "broken-bin", "!", Code::InvalidArgument},
               {kPing, "content-type", "application/json", Code::Unknown},
               {"/private/secret", "te", "trailers", Code::Unimplemented}};
  for (const auto &item : cases) {
    SCOPED_TRACE(item.key);
    auto request = http::Request::builder();
    request.method(http::Method::Post)
      .url(http::test::url_for(h2.port(), item.path))
      .header("traceparent", "00-123456789abcdef0123456789abcdef0-1111222233334444-01")
      .header(item.key, item.value);
    if (item.expected != Code::Unknown) request.header("content-type", "application/grpc");
    auto result = runtime.block_on([&] {
      return tr::in_scope(tr::Subscriber{}, [&] { return client->send(request.body().unwrap()); });
    });
    if (item.expected == Code::Unknown) {
      ASSERT_TRUE(result.is_err());
      ASSERT_TRUE(result.unwrap_err().status());
      EXPECT_EQ(result.unwrap_err().status().unwrap(), http::StatusCode::UnsupportedMediaType);
    } else {
      ASSERT_TRUE(result);
      auto status = result->header("grpc-status");
      ASSERT_TRUE(status);
      EXPECT_EQ(status.unwrap(), item.expected == Code::Unimplemented ? "12" : "3");
    }
    if (!X_TRACING) continue;
    ASSERT_EQ(spans.len(), 1u);
    const auto &rejected = spans[0];
    EXPECT_EQ(rejected.context.role(), tr::SpanRole::GrpcServer);
    EXPECT_EQ(rejected.context.parent_id, UINT64_C(0x1111222233334444));
    EXPECT_EQ(rejected.method, item.expected == Code::Unimplemented ? "_OTHER" : kPing);
    ASSERT_TRUE(rejected.status);
    EXPECT_EQ(rejected.status.unwrap(), static_cast<unsigned>(item.expected));
    EXPECT_EQ(rejected.closes, 1u);
    spans.clear();
  }
}

TEST_F(GrpcDistributed, RejectedSiblingLeavesDuplexAndNextRootIsolated) {
  Server server;
  server.policy(ServicePolicy().concurrency_limit(1).load_shed());
  server.method<Message, Message, true, true>(kChat, [this](Messages<Message> input) {
    return std::move(input).map([this](Reply item) {
      expect_active(kChat);
      return item;
    });
  });
  server.method<Message, Message, false, false>(kPing, [this](Message item) {
    expect_active(kPing);
    return item;
  });
  auto client = connect(server);
  ASSERT_TRUE(client);
  auto upload = sync::mpsc::channel<Message>(1);
  ASSERT_TRUE(upload.first.try_send(Message{Bytes::from("first")}));
  unsigned    callbacks = 0;
  CallOptions options;
  options.on_headers = [&](Metadata) {
    expect_active(kChat, tr::SpanRole::GrpcClient);
    EXPECT_EQ(callbacks++, 0u);
  };
  options.on_trailers = [&](Metadata) {
    expect_active(kChat, tr::SpanRole::GrpcClient);
    EXPECT_EQ(callbacks++, 1u);
  };
  auto replies = client->streaming<Message>(kChat, stream::from_receiver(std::move(upload.second)),
                                            std::move(options));
  ASSERT_NO_FATAL_FAILURE(read(replies, "first"));
  EXPECT_EQ(callbacks, 1u);
  // The first echo proves that the duplex call owns the only server permit.
  auto rejected =
    runtime.block_on([&] { return client->unary<Message>(kPing, Message{}).instrument(caller); });
  ASSERT_TRUE(rejected.is_err());
  EXPECT_EQ(rejected.unwrap_err().code(), Code::ResourceExhausted);
  expect_rpc(2, kPing, caller, Code::ResourceExhausted);
  if (X_TRACING) {
    ASSERT_EQ(spans.len(), 4u);
    spans[0].expect_open();
    spans[1].expect_open();
  }
  ASSERT_TRUE(upload.first.try_send(Message{Bytes::from("last")}));
  upload.first.close();
  ASSERT_NO_FATAL_FAILURE(read(replies, "last"));
  EXPECT_EQ(callbacks, 1u);
  // Start the next call on the same task and channel, just outside the caller's scope.
  auto next = runtime.block_on([&] {
    return replies.next_result().instrument(caller).then([&](Result<Option<Message>> end) {
      EXPECT_TRUE(end && !*end);
      EXPECT_EQ(callbacks, 2u);
      expect_rpc(0, kChat, caller, Code::Ok);
      EXPECT_FALSE(tr::current_span());
      caller.finish();
      return client->unary<Message>(kPing, Message{Bytes::from("new")});
    });
  });
  ASSERT_TRUE(next);
  EXPECT_EQ(next->data, Bytes::from("new"));
  ASSERT_EQ(spans.len(), X_TRACING ? 6u : 0u);
  expect_rpc(4, kPing, {}, Code::Ok);
  if (X_TRACING) {
    const auto previous = caller.context().trace_context();
    const auto fresh    = spans[4].context.trace_context();
    EXPECT_TRUE(fresh.trace_id_high != previous.trace_id_high ||
                fresh.trace_id_low != previous.trace_id_low);
  }
}

} // namespace
} // namespace grpc
} // namespace xpp
