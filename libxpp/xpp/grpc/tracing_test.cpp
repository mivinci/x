/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/bytes.h>
#include <xpp/fs/file.h>
#include <xpp/grpc.h>
#include <xpp/grpc/test/message.h>
#include <xpp/handle.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/http/test/server.h>
#include <xpp/option.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/task/budget.h>
#include <xpp/test.h>
#include <xpp/tracing.h>

#include <x/base/error.h>
#include <x/base/time.h>
#include <x/json/json.h>

namespace xpp {
namespace grpc {
namespace {

using test::Message;
constexpr char kMethod[] = "/pkg.Echo/Lookup";

#if X_TRACING
struct Rpc {
  uint64_t id = 0, subject = 0, status = UINT64_MAX;
  int64_t  outcome = -1;
  unsigned closes  = 0;
};

struct Layer {
  Span<Rpc> calls;
  size_t    next;

  void on_new_span(const tracing::SpanData &span) {
    ASSERT_LT(next, calls.size());
    EXPECT_EQ(span.name, next % 2 ? "grpc.server" : "grpc.client");
    EXPECT_EQ(span.context.parent_id, 0u);
    EXPECT_NE(span.context.span_id, 0u);
    for (size_t i = 0; i < next; ++i)
      EXPECT_NE(span.context.span_id, calls[i].id);
    calls[next++].id = span.context.span_id;
    for (const auto &field : span.fields) {
      if (field.key != "rpc.method") continue;
      ASSERT_EQ(field.value.kind(), tracing::Kind::String);
      EXPECT_EQ(field.value.as_string(), kMethod);
      return;
    }
    ADD_FAILURE() << "Missing rpc.method";
  }

  void on_record(tracing::SpanId id, tracing::Fields fields) {
    for (const auto &field : fields) {
      if (field.key != "rpc.grpc.status_code") continue;
      ASSERT_EQ(field.value.kind(), tracing::Kind::U64);
      for (auto &call : calls) {
        if (call.id != id) continue;
        EXPECT_EQ(call.status, UINT64_MAX);
        call.status = field.value.as_u64();
      }
    }
  }

  void on_close(tracing::SpanId id) {
    for (auto &call : calls)
      if (call.id == id) ++call.closes;
  }
};

struct FreeJson {
  void deallocate(void *tree, Layout) const noexcept {
    xJsonFree(tree);
  }
};

void check_snapshot(Runtime &runtime, const tracing::FlightRecorder &recorder, Span<Rpc> calls) {
  auto scratch = xpp::test::temp_dir();
  REQUIRE(scratch) << scratch.unwrap_err();
  const auto name = std::string(scratch->to_c_string().unwrap().c_str()) + "/grpc-" +
                    std::to_string(xMonoNs()) + ".json";
  const auto path_text = String::from_utf8(name.c_str());
  ASSERT_TRUE(path_text) << "Invalid UTF-8 in trace snapshot path";
  const auto path = PathBuf::from_string(*path_text);
  ASSERT_TRUE(runtime.block_on([&] { return recorder.snapshot(path); }));
  auto data = runtime.block_on([&] { return fs::read(path); });
  EXPECT_TRUE(runtime.block_on([&] { return fs::remove_file(path); }));
  ASSERT_TRUE(data);
  auto *root = xJsonParseCopy(reinterpret_cast<const char *>(data->data()), data->len());
  OwnedHandle<FreeJson> owner(root);
  ASSERT_NE(root, nullptr);
  auto *events = xJsonObjectGet(root, "traceEvents");
  ASSERT_TRUE(events && xJsonType(events) == XJSON_ARRAY);
  size_t records = 0;
  for (int i = 0, count = xJsonArraySize(events); i < count; ++i) {
    auto *args = xJsonObjectGet(xJsonArrayGet(events, i), "args");
    ASSERT_NE(args, nullptr);
    auto text = [args](const char *key) {
      auto *field = xJsonObjectGet(args, key);
      return field && xJsonType(field) == XJSON_STRING ? xJsonString(field) : "";
    };
    tracing::Text kind = text("kind");
    if (kind != "service.begin" && kind != "service.end") continue;
    ++records;
    const auto id      = std::strtoull(text("span_id"), nullptr, 16);
    const auto subject = std::strtoull(text("subject"), nullptr, 16);
    ASSERT_NE(id, 0u);
    ASSERT_NE(subject, 0u);
    for (auto &call : calls) {
      if (call.id != id) continue;
      if (kind == "service.begin") {
        for (const auto &other : calls)
          EXPECT_NE(subject, other.subject);
        EXPECT_EQ(call.subject, 0u);
        call.subject = subject;
      } else {
        EXPECT_EQ(call.subject, subject);
        EXPECT_EQ(call.outcome, -1);
        auto *value = xJsonObjectGet(args, "value");
        ASSERT_TRUE(value && xJsonType(value) == XJSON_INT);
        call.outcome = xJsonInt(value);
      }
    }
  }
  EXPECT_EQ(records, 2 * calls.size());
  // Each exchange begins with the client. Only the middle client drops before final status.
  const Code codes[]    = {Code::NotFound, Code::NotFound, Code::Cancelled,
                           Code::Ok,       Code::Ok,       Code::Ok};
  const int  outcomes[] = {1, 1, 6, 0, 0, 0};
  for (size_t i = 0; i < calls.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(calls[i].closes, 1u);
    EXPECT_EQ(calls[i].status, static_cast<unsigned>(codes[i]));
    EXPECT_EQ(calls[i].outcome, outcomes[i]);
  }
}
#endif

TEST(GrpcTracing, RejectionAndDroppedStreamLeaveTheNextCallClean) {
  auto recorder = tracing::flight_recorder();
#if X_TRACING
  Rpc  calls[6];
  auto built = tracing::registry().with(Layer{calls, 0}).with(recorder).build();
  ASSERT_TRUE(built);
  auto runtime = Runtime::builder().subscriber(*built).build().expect("runtime setup");
#else
  auto built = tracing::registry().with(recorder).build();
  ASSERT_TRUE(built.is_err());
  EXPECT_EQ(built.unwrap_err().raw_xerrno(), xErrno_NotSupported);
  auto runtime = Runtime::builder().build().expect("runtime setup");
#endif
  Server server;
  server.method<Message, Message, false, false>(kMethod, [](Message request) {
    const auto id = tracing::current_span().id();
    EXPECT_EQ(tracing::current_span().name(), X_TRACING ? "grpc.server" : "");
    EXPECT_EQ(id != 0, X_TRACING != 0);
    return task::yield_now().then([id, request]() -> Result<Message> {
      EXPECT_EQ(tracing::current_span().id(), id);
      if (request.data.empty()) return err(Status(Code::NotFound));
      return ok(request);
    });
  });
  http::test::Server h2;
  auto               client = runtime.block_on([&] {
    h2 = http::test::Server([&](http::ServerBuilder &b) { b.router(server.router()); });
    http::ClientBuilder builder;
    builder.proxy("");
    return Channel::connect(h2.url(), std::move(builder));
  });
  ASSERT_TRUE(client);
  auto done = runtime.block_on([&] {
    auto exchange =
      client->unary<Message>(kMethod, Message{})
        .then([&](Result<Message> reply) {
          EXPECT_TRUE(reply.is_err() && reply.unwrap_err().code() == Code::NotFound);
          EXPECT_FALSE(tracing::current_span());
          // Drop the cursor after the message, before polling for final status.
          return client->streaming<Message>(kMethod, Message{Bytes::from("drop")}).next_result();
        })
        .then([&](Result<Option<Message>> first) {
          EXPECT_TRUE(first && *first && first->unwrap().data == Bytes::from("drop"));
          EXPECT_FALSE(tracing::current_span());
          return client->unary<Message>(kMethod, Message{Bytes::from("after")});
        })
        .then([](Result<Message> reply) {
          EXPECT_TRUE(reply && reply->data == Bytes::from("after"));
          EXPECT_FALSE(tracing::current_span());
        });
    return timeout(5000, std::move(exchange));
  });
  ASSERT_TRUE(done);
#if X_TRACING
  check_snapshot(runtime, recorder, calls);
#else
  EXPECT_EQ(recorder.counters().recorded, 0u);
#endif
}

} // namespace
} // namespace grpc
} // namespace xpp
