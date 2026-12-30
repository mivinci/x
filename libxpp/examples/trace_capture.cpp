/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "grpc_repro.h"
#include "server.h"

#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/cli.h>
#include <xpp/http/server.h>
#include <xpp/io/error.h>
#include <xpp/net/tcp.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/string.h>
#include <xpp/tracing.h>

namespace {

struct Args : xpp::cli::Parser<Args> {
  xpp::String  role;
  xpp::PathBuf output;
  xpp::String  origin;
  uint64_t     timeout_ms = repro::kTimeoutMs;
  uint64_t     reply_ms   = 500;
  bool         leak       = false;

  static void cli(Command &cmd) {
    cmd.arg("ROLE", &Args::role).positional().help("caller, gateway or inventory");
    cmd.arg("OUTPUT", &Args::output).positional().help("Flight Recorder snapshot path");
    cmd.arg("ORIGIN", &Args::origin).positional().optional().help("Downstream HTTP origin");
    cmd.arg("timeout-ms", &Args::timeout_ms).min(1).help("Gateway budget for the first RPC");
    cmd.arg("reply-ms", &Args::reply_ms).help("Inventory processing time for the first RPC");
    cmd.arg("leak-on-cancel", &Args::leak).help("Inject the inventory permit bug");
  }
};

xpp::Promise<int> serve(repro::Server server) {
  return example::listen(0).then([server](xpp::io::Result<xpp::net::TcpListener> bound) {
    if (!bound) return xpp::resolve(example::fail(bound.unwrap_err().message()));
    auto stop = xpp::lazy([] { return xpp::work([] { std::getchar(); }); });
    return xpp::http::serve(std::move(*bound), server.router(), std::move(stop))
      .then([](xpp::http::Result<void> result) { return result ? 0 : 2; });
  });
}

xpp::Promise<int> run(const Args &args) {
  if (args.role == "inventory")
    return serve(repro::inventory(xpp::Rc<repro::Inventory>::make(), args.reply_ms, args.leak));
  auto channel = repro::Channel::connect(args.origin, repro::transport());
  if (!channel) return xpp::resolve(example::fail("Invalid downstream origin"));
  if (args.role == "gateway") return serve(repro::gateway(std::move(*channel), args.timeout_ms));
  return repro::check(std::move(*channel)).then([](repro::Reply result) {
    if (!result) {
      auto code = result.unwrap_err().code();
      std::printf("grpc_status=%d\n", static_cast<int>(code));
      return code == repro::Code::ResourceExhausted ? 1 : 2;
    }
    if (result->data == xpp::Bytes::from("B")) {
      std::puts("admitted=B");
      return 0;
    }
    return example::fail("Expected A to time out");
  });
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
#else
int main(int argc, char **argv) {
#endif
  auto args = Args::parse(argc, argv);
  if (!args) return args.unwrap_err().report();
  if (args->role != "caller" && args->role != "gateway" && args->role != "inventory")
    return example::fail("Expected caller, gateway or inventory");
  if (args->origin.empty() != (args->role == "inventory"))
    return example::fail("The caller and gateway each need a downstream origin");
  auto recorder = xpp::tracing::flight_recorder().history_ms(0);
  auto sub      = xpp::tracing::registry().distributed(args->role).with(recorder).build();
  if (!sub) return example::fail("Cannot start recorder");
  auto runtime = xpp::Runtime::builder().subscriber(*sub).build();
  if (!runtime) return example::fail(xpp::runtime_error_message(runtime.unwrap_err()));
  auto result = runtime->block_on([&] { return run(*args).into_result(); });
  auto saved  = recorder.snapshot(args->output).await();
  auto closed = sub->close().await();
  if (!saved || !closed || !result) return example::fail("Capture failed");
  return *result;
}
