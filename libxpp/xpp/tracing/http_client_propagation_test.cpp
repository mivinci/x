/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <cstdio>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/event.h>
#include <xpp/http/client.h>
#include <xpp/http/proxy.h>
#include <xpp/http/test/evil_server.h>
#include <xpp/http/test/server.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>
#include <xpp/sync/mpsc.h>
#include <xpp/sys/mutex.h>
#include <xpp/tracing/span.h>
#include <xpp/vec.h>

#include <x/base/trace.h>
#ifdef X_HAS_HTTP3
#include <x/quic/test_cert.h>
#endif

namespace xpp {
namespace http {
namespace {

namespace tr = xpp::tracing;

Request supplied(String url) {
  return Request::builder()
    .url(std::move(url))
    .header("TraceParent", "first")
    .header("traceparent", "second")
    .header("TraceState", "other=first")
    .header("tracestate", "other=second")
    .body()
    .unwrap();
}

TEST(HttpClientPropagation, LocalSubscriberPreservesSuppliedHeaders) {
  EventLoop    loop;
  WaitScope    scope(loop);
  HeaderMap    seen;
  test::Server server([&](Request request) {
    seen = request.headers();
    return Response::ok();
  });
  auto         client   = Client::builder().proxy("").timeout(5000).build().unwrap();
  auto         local    = tr::registry().build().unwrap();
  auto         response = tr::in_scope(local, [&] { return client.send(supplied(server.url())); });
  ASSERT_TRUE(response.await().is_ok());
  ASSERT_EQ(seen.get_all("traceparent").size(), 2u);
  ASSERT_EQ(seen.get_all("tracestate").size(), 2u);
  EXPECT_EQ(seen.get("traceparent").unwrap(), "first");
  EXPECT_EQ(seen.get("tracestate").unwrap(), "other=first");
}

#if X_TRACING

struct Attempt {
  tr::Context context;
  String      method;
  String      error;
  uint64_t    status  = 0;
  uint64_t    resends = 0;
  unsigned    closed  = 0;

  void update(tr::Fields fields) {
    for (const auto &field : fields) {
      if (field.key == "http.request.method" || field.key == "error.type") {
        auto  value = field.value.as_string();
        auto &out   = field.key == "http.request.method" ? method : error;
        out         = String::from_utf8(value.data(), value.size()).unwrap();
      } else if (field.key == "http.response.status_code") {
        status = field.value.as_u64();
      } else if (field.key == "http.request.resend_count") {
        resends = field.value.as_u64();
      } else {
        ADD_FAILURE() << "Unexpected HTTP client field";
      }
    }
  }
};

struct Observed {
  Vec<Attempt>      attempts;
  Vec<xTraceRecord> native;
  Vec<xTraceRecord> ends;
};

struct ClientLayer {
  Arc<sys::Mutex<Observed>> log;

  void on_new_span(const tr::SpanData &span) {
    if (span.name != "http.client") return;
    EXPECT_EQ(span.context.role(), tr::SpanRole::HttpClient);
    Attempt item;
    item.context = span.context;
    item.update(span.fields);
    log->lock()->attempts.push(std::move(item));
  }
  void on_record(tr::SpanId id, tr::Fields fields) {
    auto data = log->lock();
    for (auto &item : data->attempts)
      if (item.context.span_id == id) item.update(fields);
  }
  void on_close(tr::SpanId id) {
    auto data = log->lock();
    for (auto &item : data->attempts)
      if (item.context.span_id == id) ++item.closed;
  }
  void on_runtime(const xTraceRecord &record) {
    if (record.kind == xTraceKind_HttpRequestBegin || record.kind == xTraceKind_HttpRequestEnd)
      log->lock()->native.push(record);
    if (record.kind == xTraceKind_SpanEnd) log->lock()->ends.push(record);
  }
};

class ClientPropagation : public ::testing::Test {
protected:
  EventLoop                 loop;
  WaitScope                 scope{loop};
  Arc<sys::Mutex<Observed>> log = Arc<sys::Mutex<Observed>>::make();
  tr::Subscriber            subscriber =
    tr::registry().distributed("client").with(ClientLayer{log}).build().unwrap();

  Observed snapshot() {
    EXPECT_TRUE(subscriber.flush().await().is_ok());
    return *log->lock();
  }

  void check_wire(const HeaderMap &headers, const tr::Context &context) {
    ASSERT_EQ(headers.get_all("traceparent").size(), 1u);
    char expected[56];
    ASSERT_TRUE(tr::format_traceparent(context.trace_context(), expected));
    EXPECT_EQ(headers.get("traceparent").unwrap(), expected);
  }
};

TEST_F(ClientPropagation, RedirectsKeepRootTraceAndStripPropagationAfterOriginChange) {
  Vec<HeaderMap> seen;
  test::Server   other([&](Request request) {
    seen.push(request.headers());
    if (seen.len() == 3)
      return Response::builder().status(StatusCode::Found).header("Location", "/last").body();
    return Response::builder().status(StatusCode::ServiceUnavailable).body();
  });
  test::Server   first([&](Request request) {
    seen.push(request.headers());
    auto location = seen.len() == 1 ? String::from_utf8("/second").unwrap() : other.url();
    return Response::builder()
      .status(StatusCode::Found)
      .header(String::from_utf8("Location").unwrap(), std::move(location))
      .body();
  });
  auto           client = Client::builder()
                  .proxy("")
                  .http1_only()
                  .timeout(5000)
                  .header("traceparent", "default")
                  .header("tracestate", "default=value")
                  .error_for_status(false)
                  .build()
                  .unwrap();
  auto pending = tr::in_scope(subscriber, [&] {
    return client.send(supplied(test::url_for(first.port(), "/secret?token=private")));
  });
  ASSERT_EQ(log->lock()->attempts.len(), 1u);
  auto response = pending.await();
  ASSERT_TRUE(response);
  EXPECT_EQ(response->status_code(), 503);
  ASSERT_EQ(seen.len(), 4u);
  auto data = snapshot();
  ASSERT_EQ(data.attempts.len(), 4u);
  ASSERT_EQ(data.native.len(), 8u);
  auto root = data.attempts[0].context.trace_context();
  ASSERT_TRUE(root.valid());
  for (size_t i = 0; i < seen.len(); ++i) {
    const auto &item = data.attempts[i];
    const auto  wire = item.context.trace_context();
    EXPECT_EQ(wire.trace_id_high, root.trace_id_high);
    EXPECT_EQ(wire.trace_id_low, root.trace_id_low);
    EXPECT_EQ(item.context.parent_id, 0u);
    for (size_t j = 0; j < i; ++j)
      EXPECT_NE(item.context.span_id, data.attempts[j].context.span_id);
    EXPECT_EQ(item.resends, i);
    EXPECT_EQ(item.method, "GET");
    EXPECT_EQ(item.status, i < 3 ? 302u : 503u);
    EXPECT_EQ(item.error, i < 3 ? "" : "503");
    EXPECT_EQ(item.closed, 1u);
    if (i < 2)
      check_wire(seen[i], item.context);
    else
      EXPECT_FALSE(seen[i].contains("traceparent"));
    EXPECT_FALSE(seen[i].contains("tracestate"));
    const auto &begin = data.native[i * 2];
    const auto &end   = data.native[i * 2 + 1];
    EXPECT_EQ(begin.kind, xTraceKind_HttpRequestBegin);
    EXPECT_EQ(end.kind, xTraceKind_HttpRequestEnd);
    EXPECT_EQ(begin.subject, end.subject);
    EXPECT_EQ(begin.trace_id, item.context.trace_id);
    EXPECT_EQ(begin.span_id, item.context.span_id);
    EXPECT_EQ(end.span_id, item.context.span_id);
    EXPECT_EQ(end.value, item.status);
  }
}

TEST_F(ClientPropagation, UnsampledTraceStillPropagates) {
  auto unsampled =
    tr::registry().distributed("client").sample(0).with(ClientLayer{log}).build().unwrap();
  HeaderMap    seen;
  test::Server server([&](Request request) {
    seen = request.headers();
    return Response::ok();
  });
  auto         client = Client::builder().proxy("").timeout(5000).build().unwrap();
  auto pending = tr::in_scope(unsampled, [&] { return client.send(supplied(server.url())); });
  ASSERT_TRUE(pending.await());
  ASSERT_EQ(seen.get_all("traceparent").size(), 1u);
  auto wire = tr::parse_traceparent(seen.get("traceparent").unwrap());
  ASSERT_TRUE(wire);
  EXPECT_FALSE(wire.unwrap().sampled());
  EXPECT_FALSE(seen.contains("tracestate"));
  ASSERT_TRUE(unsampled.flush().await());
  auto data = *log->lock();
  EXPECT_TRUE(data.attempts.empty());
  EXPECT_TRUE(data.native.empty());
}

TEST_F(ClientPropagation, ReverseProxyReplacesInboundAndDefaultHeaders) {
  HeaderMap    seen;
  test::Server server([&](Request request) {
    seen = request.headers();
    return Response::ok();
  });
  auto         client = Client::builder()
                  .proxy("")
                  .timeout(5000)
                  .header("traceparent", "old")
                  .header("tracestate", "stale=yes")
                  .build()
                  .unwrap();
  auto proxy   = ReverseProxy::builder().upstream(server.url()).client(client).build().unwrap();
  auto parent  = tr::in_scope(subscriber, [] { return tr::span("caller"); });
  auto pending = parent.in_scope([&] { return proxy(supplied(String::from_utf8("/").unwrap())); });
  ASSERT_TRUE(pending.await());
  auto data = snapshot();
  ASSERT_EQ(data.attempts.len(), 1u);
  EXPECT_EQ(data.attempts[0].context.parent_id, parent.id());
  check_wire(seen, data.attempts[0].context);
  EXPECT_FALSE(seen.contains("tracestate"));
}

TEST_F(ClientPropagation, ForwardProxyFollowsTheOriginForBothW3cFields) {
  auto remote = tr::parse_traceparent("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");
  ASSERT_TRUE(remote);
  const char     state[] = "rojo=00f067aa0ba902b7,congo=t61rcWkgMzE";
  auto           parent  = tr::Span::from_remote(subscriber, remote.unwrap(), state, "incoming");
  Vec<HeaderMap> seen;
  test::Server   proxy([&](Request request) {
    seen.push(request.headers());
    if (seen.len() < 3)
      return Response::builder()
        .status(StatusCode::Found)
        .header("Location", seen.len() == 1 ? "/next" : "http://other.invalid/end")
        .body();
    return Response::ok();
  });
  auto client  = Client::builder().proxy(proxy.url()).no_proxy("").timeout(5000).build().unwrap();
  auto pending = parent.in_scope([&] {
    return client.send(supplied(String::from_utf8("http://origin.invalid/path").unwrap()));
  });
  parent.finish();
  ASSERT_TRUE(pending.await());
  auto data = snapshot();
  ASSERT_EQ(data.attempts.len(), 3u);
  ASSERT_EQ(seen.len(), 3u);
  for (size_t i = 0; i < 2; ++i) {
    EXPECT_EQ(data.attempts[i].context.parent_id, parent.id());
    ASSERT_NO_FATAL_FAILURE(check_wire(seen[i], data.attempts[i].context));
    EXPECT_TRUE(
      seen[i].get("traceparent").unwrap().starts_with("00-4bf92f3577b34da6a3ce929d0e0e4736-"));
    ASSERT_EQ(seen[i].get_all("tracestate").size(), 1u);
    EXPECT_EQ(seen[i].get("tracestate").unwrap(), state);
  }
  EXPECT_NE(data.attempts[0].context.span_id, data.attempts[1].context.span_id);
  EXPECT_EQ(data.attempts[2].context.parent_id, parent.id());
  EXPECT_FALSE(seen[2].contains("traceparent"));
  EXPECT_FALSE(seen[2].contains("tracestate"));
}

TEST_F(ClientPropagation, RemoteHttp2SessionUsesTheSubmittingWorkersParent) {
  HeaderMap    seen;
  test::Server server([&](Request request) {
    seen = request.headers();
    return Response::ok();
  });
  auto         runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto         workers = runtime.executors();
  auto         client  = Client::builder()
                  .proxy("")
                  .http2_prior_knowledge()
                  .max_connections(1)
                  .timeout(5000)
                  .build()
                  .unwrap();
  auto send = [](const Client &client, String url, tr::Span parent) {
    return parent.in_scope([&] { return client.get(std::move(url)); });
  };
  auto warm = workers[0].spawn(send, client, server.url(), tr::Span()).join().await();
  ASSERT_TRUE(warm);
  ASSERT_EQ(warm->version(), Version::H2);
  auto parent   = tr::in_scope(subscriber, [] { return tr::span("caller"); });
  auto response = workers[1].spawn(send, client, server.url(), parent).join().await();
  ASSERT_TRUE(response);
  // Headers may wake the caller before the owner has finished the stream.
  auto owner = workers[0].spawn([] { return xTraceThreadId(); }).join().await();
  auto data  = snapshot();
  ASSERT_EQ(data.attempts.len(), 1u);
  ASSERT_EQ(data.native.len(), 2u);
  EXPECT_EQ(data.native[0].thread_id, owner);
  EXPECT_EQ(data.native[0].span_id, data.attempts[0].context.span_id);
  EXPECT_EQ(data.attempts[0].context.parent_id, parent.id());
  check_wire(seen, data.attempts[0].context);
}

// Consume the peer's SETTINGS and any connection-level frames up to HEADERS.
void expect_request_stream(net::TcpStream &peer, uint8_t id) {
  for (;;) {
    uint8_t header[9];
    auto    received = timeout(5000, io::read_exact(peer, header, sizeof(header))).await();
    ASSERT_TRUE(received && received.unwrap());
    size_t  length = (header[0] << 16) | (header[1] << 8) | header[2];
    uint8_t payload[1024];
    ASSERT_LE(length, sizeof(payload));
    if (length) {
      auto body = timeout(5000, io::read_exact(peer, payload, length)).await();
      ASSERT_TRUE(body && body.unwrap());
    }
    if (header[3] != 1) continue;
    EXPECT_EQ(header[8], id);
    return;
  }
}

TEST_F(ClientPropagation, RefusedHttp2StreamRetriesWithASibling) {
  auto listener = net::TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto client  = Client::builder().proxy("").http2_prior_knowledge().timeout(5000).build().unwrap();
  auto parent  = tr::in_scope(subscriber, [] { return tr::span("caller"); });
  auto pending = parent.in_scope(
    [&] { return client.get(test::url_for(listener.local_addr().unwrap().port())); });
  auto accepted = timeout(5000, listener.accept()).await();
  ASSERT_TRUE(accepted && accepted.unwrap());
  auto   &peer = accepted.unwrap()->first;
  uint8_t preface[24];
  auto    received = timeout(5000, io::read_exact(peer, preface, sizeof(preface))).await();
  ASSERT_TRUE(received && received.unwrap());
  ASSERT_NO_FATAL_FAILURE(expect_request_stream(peer, 1));
  // Empty SETTINGS followed by RST_STREAM(1, REFUSED_STREAM).
  const uint8_t refuse[] = {0, 0, 0, 4, 0, 0, 0, 0, 0, 0, 0, 4, 3, 0, 0, 0, 0, 1, 0, 0, 0, 7};
  ASSERT_TRUE(io::write_all(peer, refuse, sizeof(refuse)).await());
  ASSERT_NO_FATAL_FAILURE(expect_request_stream(peer, 3));
  // HEADERS with END_HEADERS | END_STREAM and the static HPACK entry for :status 200.
  const uint8_t ok[] = {0, 0, 1, 1, 5, 0, 0, 0, 3, 0x88};
  ASSERT_TRUE(io::write_all(peer, ok, sizeof(ok)).await());
  ASSERT_TRUE(pending.await());
  auto data = snapshot();
  ASSERT_EQ(data.attempts.len(), 2u);
  const auto &first  = data.attempts[0];
  const auto &second = data.attempts[1];
  EXPECT_NE(first.context.span_id, second.context.span_id);
  EXPECT_EQ(first.context.parent_id, parent.id());
  EXPECT_EQ(second.context.parent_id, parent.id());
  EXPECT_EQ(first.closed, 1u);
  EXPECT_EQ(first.error, "refused");
  EXPECT_EQ(second.resends, 1u);
  EXPECT_EQ(second.closed, 1u);
  EXPECT_EQ(second.status, 200u);
  EXPECT_TRUE(second.error.empty());
}

#ifdef X_HAS_HTTP3
TEST_F(ClientPropagation, Http3UsesMergedRequestFields) {
  quic_test::Certificate cert;
  ASSERT_TRUE(cert.create());
  HeaderMap    seen;
  test::Server server([&](ServerBuilder &builder) {
    builder.tls(net::TlsConfig::server(Path(cert.cert), Path(cert.key)).with_skip_verify(true))
      .http3()
      .route("GET /", [&](Request request) {
        seen = request.headers();
        return Response::ok();
      });
  });
  char         url[64];
  std::snprintf(url, sizeof(url), "https://127.0.0.1:%u/", static_cast<unsigned>(server.port()));
  auto client =
    Client::builder().proxy("").http3_only().tls(cert.cert).timeout(5000).build().unwrap();
  auto pending = tr::in_scope(
    subscriber, [&] { return client.send(supplied(String::from_utf8(url).unwrap())); });
  auto response = pending.await();
  ASSERT_TRUE(response);
  EXPECT_EQ(response->version(), Version::H3);
  auto data = snapshot();
  ASSERT_EQ(data.attempts.len(), 1u);
  check_wire(seen, data.attempts[0].context);
  EXPECT_FALSE(seen.contains("tracestate"));
}
#endif

TEST_F(ClientPropagation, OrdinaryHttpInsideRpcGetsItsOwnSpanEvenWithGrpcHeaders) {
  Vec<HeaderMap> seen;
  test::Server   server([&](Request request) {
    seen.push(request.headers());
    return Response::ok();
  });
  auto           client = Client::builder()
                  .proxy("")
                  .http2_prior_knowledge()
                  .timeout(5000)
                  .header("Content-Type", "application/grpc")
                  .build()
                  .unwrap();
  auto rpc      = tr::Span::create(subscriber, {}, tr::Metadata(tr::Level::Info), "grpc.client", {},
                                   tr::SpanRole::GrpcClient);
  auto pending  = rpc.in_scope([&] { return client.post(server.url()); });
  auto response = pending.await();
  ASSERT_TRUE(response);
  EXPECT_EQ(response->version(), Version::H2);
  ASSERT_EQ(seen.len(), 1u);
  EXPECT_TRUE(rpc.fields().view().empty());

  auto ordinary = Request::builder()
                    .url(server.url())
                    .header("content-type", "application/grpc-web")
                    .body()
                    .unwrap();
  ASSERT_TRUE(rpc.in_scope([&] { return client.send(std::move(ordinary)); }).await());
  auto named = tr::in_scope(subscriber, [] { return tr::span("grpc.client"); });
  ASSERT_TRUE(named.in_scope([&] { return client.post(server.url()); }).await());
  auto data = snapshot();
  ASSERT_EQ(seen.len(), 3u);
  ASSERT_EQ(data.attempts.len(), 3u);
  EXPECT_EQ(data.attempts[0].context.parent_id, rpc.id());
  EXPECT_EQ(data.attempts[1].context.parent_id, rpc.id());
  EXPECT_EQ(data.attempts[2].context.parent_id, named.id());
  for (size_t i = 0; i < seen.len(); ++i)
    check_wire(seen[i], data.attempts[i].context);
  rpc.finish();
}

TEST_F(ClientPropagation, DropThenClientShutdownRetiresLateCancellationOnce) {
  auto chunks = sync::mpsc::channel<Bytes>(1);
  ASSERT_TRUE(chunks.first.try_send(Bytes::from("open")));
  test::Server server(
    [&](Request) { return Response::ok(Body::from_channel(std::move(chunks.second))); });
  auto client = Client::builder().proxy("").timeout(5000).build().unwrap();
  {
    auto response = tr::in_scope(subscriber, [&] { return client.get(server.url()); }).await();
    ASSERT_TRUE(response);
    auto data = snapshot();
    ASSERT_EQ(data.attempts.len(), 1u);
    EXPECT_EQ(data.attempts[0].closed, 0u);
  }
  // Dropping the body queued cancellation. Destroy first, then dispatch that task.
  client = Client();
  chunks.first.close();
  test::Server next([](Request) { return Response::ok(); });
  auto         replacement = Client::builder().proxy("").timeout(5000).build().unwrap();
  // Also drop a pending send, then drive the same loop through a fresh transfer.
  {
    auto dropped = tr::in_scope(subscriber, [&] { return replacement.get(next.url()); });
  }
  ASSERT_TRUE(replacement.get(next.url()).await());
  auto data = snapshot();
  ASSERT_EQ(data.attempts.len(), 2u);
  EXPECT_EQ(data.attempts[0].closed, 1u);
  EXPECT_EQ(data.attempts[0].status, 200u);
  EXPECT_EQ(data.attempts[0].error, "cancelled");
  EXPECT_EQ(data.attempts[1].closed, 1u);
  EXPECT_EQ(data.attempts[1].error, "cancelled");
  ASSERT_EQ(data.native.len(), 4u);
  EXPECT_EQ(data.native[1].value, 0u);
  EXPECT_EQ(data.native[3].value, 0u);
  ASSERT_EQ(data.ends.len(), 2u);
  EXPECT_EQ(data.ends[0].value, 0u);
  EXPECT_EQ(data.ends[1].value, 0u);
}

TEST_F(ClientPropagation, TruncatedBodyAndRejectedSubmissionEachCloseOnce) {
  test::EvilSpec spec;
  spec.body      = Bytes::from("incomplete");
  spec.send_only = 3;
  test::EvilServer server(spec);
  auto             client = Client::builder().proxy("").timeout(5000).build().unwrap();
  auto             response =
    tr::in_scope(subscriber, [&] { return client.get(test::url_for(server.port())); }).await();
  ASSERT_TRUE(response);
  EXPECT_TRUE(response->bytes().await().is_err());
  auto rejected = tr::in_scope(subscriber, [&] { return client.get("invalid://host/"); }).await();
  ASSERT_TRUE(rejected.is_err());
  auto data = snapshot();
  ASSERT_EQ(data.attempts.len(), 2u);
  EXPECT_EQ(data.attempts[0].status, 200u);
  EXPECT_EQ(data.attempts[0].error, "transport");
  EXPECT_EQ(data.attempts[0].closed, 1u);
  EXPECT_EQ(data.attempts[1].status, 0u);
  EXPECT_EQ(data.attempts[1].error, "request");
  EXPECT_EQ(data.attempts[1].closed, 1u);
  EXPECT_EQ(data.native.len(), 2u);
}

TEST_F(ClientPropagation, RedirectLimitRetainsTheLastReceivedStatus) {
  test::Server server([](Request) {
    return Response::builder().status(StatusCode::Found).header("Location", "/again").body();
  });
  auto         client = Client::builder().proxy("").max_redirects(1).timeout(5000).build().unwrap();
  auto         result = tr::in_scope(subscriber, [&] { return client.get(server.url()); }).await();
  ASSERT_TRUE(result.is_err());
  EXPECT_TRUE(result.unwrap_err().is_redirect());
  auto data = snapshot();
  ASSERT_EQ(data.attempts.len(), 2u);
  EXPECT_EQ(data.attempts[0].status, 302u);
  EXPECT_TRUE(data.attempts[0].error.empty());
  EXPECT_EQ(data.attempts[1].status, 302u);
  EXPECT_EQ(data.attempts[1].error, "redirect");
  EXPECT_EQ(data.attempts[1].closed, 1u);
}

#endif // X_TRACING

} // namespace
} // namespace http
} // namespace xpp
