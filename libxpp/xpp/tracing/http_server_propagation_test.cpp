/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <xpp/http/server.h>

#if X_TRACING

#include <cstddef>
#include <cstdio>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/http/body.h>
#include <xpp/http/client.h>
#include <xpp/http/header.h>
#include <xpp/http/proxy.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>
#include <xpp/http/test/server.h>
#include <xpp/http/version.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
#include <xpp/string.h>
#include <xpp/sync/mpsc.h>
#include <xpp/sys/mutex.h>
#include <xpp/tracing/span.h>
#include <xpp/tracing/trace_context.h>
#include <xpp/tuple.h>
#include <xpp/vec.h>

#ifdef X_HAS_HTTP3
#include <xpp/net/tls.h>
#include <xpp/path.h>

#include <x/quic/test_cert.h>
#endif

namespace xpp {
namespace http {
namespace {

namespace tr = xpp::tracing;

constexpr char kSampled[]   = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
constexpr char kUnsampled[] = "00-11112222333344445555666677778888-9999aaaabbbbcccc-00";

struct Spans {
  Vec<tr::SpanId>  servers;
  Vec<tr::Context> clients;
  Vec<tr::SpanId>  cancelled;
  Vec<tr::SpanId>  succeeded;
};

struct ServerLayer {
  Arc<sys::Mutex<Spans>>                  spans;
  sync::mpsc::UnboundedSender<tr::SpanId> closed;

  void on_new_span(const tr::SpanData &span) {
    if (span.context.role() == tr::SpanRole::HttpServer)
      spans->lock()->servers.push(span.context.span_id);
    if (span.context.role() == tr::SpanRole::HttpClient) spans->lock()->clients.push(span.context);
  }
  void on_close(tr::SpanId id) {
    closed.send(id);
  }
  void on_record(tr::SpanId id, tr::Fields fields) {
    for (const auto &field : fields) {
      if (field.key == "error.type" && field.value.as_string() == "cancelled")
        spans->lock()->cancelled.push(id);
      if (field.key == "http.response.status_code" && field.value.as_u64() == 200)
        spans->lock()->succeeded.push(id);
    }
  }
};

class HttpServerPropagation : public ::testing::Test {
protected:
  EventLoop loop;
  WaitScope scope{loop};

  Client client = Client::builder().proxy("").http1_only().timeout(5000).build().unwrap();

  Arc<sys::Mutex<Spans>>                      spans  = Arc<sys::Mutex<Spans>>::make();
  decltype(sync::mpsc::channel<tr::SpanId>()) closed = sync::mpsc::channel<tr::SpanId>();

  // Only the listener captures this subscriber. The external client sends its headers verbatim.
  template <class Handler>
  test::Server listen(Handler handler, double rate = 1.0,
                      tr::RemoteParent policy = tr::RemoteParent::Continue) {
    auto subscriber = tr::registry()
                        .distributed("service", policy)
                        .sample(rate)
                        .with(ServerLayer{spans, closed.first})
                        .build()
                        .unwrap();
    return tr::in_scope(subscriber, [&] { return test::Server(std::move(handler)); });
  }

  void expect_close(tr::SpanId id) {
    auto event = timeout(5000, closed.second.recv()).await();
    ASSERT_TRUE(event && event.unwrap());
    EXPECT_EQ(event.unwrap().unwrap(), id);
  }
};

Request incoming(String url, const char *parent, const char *state, const char *more = nullptr) {
  RequestBuilder request;
  request.url(std::move(url)).header("TraceParent", parent).header("TraceState", state);
  if (more) request.header("tracestate", more);
  return request.body().unwrap();
}

void expect_descendant(tr::TraceContext trace, tr::TraceContext parent) {
  EXPECT_TRUE(trace.valid());
  EXPECT_EQ(trace.trace_id_high, parent.trace_id_high);
  EXPECT_EQ(trace.trace_id_low, parent.trace_id_low);
  EXPECT_EQ(trace.sampled(), parent.sampled());
  EXPECT_NE(trace.span_id, parent.span_id);
}

void expect_child(const tr::Context &child, tr::TraceContext parent, tr::SpanRole role) {
  expect_descendant(child.trace_context(), parent);
  EXPECT_EQ(child.parent_id, parent.span_id);
  EXPECT_EQ(child.role(), role);
  EXPECT_EQ(child.remote_parent(), role == tr::SpanRole::HttpServer);
}

void expect_root(const tr::Context &server, const tr::TraceContext &previous) {
  auto trace = server.trace_context();
  EXPECT_TRUE(trace.valid());
  EXPECT_TRUE(trace.sampled());
  EXPECT_TRUE(trace.trace_id_high != previous.trace_id_high ||
              trace.trace_id_low != previous.trace_id_low);
  EXPECT_EQ(server.role(), tr::SpanRole::HttpServer);
  EXPECT_FALSE(server.remote_parent());
  EXPECT_EQ(server.parent_id, 0u);
}

TEST_F(HttpServerPropagation, SampledParentSurvivesParallelDownstreamRoutesAndJoin) {
  auto             gate = xpp::async<Result<Response>>();
  Vec<tr::Context> downstream;
  auto             backend = listen([&](Request) {
    downstream.push(tr::current_context());
    EXPECT_EQ(tr::current_span().tracestate(), tr::Text("one=a,two=b"));
    // Neither request can finish until both have reached this listener.
    if (downstream.len() == 1) return std::move(gate.first);
    gate.second.resolve(Result<Response>(ok, Response::ok()));
    return resolve(Result<Response>(ok, Response::ok()));
  });
  tr::Context      entry;

  auto gateway = listen(
    [&](ServerBuilder &builder) {
      builder.route("GET /join", [&](Request) {
        entry = tr::current_context();
        EXPECT_EQ(tr::current_span().tracestate(), tr::Text("one=a,two=b"));
        auto left  = client.get(test::url_for(backend.port(), "/left"));
        auto right = client.get(test::url_for(backend.port(), "/right"));
        return all(std::move(left), std::move(right))
          .then([entry](Tuple<Result<Response>, Result<Response>> replies) {
            EXPECT_TRUE(xpp::get<0>(replies));
            EXPECT_TRUE(xpp::get<1>(replies));
            EXPECT_EQ(tr::current_context().span_id, entry.span_id);
            EXPECT_EQ(tr::current_span().tracestate(), tr::Text("one=a,two=b"));
            return Result<Response>(ok, Response::ok());
          });
      });
    },
    0.0);
  auto request  = incoming(test::url_for(gateway.port(), "/join"), kSampled, "one=a", "two=b");
  auto response = client.send(std::move(request)).await();
  if (gate.second.is_pending()) gate.second.resolve(Result<Response>(ok, Response::ok()));
  ASSERT_TRUE(response);
  expect_child(entry, tr::parse_traceparent(kSampled).unwrap(), tr::SpanRole::HttpServer);
  auto recorded = *spans->lock();
  ASSERT_EQ(recorded.servers.len(), 3u);
  ASSERT_EQ(recorded.clients.len(), 2u);
  ASSERT_EQ(downstream.len(), 2u);
  EXPECT_NE(recorded.clients[0].span_id, recorded.clients[1].span_id);
  EXPECT_NE(downstream[0].span_id, downstream[1].span_id);
  // The two connections may deliver their requests in either order.
  if (downstream[0].parent_id != recorded.clients[0].span_id)
    std::swap(downstream[0], downstream[1]);
  for (size_t i = 0; i < downstream.len(); ++i) {
    expect_child(recorded.clients[i], entry.trace_context(), tr::SpanRole::HttpClient);
    expect_child(downstream[i], recorded.clients[i].trace_context(), tr::SpanRole::HttpServer);
  }
  EXPECT_FALSE(tr::current_span());
}

TEST_F(HttpServerPropagation, RetainedSpanUsesNestedRouteTemplateAndFinishesWithResponse) {
  tr::Span retained;
  {
    auto server = listen([&](ServerBuilder &builder) {
      Router users;
      users.route("GET /users/:id", [&](Request, String id) {
        EXPECT_EQ(id, "42");
        retained = tr::current_span();
        return Response::ok();
      });
      builder.router(Router().nest("/api", Router().nest("/v1", std::move(users))));
    });
    auto result = client.get(test::url_for(server.port(), "/api/v1/users/42?key=private")).await();
    ASSERT_TRUE(result);
    ASSERT_TRUE(retained);
    expect_close(retained.id());
  }
  // A held handle outlives both the request URL and the router.
  auto fields = retained.fields();
  ASSERT_EQ(fields.view().size(), 3u);
  for (const auto &field : fields.view()) {
    if (field.key == "http.route")
      EXPECT_EQ(field.value.as_string(), "/api/v1/users/:id");
    else if (field.key == "http.request.method")
      EXPECT_EQ(field.value.as_string(), "GET");
    else {
      EXPECT_EQ(field.key, "http.response.status_code");
      EXPECT_EQ(field.value.as_u64(), 200u);
    }
  }
  retained.finish();
  EXPECT_FALSE(closed.second.try_recv());
}

TEST_F(HttpServerPropagation, InvalidParentsRestartAndInvalidStateAloneKeepsTheParent) {
  tr::Context seen;
  auto        server = listen([&](Request) {
    seen = tr::current_context();
    EXPECT_TRUE(tr::current_span().tracestate().empty());
    return Response::ok();
  });
  // A duplicate key across field lines invalidates the whole state while preserving the parent.
  ASSERT_TRUE(client.send(incoming(server.url(), kSampled, "one=a", "one=b")).await());
  expect_child(seen, tr::parse_traceparent(kSampled).unwrap(), tr::SpanRole::HttpServer);

  RequestBuilder invalid[3]; // Duplicate, malformed and missing, on the same client.
  invalid[0].header("traceparent", kSampled).header("TraceParent", kSampled);
  invalid[1].header("traceparent", "malformed");
  for (auto &builder : invalid) {
    auto previous = seen.trace_context();
    auto next     = builder.url(server.url()).header("tracestate", "one=a").body().unwrap();
    ASSERT_TRUE(client.send(std::move(next)).await());
    expect_root(seen, previous);
  }
}

TEST_F(HttpServerPropagation, ProxyInheritsUnsampledTraceOrRestartsAtPublicBoundary) {
  HeaderMap    forwarded;
  test::Server upstream([&](Request request) {
    forwarded = request.headers();
    return Response::ok();
  });
  auto proxy  = ReverseProxy::builder().upstream(upstream.url()).client(client).build().unwrap();
  auto remote = tr::parse_traceparent(kUnsampled).unwrap();
  for (auto policy : {tr::RemoteParent::Continue, tr::RemoteParent::Restart}) {
    tr::Context entry;
    auto        server = listen(
      [&](Request request) {
        entry = tr::current_context();
        EXPECT_EQ(tr::current_span().tracestate(),
                  policy == tr::RemoteParent::Restart ? tr::Text() : tr::Text("one=a"));
        return proxy(std::move(request));
      },
      1.0, policy);
    ASSERT_TRUE(client.send(incoming(server.url(), kUnsampled, "one=a")).await());
    ASSERT_EQ(forwarded.get_all("traceparent").size(), 1u);
    auto parsed = tr::parse_traceparent(forwarded.get("traceparent").unwrap());
    ASSERT_TRUE(parsed);
    const auto &wire = parsed.unwrap();
    expect_descendant(wire, entry.trace_context());
    auto recorded = *spans->lock();
    if (policy == tr::RemoteParent::Continue) {
      expect_child(entry, remote, tr::SpanRole::HttpServer);
      EXPECT_TRUE(recorded.servers.empty());
      EXPECT_TRUE(recorded.clients.empty());
      EXPECT_NE(wire.span_id, remote.span_id);
      ASSERT_EQ(forwarded.get_all("tracestate").size(), 1u);
      EXPECT_EQ(forwarded.get("tracestate").unwrap(), "one=a");
    } else {
      expect_root(entry, remote);
      ASSERT_EQ(recorded.servers.len(), 1u);
      EXPECT_EQ(recorded.servers[0], entry.span_id);
      ASSERT_EQ(recorded.clients.len(), 1u);
      expect_child(recorded.clients[0], entry.trace_context(), tr::SpanRole::HttpClient);
      EXPECT_EQ(wire.span_id, recorded.clients[0].span_id);
      EXPECT_FALSE(forwarded.contains("tracestate"));
    }
  }
}

TEST_F(HttpServerPropagation, Http2CancellationIsolatedFromOverlappingAndLaterStreams) {
  auto chunks = sync::mpsc::channel<Bytes>(1);
  ASSERT_TRUE(chunks.first.try_send(Bytes::from("open")));
  auto        arrived = xpp::async<void>();
  auto        resume  = xpp::async<void>();
  tr::Context stream, other, fresh;
  auto        server = listen([&](ServerBuilder &builder) {
    builder.route("GET /stream", [&](Request) {
      stream = tr::current_context();
      EXPECT_EQ(tr::current_span().tracestate(), tr::Text("one=a"));
      return Response::ok(Body::from_channel(std::move(chunks.second)));
    });
    builder.route("GET /other", [&](Request) {
      other = tr::current_context();
      arrived.second.resolve();
      return resume.first.then([other] {
        EXPECT_EQ(tr::current_context().span_id, other.span_id);
        EXPECT_EQ(tr::current_span().tracestate(), tr::Text("two=b"));
        return Result<Response>(ok, Response::ok());
      });
    });
    builder.route("GET /", [&](Request) {
      fresh = tr::current_context();
      EXPECT_TRUE(tr::current_span().tracestate().empty());
      return Response::ok();
    });
  });

  auto h2 = Client::builder()
              .proxy("")
              .http2_prior_knowledge()
              .max_connections(1)
              .timeout(5000)
              .build()
              .unwrap();
  auto first =
    h2.send(incoming(test::url_for(server.port(), "/stream"), kSampled, "one=a")).await();
  ASSERT_TRUE(first);
  ASSERT_EQ(first->version(), Version::H2);
  ASSERT_TRUE(stream.trace_context().valid());
  expect_child(stream, tr::parse_traceparent(kSampled).unwrap(), tr::SpanRole::HttpServer);
  auto pending = h2.send(incoming(test::url_for(server.port(), "/other"), kUnsampled, "two=b"));
  EXPECT_TRUE(timeout(5000, std::move(arrived.first)).await());
  EXPECT_FALSE(closed.second.try_recv());
  // Drop the unfinished body while the other stream is suspended on the same connection.
  first->body() = Body::empty();
  expect_close(stream.span_id);
  resume.second.resolve();
  auto second = pending.await();
  ASSERT_TRUE(second);
  EXPECT_EQ(second->version(), Version::H2);
  expect_child(other, tr::parse_traceparent(kUnsampled).unwrap(), tr::SpanRole::HttpServer);
  auto last = h2.get(server.url()).await();
  ASSERT_TRUE(last);
  EXPECT_EQ(last->version(), Version::H2);
  expect_root(fresh, stream.trace_context());
  expect_close(fresh.span_id);
  const auto result = *spans->lock();
  ASSERT_EQ(result.cancelled.len(), 1u);
  EXPECT_EQ(result.cancelled[0], stream.span_id);
  ASSERT_EQ(result.succeeded.len(), 1u);
  EXPECT_EQ(result.succeeded[0], fresh.span_id);
  EXPECT_FALSE(closed.second.try_recv());
  EXPECT_FALSE(tr::current_span());
}

#ifdef X_HAS_HTTP3
TEST_F(HttpServerPropagation, Http3RouteContinuesRemoteParent) {
  quic_test::Certificate cert;
  ASSERT_TRUE(cert.create());
  tr::Context entry;
  auto        server = listen([&](ServerBuilder &builder) {
    builder.tls(net::TlsConfig::server(Path(cert.cert), Path(cert.key)).with_skip_verify(true))
      .http3()
      .route("GET /", [&](Request request) {
        EXPECT_EQ(request.version(), Version::H3);
        entry = tr::current_context();
        EXPECT_EQ(tr::current_span().tracestate(), tr::Text("one=a"));
        return Response::ok();
      });
  });
  char        url[64];
  std::snprintf(url, sizeof(url), "https://127.0.0.1:%u/", static_cast<unsigned>(server.port()));
  auto h3 = Client::builder().proxy("").http3_only().tls(cert.cert).timeout(5000).build().unwrap();
  auto response = h3.send(incoming(String::from_utf8(url).unwrap(), kSampled, "one=a")).await();
  ASSERT_TRUE(response);
  EXPECT_EQ(response->version(), Version::H3);
  expect_child(entry, tr::parse_traceparent(kSampled).unwrap(), tr::SpanRole::HttpServer);
}
#endif

} // namespace
} // namespace http
} // namespace xpp

#endif // X_TRACING
