/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "otlp.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <thread>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/http/client.h>
#include <xpp/http/method.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/test/server.h>
#include <xpp/io/error.h>
#include <xpp/promise.h>
#include <xpp/serde/protobuf.h>
#include <xpp/span.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/field.h>
#include <xpp/tracing/span.h>
#include <xpp/tracing/subscriber.h>
#include <xpp/tracing/trace_context.h>
#include <xpp/vec.h>

#include <x/base/error.h>
#include <x/base/time.h>

namespace tr   = xpp::tracing;
namespace http = xpp::http;
using xpp::Bytes;
using xpp::Vec;
using xpp::io::ErrorKind;

static_assert(!std::is_copy_constructible<tr::Otlp>::value, "OTLP layer owns the worker");
static_assert(std::is_move_constructible<tr::Otlp>::value, "OTLP layer must be movable");

#if !X_TRACING

TEST(OtlpTest, RegistrationRequiresTracing) {
  auto result = tr::registry().with(tr::otlp("http://localhost:4318")).build();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().raw_xerrno(), xErrno_NotSupported);
}

#else

namespace {

// Decode the actual HTTP body independently of the producer's message definitions.
struct WireField {
  uint32_t number  = 0;
  uint32_t type    = 0;
  uint64_t integer = 0;
  Bytes    data;
};

struct Wire {
  Vec<WireField> fields;

  size_t count(uint32_t number) const {
    size_t n = 0;
    for (const auto &field : fields) {
      if (field.number == number) ++n;
    }
    return n;
  }

  WireField at(uint32_t number, size_t index = 0) const {
    for (const auto &field : fields) {
      if (field.number != number) continue;
      if (index == 0) return field;
      --index;
    }
    ADD_FAILURE() << "Missing protobuf field " << number;
    return {};
  }

  Wire message(uint32_t number, size_t index = 0) const;
  Wire attribute(const char *key) const;
};

} // namespace

namespace xpp {
namespace serde {
namespace protobuf {

template <> struct Codec<Wire> {
  static bool read(_::Reader &in, uint32_t tag, Wire &message) {
    WireField field;
    field.number = tag >> 3;
    field.type   = tag & 7;
    uint32_t fixed;
    switch (tag & 7) {
    case 0:
      if (!in.field(field.integer, _::Varint{})) return false;
      break;
    case 1:
      if (!in.field(field.integer, _::Fixed{})) return false;
      break;
    case 2:
      if (!in.field(field.data, _::Delimited{})) return false;
      break;
    case 5:
      if (!in.field(fixed, _::Fixed{})) return false;
      field.integer = fixed;
      break;
    default:
      return false;
    }
    message.fields.push(std::move(field));
    return true;
  }
};

} // namespace protobuf
} // namespace serde
} // namespace xpp

namespace {

Wire decode(const Bytes &body) {
  auto message = xpp::serde::protobuf::decode<Wire>(body);
  EXPECT_TRUE(message.is_ok());
  return message ? std::move(*message) : Wire{};
}

Wire Wire::message(uint32_t number, size_t index) const {
  return decode(at(number, index).data);
}

Wire Wire::attribute(const char *key) const {
  for (size_t i = 0; i < count(9); ++i) {
    auto pair = message(9, i);
    if (pair.at(1).data == Bytes::from(key)) return pair.message(2);
  }
  ADD_FAILURE() << "Missing span attribute " << key;
  return {};
}

uint64_t read_id(const Bytes &bytes, size_t offset = 0) {
  if (bytes.size() < offset + 8) {
    ADD_FAILURE() << "Truncated identifier";
    return 0;
  }
  uint64_t id = 0;
  for (size_t i = 0; i < 8; ++i)
    id = (id << 8) | bytes[offset + i];
  return id;
}

http::Response respond(uint16_t status = 200, Bytes body = {}) {
  return http::Response::builder()
    .status(status)
    .header("content-type", "application/x-protobuf")
    .body(std::move(body));
}

tr::Context context(uint64_t id, tr::SpanRole role = tr::SpanRole::Internal, uint8_t flags = 1) {
  return tr::Context(7, tr::TraceContext(0x0123456789abcdef, 0xfedcba9876543210, id, flags),
                     0x8877665544332211, true, role);
}

void emit(tr::Otlp &layer, uint64_t id) {
  layer.on_new_span(tr::SpanData(context(id), "work", {}, xMonoNs(), "svc"));
  layer.on_close(id);
}

TEST(OtlpTest, ValidatesConfigAndOnlyAdmitsSampledDistributedSpans) {
  for (const char *url : {"", "ftp://localhost", "http://", "http://host:0", "http://user@host",
                          "http://bad host", "https://host:bad", "http://host/trace#fragment"}) {
    auto opened = tr::otlp(url).open();
    ASSERT_TRUE(opened.is_err()) << url;
    EXPECT_EQ(opened.unwrap_err().kind(), ErrorKind::InvalidInput);
  }
  const char *origin = "http://localhost:4318";
  EXPECT_TRUE(tr::otlp(origin).capacity(0, 1).open().is_err());
  EXPECT_TRUE(tr::otlp(origin).capacity(1, 0).open().is_err());
  EXPECT_TRUE(tr::otlp(origin).batch(0).open().is_err());
  EXPECT_TRUE(tr::otlp(origin).timeout(0).open().is_err());
  auto layer = tr::otlp(origin);
  ASSERT_TRUE(layer.open().is_ok());
  auto duplicate = layer.open();
  ASSERT_TRUE(duplicate.is_err());
  EXPECT_EQ(duplicate.unwrap_err().kind(), ErrorKind::AlreadyExists);
  layer.on_new_span(tr::SpanData(tr::Context(1, 1), "local", {}, xMonoNs()));
  layer.on_new_span(
    tr::SpanData(context(2, tr::SpanRole::Internal, 0), "off", {}, xMonoNs(), "svc"));
  layer.on_close(1);
  layer.on_close(2);
  EXPECT_TRUE(layer.flush().await().is_ok());
  EXPECT_TRUE(layer.close().await().is_ok());
  EXPECT_EQ(layer.stats().accepted, 0u);
  EXPECT_EQ(layer.stats().dropped, 0u);
}

TEST(OtlpTest, RegistryExportsRealTraceAndRetainsFieldsAcrossFlush) {
  xpp::EventLoop     loop;
  xpp::WaitScope     scope(loop);
  Vec<Bytes>         bodies;
  http::test::Server server([&](http::Request req) {
    EXPECT_EQ(req.method(), http::Method::Post);
    EXPECT_EQ(req.url(), "/v1/traces");
    const auto type = req.headers().get("content-type");
    EXPECT_TRUE(type && type.unwrap() == "application/x-protobuf");
    EXPECT_FALSE(req.headers().contains("traceparent"));
    return req.into_body().bytes().then([&](http::Result<Bytes> body) {
      return std::move(body).map([&](Bytes data) {
        bodies.push(std::move(data));
        return respond();
      });
    });
  });

  auto built = tr::registry().distributed("checkout").with(tr::otlp(server.url())).build();
  ASSERT_TRUE(built.is_ok());
  const auto    &subscriber = *built;
  const uint64_t before     = xWallMs() * 1000000;
  tr::Context    parent;
  tr::Context    child;
  tr::in_scope(subscriber, [&] {
    auto root = tr::span("http.client");
    parent    = root.context();
    root.in_scope([&] {
      char    name[]  = "read";
      char    key[]   = "key";
      char    value[] = "before";
      uint8_t raw[]   = {0, 0xff, 7};
      auto    span    = tr::span(name, {{key, value},
                                        {"raw", xpp::Span<const uint8_t>(raw, 3)},
                                        {"ok", false},
                                        {"invalid", tr::Text("x\xff", 2)},
                                        {"big", UINT64_MAX},
                                        {"n", 1}});
      child           = span.context();
      span.record({{"n", -9}, {"n", -42}, {"new", value}, {"ratio", 1.5}});
      name[0] = key[0] = value[0] = 'X';
      raw[1]                      = 0;
    });
    EXPECT_TRUE(subscriber.flush().await().is_ok());
    EXPECT_EQ(bodies.len(), 1u);
    root.record("last", 0);
  });
  ASSERT_TRUE(subscriber.close().await().is_ok());
  const uint64_t after = (xWallMs() + 1) * 1000000;
  ASSERT_EQ(bodies.len(), 2u);
  const auto group    = decode(bodies[0]).message(1);
  const auto resource = group.message(1).message(1);
  EXPECT_EQ(resource.at(1).data, Bytes::from("service.name"));
  EXPECT_EQ(resource.message(2).at(1).data, Bytes::from("checkout"));
  const auto scopes = group.message(2);
  EXPECT_EQ(scopes.message(1).at(1).data, Bytes::from("xpp"));
  ASSERT_EQ(scopes.count(2), 1u);
  const auto first = scopes.message(2);
  const auto trace = child.trace_context();
  EXPECT_EQ(first.at(1).data.size(), 16u);
  EXPECT_EQ(read_id(first.at(1).data), trace.trace_id_high);
  EXPECT_EQ(read_id(first.at(1).data, 8), trace.trace_id_low);
  EXPECT_EQ(first.at(2).data.size(), 8u);
  EXPECT_EQ(read_id(first.at(2).data), child.span_id);
  EXPECT_EQ(read_id(first.at(4).data), parent.span_id);
  EXPECT_EQ(first.at(5).data, Bytes::from("read"));
  EXPECT_EQ(first.at(7).type, 1u);
  EXPECT_EQ(first.at(8).type, 1u);
  EXPECT_GE(first.at(7).integer, before);
  EXPECT_GE(first.at(8).integer, first.at(7).integer);
  EXPECT_LE(first.at(8).integer, after);
  EXPECT_EQ(first.at(16).integer, 0x100u | trace.flags);
  EXPECT_EQ(first.at(16).type, 5u);
  EXPECT_EQ(first.count(9), 8u);
  EXPECT_EQ(first.attribute("invalid").at(7).data, Bytes::from("x\xff", 2));
  EXPECT_EQ(first.attribute("key").at(1).data, Bytes::from("before"));
  EXPECT_EQ(first.attribute("new").at(1).data, Bytes::from("before"));
  EXPECT_EQ(first.attribute("raw").at(7).data, Bytes::from("\0\xff\x07", 3));
  EXPECT_EQ(first.attribute("ok").at(2).integer, 0u);
  EXPECT_EQ(first.attribute("n").at(3).integer, static_cast<uint64_t>(-42));
  EXPECT_EQ(first.attribute("ratio").at(4).integer, UINT64_C(0x3ff8000000000000));
  EXPECT_EQ(first.attribute("big").at(1).data, Bytes::from("18446744073709551615"));
  const auto root = decode(bodies[1]).message(1).message(2).message(2);
  EXPECT_EQ(root.at(1).data, first.at(1).data);
  EXPECT_EQ(read_id(root.at(2).data), parent.span_id);
  EXPECT_EQ(root.count(4), 0u);
  EXPECT_EQ(root.at(6).integer, 1u);
  EXPECT_EQ(root.attribute("last").at(3).integer, 0u);
  EXPECT_EQ(subscriber.stats().accepted, 2u);
  EXPECT_EQ(subscriber.stats().errors, 0u);
}

TEST(OtlpTest, ConcurrentUpdatesExportInCommitOrderEvenWhenCallbacksArriveInReverse) {
  // Suspend the first producer after it commits the field but before the
  // exporter sees it. A second producer can now commit and publish first.
  struct Gate {
    std::promise<void> &entered;
    std::future<void>  &resume;
    void                on_record(tr::SpanId, tr::Fields fields) {
      if (fields[0].value.as_i64() != 500) return;
      entered.set_value();
      EXPECT_EQ(resume.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    }
  };
  xpp::EventLoop     loop;
  xpp::WaitScope     scope(loop);
  Bytes              payload;
  http::test::Server server([&](http::Request req) {
    return req.into_body().bytes().then([&](http::Result<Bytes> body) {
      return std::move(body).map([&](Bytes bytes) {
        payload = std::move(bytes);
        return respond();
      });
    });
  });
  std::promise<void> entered, resume;
  auto               ready    = entered.get_future();
  auto               released = resume.get_future();
  auto               built    = tr::registry()
                 .distributed("service")
                 .with(Gate{entered, released})
                 .with(tr::otlp(server.url()))
                 .build();
  ASSERT_TRUE(built);
  auto        span = tr::Span::create(*built, {}, tr::Metadata(tr::Level::Info), "get", {},
                                      tr::SpanRole::HttpServer);
  const char *key  = "http.response.status_code";
  std::thread first([&] { span.record(key, 500); });
  const auto  status = ready.wait_for(std::chrono::seconds(5));
  if (status == std::future_status::ready) span.record(key, 200);
  span.finish(200);
  auto closed = built->close();
  resume.set_value();
  first.join();
  ASSERT_EQ(status, std::future_status::ready);
  ASSERT_TRUE(closed.await());
  ASSERT_EQ(built->stats().accepted, 1u);
  EXPECT_EQ(built->stats().dropped, 0u);
  auto fields = span.fields();
  ASSERT_EQ(fields.view().size(), 1u);
  EXPECT_EQ(fields.view()[0].value.as_i64(), 200);
  const auto exported = decode(payload).message(1).message(2).message(2);
  EXPECT_EQ(exported.attribute(key).at(3).integer, 200u);
  EXPECT_EQ(exported.count(15), 0u);
}

TEST(OtlpTest, ExportsHttpClientWithThePropagatedSpanId) {
  xpp::EventLoop     loop;
  xpp::WaitScope     scope(loop);
  tr::TraceContext   propagated;
  Bytes              payload;
  http::test::Server application([&](http::Request req) {
    const auto header = req.headers().get("traceparent");
    if (header) {
      auto parent = tr::parse_traceparent(header.unwrap());
      if (parent) propagated = parent.unwrap();
    }
    return respond(404);
  });
  http::test::Server collector([&](http::Request req) {
    EXPECT_FALSE(req.headers().contains("traceparent"));
    return req.into_body().bytes().then([&](http::Result<Bytes> result) {
      return std::move(result).map([&](Bytes bytes) {
        payload = std::move(bytes);
        return respond();
      });
    });
  });
  auto built  = tr::registry().distributed("frontend").with(tr::otlp(collector.url())).build();
  auto client = http::Client::builder().proxy("").timeout(2000).build();
  ASSERT_TRUE(built.is_ok());
  ASSERT_TRUE(client.is_ok());
  auto response = tr::in_scope(*built, [&] { return client->get(application.url()); }).await();
  EXPECT_TRUE(response.is_err());
  ASSERT_TRUE(built->close().await().is_ok());
  ASSERT_TRUE(propagated.valid());
  EXPECT_EQ(built->stats().accepted, 1u);
  const auto span = decode(payload).message(1).message(2).message(2);
  EXPECT_EQ(read_id(span.at(1).data), propagated.trace_id_high);
  EXPECT_EQ(read_id(span.at(1).data, 8), propagated.trace_id_low);
  EXPECT_EQ(read_id(span.at(2).data), propagated.span_id);
  EXPECT_EQ(span.at(5).data, Bytes::from("http.client"));
  EXPECT_EQ(span.at(6).integer, 3u);
  EXPECT_EQ(span.attribute("http.request.method").at(1).data, Bytes::from("GET"));
  EXPECT_EQ(span.attribute("http.response.status_code").at(3).integer, 404u);
  EXPECT_EQ(span.attribute("error.type").at(1).data, Bytes::from("404"));
  EXPECT_EQ(span.message(15).at(3).integer, 2u);
}

TEST(OtlpTest, BatchesByRoleAndPreservesRemoteParentAndExplicitPath) {
  xpp::EventLoop     loop;
  xpp::WaitScope     scope(loop);
  Vec<Bytes>         requests;
  http::test::Server server([&](http::Request req) {
    EXPECT_EQ(req.url(), "/custom?tenant=test");
    return req.into_body().bytes().then([&](http::Result<Bytes> result) {
      return std::move(result).map([&](Bytes bytes) {
        requests.push(std::move(bytes));
        return respond();
      });
    });
  });
  auto layer = tr::otlp(http::test::url_for(server.port(), "/custom?tenant=test")).batch(3, 60000);
  ASSERT_TRUE(layer.open().is_ok());
  const tr::SpanRole roles[] = {tr::SpanRole::HttpClient, tr::SpanRole::HttpServer,
                                tr::SpanRole::GrpcClient, tr::SpanRole::GrpcServer,
                                tr::SpanRole::SqlClient};
  const size_t       count   = sizeof(roles) / sizeof(roles[0]);
  for (size_t i = 0; i < count; ++i) {
    char         service[] = "shop";
    char         state[]   = "vendor=value";
    tr::SpanData data(context(i + 1, roles[i], 3), "custom", {}, xMonoNs(), service, state);
    layer.on_new_span(data);
    service[0] = state[0] = 'X';
    if (i < 2)
      layer.on_record(
        i + 1, tr::fields({{"http.request.method", "POST"}, {"http.response.status_code", 404}}));
    else if (roles[i] == tr::SpanRole::SqlClient)
      layer.on_record(i + 1, tr::fields({{"db.system.name", "sqlite"}, {"error.type", "decode"}}));
    else
      layer.on_record(i + 1,
                      tr::fields({{"rpc.method", "Cart/Get"}, {"rpc.grpc.status_code", 14}}));
    layer.on_close(i + 1);
  }
  layer.flush();
  auto closed = layer.close();
  ASSERT_TRUE(layer.close().await().is_ok());
  EXPECT_TRUE(closed.await().is_ok());
  ASSERT_EQ(requests.len(), 2u);
  for (size_t i = 0; i < count; ++i) {
    const auto resource = decode(requests[i / 3]).message(1);
    EXPECT_EQ(resource.message(1).message(1).message(2).at(1).data, Bytes::from("shop"));
    const auto group = resource.message(2);
    EXPECT_EQ(group.count(2), i < 3 ? 3u : count - 3);
    const auto span = group.message(2, i % 3);
    EXPECT_EQ(read_id(span.at(2).data), i + 1);
    EXPECT_EQ(span.at(3).data, Bytes::from("vendor=value"));
    EXPECT_EQ(read_id(span.at(4).data), UINT64_C(0x8877665544332211));
    EXPECT_EQ(span.at(6).integer, i % 2 ? 2u : 3u);
    EXPECT_EQ(span.at(16).integer, 0x303u);
    if (i == 1)
      EXPECT_EQ(span.count(15), 0u);
    else
      EXPECT_EQ(span.message(15).at(3).integer, 2u);
  }
}

TEST(OtlpTest, InflightSpansCountAgainstCapacityAndCancelledWaitDoesNotCancelExport) {
  xpp::EventLoop     loop;
  xpp::WaitScope     scope(loop);
  auto               entered = xpp::async<void>();
  auto               release = xpp::async<void>();
  http::test::Server server([&](http::Request req) {
    return req.into_body().bytes().then([&](http::Result<Bytes> body) {
      EXPECT_TRUE(body.is_ok());
      entered.second.resolve();
      return std::move(release.first).then([] {
        return http::Result<http::Response>(xpp::ok, respond());
      });
    });
  });
  auto               layer = tr::otlp(server.url()).capacity(1, 4096);
  ASSERT_TRUE(layer.open().is_ok());
  layer.on_new_span(tr::SpanData(context(1), "active", {}, xMonoNs(), "svc"));
  emit(layer, 2);
  EXPECT_EQ(layer.stats().dropped, 1u);
  layer.on_close(1);
  auto       first   = layer.flush();
  const bool arrived = static_cast<bool>(xpp::timeout(2000, std::move(entered.first)).await());
  EXPECT_TRUE(arrived);
  if (arrived) {
    emit(layer, 3);
    EXPECT_EQ(layer.stats().pending_records, 1u);
    EXPECT_GT(layer.stats().pending_bytes, 0u);
    EXPECT_EQ(layer.stats().dropped, 2u);
    EXPECT_FALSE(xpp::timeout(0, layer.flush()).await());
  }
  auto close = layer.close();
  release.second.resolve();
  ASSERT_TRUE(close.await().is_ok());
  EXPECT_TRUE(first.await().is_ok());
  EXPECT_EQ(layer.stats().accepted, 1u);
  EXPECT_EQ(layer.stats().pending_bytes, 0u);
  EXPECT_EQ(layer.stats().pending_records, 0u);
}

TEST(OtlpTest, OversizeAndUnclosedSpansAreDiscardedOnce) {
  auto layer = tr::otlp("http://localhost:4318").capacity(2, 1024);
  ASSERT_TRUE(layer.open().is_ok());
  char huge[2048] = {};
  layer.on_new_span(tr::SpanData(context(1), tr::Text(huge, sizeof(huge)), {}, xMonoNs(), "svc"));
  layer.on_new_span(tr::SpanData(context(2), "two", {}, xMonoNs(), "svc"));
  layer.on_record(2, tr::fields({{"too.large", tr::Text(huge, sizeof(huge))}}));
  layer.on_close(1);
  layer.on_close(2);
  layer.on_new_span(tr::SpanData(context(3), "three", {}, xMonoNs(), "svc"));
  EXPECT_TRUE(layer.close().await().is_ok());
  layer.on_close(3);
  EXPECT_EQ(layer.stats().accepted, 0u);
  EXPECT_EQ(layer.stats().dropped, 3u);
}

TEST(OtlpTest, TimedDispatchAndConcurrentProducersDrainAfterLastHandleDrops) {
  xpp::EventLoop     loop;
  xpp::WaitScope     scope(loop);
  auto               first    = xpp::async<void>();
  size_t             received = 0;
  http::test::Server server([&](http::Request req) {
    return req.into_body().bytes().then([&](http::Result<Bytes> result) {
      return std::move(result).map([&](Bytes bytes) {
        const auto group = decode(bytes).message(1).message(2);
        if (!received) first.second.resolve();
        received += group.count(2);
        return respond();
      });
    });
  });
  constexpr size_t   workers    = 4;
  constexpr size_t   per_worker = 16;
  auto               drain      = [&] {
    auto layer =
      tr::otlp(server.url()).batch(16, 10).capacity(workers * per_worker + 1, 128 * 1024);
    EXPECT_TRUE(layer.open().is_ok());
    emit(layer, 1);
    // The first incomplete batch must leave without a flush or another span.
    EXPECT_TRUE(xpp::timeout(2000, std::move(first.first)).await());
    std::thread producers[workers];
    for (size_t i = 0; i < workers; ++i) {
      producers[i] = std::thread([&, i] {
        for (size_t j = 0; j < per_worker; ++j) {
          const uint64_t id = 2 + i * per_worker + j;
          layer.on_new_span(tr::SpanData(context(id), "range", {}, xMonoNs(), "svc"));
          layer.on_record(id, tr::fields({{"worker", i}}));
          layer.on_close(id);
        }
      });
    }
    for (auto &producer : producers)
      producer.join();
    EXPECT_EQ(layer.stats().accepted, workers * per_worker + 1);
    EXPECT_EQ(layer.stats().dropped, 0u);
    auto closed = layer.close();
    layer.close();
    return closed;
  }();
  ASSERT_TRUE(drain.await().is_ok());
  EXPECT_EQ(received, workers * per_worker + 1);
}

TEST(OtlpTest, RetryThenPartialRejectionRespectsFlushBoundary) {
  xpp::EventLoop     loop;
  xpp::WaitScope     scope(loop);
  Vec<Bytes>         bodies;
  http::test::Server server([&](http::Request req) {
    return req.into_body().bytes().then([&](http::Result<Bytes> result) {
      return std::move(result).map([&](Bytes bytes) {
        bodies.push(std::move(bytes));
        if (bodies.len() == 1) return respond(408);
        if (bodies.len() == 2) return respond(503);
        if (bodies.len() == 3) return respond(200, Bytes::from("\x0a\x03\x12\x01w", 5));
        return respond(200, Bytes::from("\x0a\x02\x08\x01", 4));
      });
    });
  });
  auto               layer = tr::otlp(server.url()).batch(8, 60000);
  ASSERT_TRUE(layer.open().is_ok());
  emit(layer, 1);
  auto first = layer.flush();
  emit(layer, 2);
  emit(layer, 3);
  auto second = layer.flush();
  ASSERT_TRUE(second.await().is_err());
  EXPECT_TRUE(first.await().is_ok());
  EXPECT_TRUE(layer.close().await().is_err());
  ASSERT_EQ(bodies.len(), 4u);
  EXPECT_EQ(bodies[0], bodies[1]);
  EXPECT_EQ(bodies[0], bodies[2]);
  EXPECT_EQ(decode(bodies[0]).message(1).message(2).count(2), 1u);
  EXPECT_EQ(decode(bodies[3]).message(1).message(2).count(2), 2u);
  EXPECT_EQ(layer.stats().accepted, 3u);
  EXPECT_EQ(layer.stats().errors, 1u);
  EXPECT_EQ(layer.stats().dropped, 1u);
}

TEST(OtlpTest, PermanentFailuresAreStickyAndNotRetried) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  for (uint16_t code : {400, 500, 200}) {
    unsigned           calls = 0;
    http::test::Server server([&](http::Request req) {
      return req.into_body().bytes().then([&](http::Result<Bytes> result) {
        ++calls;
        return std::move(result).map(
          [&](Bytes) { return respond(code, Bytes::from("\x0a\x7f", 2)); });
      });
    });
    auto               layer = tr::otlp(server.url());
    ASSERT_TRUE(layer.open().is_ok());
    emit(layer, 1);
    auto failed = layer.flush().await();
    ASSERT_TRUE(failed.is_err());
    EXPECT_EQ(failed.unwrap_err().kind(), code == 200 ? ErrorKind::InvalidData : ErrorKind::Other);
    EXPECT_TRUE(layer.close().await().is_err());
    EXPECT_EQ(calls, 1u);
    EXPECT_EQ(layer.stats().errors, 1u);
    EXPECT_EQ(layer.stats().dropped, 1u);
    EXPECT_EQ(layer.stats().pending_records, 0u);
  }
}

TEST(OtlpTest, ThrottleBeyondBatchDeadlineSuppressesRetry) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  for (const char *delay : {"60", "Fri, 01 Jan 2100 00:00:00 GMT"}) {
    unsigned           calls = 0;
    http::test::Server server([&](http::Request req) {
      return req.into_body().bytes().then([&](http::Result<Bytes> result) {
        ++calls;
        return std::move(result).map([&](Bytes) {
          return http::Response::builder().status(429).header("Retry-After", delay).body();
        });
      });
    });
    auto               layer = tr::otlp(server.url()).timeout(2000);
    ASSERT_TRUE(layer.open().is_ok());
    emit(layer, 1);
    EXPECT_TRUE(layer.close().await().is_err());
    EXPECT_EQ(calls, 1u);
    EXPECT_EQ(layer.stats().errors, 1u);
    EXPECT_EQ(layer.stats().dropped, 1u);
  }
}

TEST(OtlpTest, StalledResponseTimesOutAndWorkerShutsDown) {
  xpp::EventLoop     loop;
  xpp::WaitScope     scope(loop);
  auto               pending = xpp::async<http::Result<http::Response>>();
  bool               arrived = false;
  http::test::Server server([&](http::Request req) {
    return req.into_body().bytes().then([&](http::Result<Bytes> body) {
      arrived = body.is_ok();
      return std::move(pending.first);
    });
  });
  auto               layer = tr::otlp(server.url()).timeout(300);
  ASSERT_TRUE(layer.open().is_ok());
  emit(layer, 1);
  auto result = xpp::timeout(3000, layer.close()).await();
  EXPECT_TRUE(arrived);
  ASSERT_TRUE(result);
  ASSERT_TRUE(result.unwrap().is_err());
  EXPECT_EQ(result.unwrap().unwrap_err().kind(), ErrorKind::TimedOut);
  EXPECT_EQ(layer.stats().errors, 1u);
  EXPECT_EQ(layer.stats().pending_records, 0u);
}

} // namespace

#endif // X_TRACING
