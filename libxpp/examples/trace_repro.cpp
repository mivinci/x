/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "grpc_repro.h"

#include <cinttypes>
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
#include <xpp/result.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/test/simulation.h>

#include <x/sim/replay.h>

namespace {

struct Args : xpp::cli::Parser<Args> {
  xpp::PathBuf journal;
  uint64_t     seed       = 42;
  uint64_t     timeout_ms = repro::kTimeoutMs;
  uint64_t     reply_ms   = repro::kTimeoutMs + 1;
  bool         replay     = false;
  bool         leak       = false;

  static void cli(Command &cmd) {
    cmd.arg("JOURNAL", &Args::journal).positional().help("Decision journal path");
    cmd.arg("seed", &Args::seed).help("Simulation seed when recording");
    cmd.arg("timeout-ms", &Args::timeout_ms).min(1).help("Gateway budget for the first RPC");
    cmd.arg("reply-ms", &Args::reply_ms).help("Inventory processing time for the first RPC");
    cmd.arg("replay", &Args::replay).help("Replay the journal instead of recording");
    cmd.arg("leak-on-cancel", &Args::leak).help("Inject the inventory permit bug");
  }
};

xpp::Promise<bool> serve(repro::Server server, xpp::sync::CancellationToken stop) {
  return xpp::net::TcpListener::bind("0.0.0.0:8080")
    .then([server, stop](xpp::io::Result<xpp::net::TcpListener> bound) {
      if (!bound) return xpp::resolve(false);
      return xpp::http::serve(std::move(*bound), server.router(), stop.cancelled())
        .then([](xpp::http::Result<void> result) { return static_cast<bool>(result); });
    });
}

enum class Outcome {
  Admitted,
  Exhausted,
  Other
};

Outcome run(xpp::test::Simulation &sim, const Args &args) {
  auto inventory_node = sim.try_node("inventory", 1);
  auto gateway_node   = sim.try_node("gateway", 1);
  auto caller_node    = sim.try_node("caller", 1);
  auto stock          = repro::Channel::connect("http://inventory:8080", repro::transport());
  auto gateway        = repro::Channel::connect("http://gateway:8080", repro::transport());
  if (!inventory_node || !gateway_node || !caller_node || !stock || !gateway) return Outcome::Other;

  xpp::sync::CancellationToken stop;
  auto                         inventory = xpp::Rc<repro::Inventory>::make();
  auto                         inventory_server =
    inventory_node->spawn(serve, repro::inventory(inventory, args.reply_ms, args.leak), stop);
  auto gateway_server =
    gateway_node->spawn(serve, repro::gateway(std::move(*stock), args.timeout_ms), stop);
  if (!sim.run_until_idle() || inventory_server.is_finished() || gateway_server.is_finished())
    return Outcome::Other;

  auto call = caller_node->spawn(repro::check, std::move(*gateway));
  if (!sim.run_until([&] { return call.is_finished(); })) return Outcome::Other;
  auto result = call.join().into_result().await();
  stop.cancel();
  if (!sim.run_until(
        [&] { return inventory_server.is_finished() && gateway_server.is_finished(); }))
    return Outcome::Other;
  auto inventory_stopped = inventory_server.join().into_result().await();
  auto gateway_stopped   = gateway_server.join().into_result().await();
  if (!inventory_stopped || !*inventory_stopped || !gateway_stopped || !*gateway_stopped ||
      !result || inventory->attempts != 2 || !inventory->finished.is_cancelled())
    return Outcome::Other;
  const auto free = inventory->slots.available_permits();
  if (*result && (*result)->data == xpp::Bytes::from("B") && free == 1) return Outcome::Admitted;
  if (!*result && result->unwrap_err().code() == repro::Code::ResourceExhausted && free == 0)
    return Outcome::Exhausted;
  return Outcome::Other;
}

} // namespace

int main(int argc, char **argv) {
  auto args = Args::parse(argc, argv);
  if (!args) return args.unwrap_err().report();
  using Simulation = xpp::test::Simulation;
  auto world       = args->replay ? Simulation::replay(args->journal)
                                  : xpp::Result<Simulation, xErrno>(xpp::ok, Simulation(args->seed));
  if (!world) {
    std::fputs("Cannot load the journal\n", stderr);
    return 2;
  }
  auto outcome = run(*world, *args);
  if (world->finish() != xErrno_Ok) {
    std::fprintf(stderr, "%s\n", world->message());
    if (args->replay && xSimJournalStatus(xSimDecisions(world->handle())) == xErrno_InvalidState)
      return 3;
    return 2;
  }
  if (outcome == Outcome::Other) {
    std::fputs("Expected the first RPC to time out and the second to reach inventory\n", stderr);
    return 2;
  }
  if (!args->replay && world->save(args->journal) != xErrno_Ok) {
    std::fputs("Cannot save the journal\n", stderr);
    return 2;
  }
  const bool admitted = outcome == Outcome::Admitted;
  std::printf("%s seed=%" PRIu64 " steps=%" PRIu64 " decisions=%" PRIu64 "\n",
              admitted ? "admitted=B" : "grpc_status=8", world->seed(), world->steps(),
              world->decisions());
  return admitted ? 0 : 1;
}
