/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// Run with libxpp/bench/tracing/test_distributed.py. Each process announces its
// loopback port, drains on stdin EOF and saves its own Flight Recorder snapshot.

#include "server.h"

#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/cli.h>
#include <xpp/grpc.h>
#include <xpp/grpc/test/message.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/io/error.h>
#include <xpp/net/tcp.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/string.h>
#include <xpp/tracing.h>
#include <xpp/tracing/trace_context.h>
#include <xpp/tuple.h>

namespace {

using xpp::Promise;
using xpp::String;
using xpp::grpc::test::Message;

constexpr char     kMethod[]  = "/tracing.Probe/Inspect";
constexpr uint64_t kTimeoutMs = 10000;

struct Args : xpp::cli::Parser<Args> {
  String       service;
  xpp::PathBuf output;
  String       http_url;
  String       grpc_origin;
  String       collector;

  static void cli(Command &cmd) {
    cmd.arg("otlp", &Args::collector).help("Also export completed spans to an OTLP/HTTP endpoint");
    cmd.arg("SERVICE", &Args::service).positional().help("gateway, http or grpc");
    cmd.arg("OUTPUT", &Args::output).positional().help("Service snapshot path");
    cmd.arg("HTTP_URL", &Args::http_url).positional().help("URL for the outgoing GET");
    cmd.arg("GRPC_ORIGIN", &Args::grpc_origin).positional().optional().help("Gateway only");
  }
};

// Echo the active server span and actual incoming fields in the response body.
// Only the tracing integration writes outbound propagation headers.
template <class Headers> String observe(const Headers &headers) {
  const auto context = xpp::tracing::current_context();
  auto       wire    = context.trace_context();
  char       current[56], parent[56];
  if (!xpp::tracing::format_traceparent(wire, current)) return {};
  wire.span_id = context.parent_id;
  auto parents = headers.get_all("traceparent");
  auto states  = headers.get_all("tracestate");
  if (!xpp::tracing::format_traceparent(wire, parent) || parents.size() != 1 ||
      *parents.begin() != parent || states.size() > 1)
    return {};
  String line;
  line.push_str(current);
  line.push_str(" ");
  line.push_str(*parents.begin());
  line.push_str(" ");
  if (!states.empty()) line.push_str(*states.begin());
  line.push_str("\n");
  return line;
}

struct Downstream {
  xpp::http::Client client;
  String            url;

  Promise<xpp::http::Result<String>> get(String observation) const {
    return client.get(url)
      .and_then([](xpp::http::Response reply) { return reply.text(); })
      .map_ok([observation](String body) mutable {
        observation.push_str(body);
        return std::move(observation);
      });
  }
};

struct Gateway {
  Downstream         downstream;
  xpp::grpc::Channel channel;

  Promise<xpp::http::Result<xpp::http::Response>> operator()(xpp::http::Request request) const {
    xpp::grpc::CallOptions options;
    options.timeout_ms = kTimeoutMs;
    auto get           = downstream.get(observe(request.headers()));
    auto rpc           = channel.unary<Message>(kMethod, Message{}, std::move(options));
    // The handler owns both branches through body EOF and the final RPC status.
    // Dropping it on disconnect cancels both outstanding calls.
    using Replies = xpp::Tuple<xpp::http::Result<String>, xpp::grpc::Result<Message>>;
    return xpp::all(std::move(get), std::move(rpc))
      .then([](Replies replies) -> xpp::http::Result<xpp::http::Response> {
        auto &body  = xpp::get<0>(replies);
        auto &reply = xpp::get<1>(replies);
        if (!body) return xpp::err(std::move(body).unwrap_err());
        if (!reply) return xpp::ok(xpp::http::Response::internal_server_error("gRPC call failed"));
        auto text = reply->data.to_string();
        if (!text) return xpp::ok(xpp::http::Response::internal_server_error("Invalid gRPC reply"));
        body->push_str(*text);
        return xpp::ok(xpp::http::Response::ok(std::move(*body)));
      });
  }
};

Promise<int> serve(const Args &args, xpp::io::Result<xpp::net::TcpListener> listener) {
  if (!listener) return xpp::resolve(example::fail(listener.unwrap_err().message()));
  auto client = xpp::http::Client::builder().http1_only().proxy("").timeout(kTimeoutMs).build();
  if (!client) return xpp::resolve(example::fail("Cannot create HTTP client"));
  Downstream        downstream{std::move(*client), args.http_url};
  xpp::http::Router router;
  if (args.service == "gateway") {
    xpp::http::ClientBuilder transport;
    transport.proxy("");
    auto channel = xpp::grpc::Channel::connect(args.grpc_origin, std::move(transport));
    if (!channel) return xpp::resolve(example::fail("Invalid gRPC origin"));
    router.route("GET /", Gateway{std::move(downstream), std::move(*channel)});
  } else if (args.service == "http") {
    router.route("GET /", [downstream](xpp::http::Request request) {
      return downstream.get(observe(request.headers())).map_ok([](String body) {
        return xpp::http::Response::ok(std::move(body));
      });
    });
  } else {
    xpp::grpc::Server server;
    server.method<Message, Message, false, false>(kMethod, [downstream](xpp::grpc::Context &ctx,
                                                                        Message) {
      return downstream.get(observe(ctx.metadata()))
        .then([](xpp::http::Result<String> body) -> xpp::grpc::Result<Message> {
          if (!body)
            return xpp::err(xpp::grpc::Status(xpp::grpc::Code::Unavailable, "Peer request failed"));
          return xpp::ok(Message{xpp::Bytes::from(std::move(*body))});
        });
    });
    router = server.router();
  }

  // Start the blocking read only once serve() has attached its listener.
  auto shutdown = xpp::lazy([] { return xpp::work([] { std::getchar(); }); });
  return xpp::http::serve(std::move(*listener), std::move(router), std::move(shutdown))
    .then(
      [](xpp::http::Result<void> result) { return result ? 0 : example::fail("Server failed"); });
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
#else
int main(int argc, char **argv) {
#endif
  auto args = Args::parse(argc, argv);
  if (!args) return args.unwrap_err().report();
  if (args->service != "gateway" && args->service != "http" && args->service != "grpc")
    return example::fail("Expected gateway, http or grpc");
  if ((args->service == "gateway") != !args->grpc_origin.empty())
    return example::fail("Only the gateway requires a gRPC origin");

  auto recorder = xpp::tracing::flight_recorder().capacity_bytes(4 * 1024 * 1024).history_ms(0);
  auto registry = xpp::tracing::registry();
  registry.distributed(args->service).with(recorder);
  if (!args->collector.empty()) registry.with(xpp::tracing::otlp(args->collector));
  auto built = registry.build();
  if (!built) return example::fail(built.unwrap_err().message());
  auto subscriber = std::move(*built);
  auto runtime    = xpp::Runtime::builder().subscriber(subscriber).build();
  if (!runtime) {
    auto closed = subscriber.close().await();
    if (!closed) example::fail(closed.unwrap_err().message());
    return example::fail(xpp::runtime_error_message(runtime.unwrap_err()));
  }
  auto done   = runtime->block_on([&] {
    return example::listen(0)
      .then([&](xpp::io::Result<xpp::net::TcpListener> listener) {
        return serve(*args, std::move(listener));
      })
      .into_result();
  });
  auto saved  = recorder.snapshot(args->output).await();
  auto closed = subscriber.close().await();
  if (!done) return example::fail("Server task failed");
  if (!saved) return example::fail(saved.unwrap_err().message());
  if (!closed) return example::fail(closed.unwrap_err().message());
  if (subscriber.stats().dropped) return example::fail("Dropped tracing records");
  return *done;
}
