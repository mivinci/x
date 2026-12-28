/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_SIMULATION_DRIVER_H
#define XPP_TEST_SIMULATION_DRIVER_H

#if defined(X_SIMULATION) && X_SIMULATION

#include <cstdint>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/c_string.h>
#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/path.h>
#include <xpp/result.h>
#include <xpp/test/simulation/network.h>
#include <xpp/tracing/context.h>
#include <xpp/tracing/flight_recorder.h>
#include <xpp/vec.h>

#include <x/sim/simulation.h>

namespace xpp {
namespace test {

enum class Schedule {
  Random     = xSimPolicy_Random,
  Fifo       = xSimPolicy_Fifo,
  RoundRobin = xSimPolicy_RoundRobin,
  Bounded    = xSimPolicy_Bounded
};

/// Drive all nodes on the creating thread. Decisions and virtual time
/// belong to this world, including when another simulation is also live.
class Simulation {
  struct Loaded {};
  struct World {
    World(xSim handle, const tracing::Subscriber &subscriber)
        : handle(handle), subscriber(subscriber) {}
    ~World() {
      XPP_ASSERT(xSimCanDrive(handle), "destroy a simulation between steps on its owner thread");
      for (auto &node : nodes)
        node.invalidate();
      network->world = nullptr;
      xSimDestroy(handle);
    }
    xSim                handle;
    Arc<Network::State> network = Arc<Network::State>::make(handle);
    tracing::Subscriber subscriber;
    Vec<Node>           nodes;
    size_t              workers = 1;
  };

public:
  explicit Simulation(uint64_t seed = 0, const tracing::Subscriber &subscriber = {})
      : Simulation(Loaded{}, xpp::_::require_allocation(xSimCreate(seed)), subscriber) {}

  Simulation(Simulation &&) noexcept            = default;
  Simulation &operator=(Simulation &&) noexcept = default;

  static Result<Simulation, xErrno> replay(Path path, const tracing::Subscriber &subscriber = {}) {
    auto name = path.to_c_string();
    if (!name) return err(xErrno_InvalidArg);
    xSim sim = nullptr;
    auto rc  = xSimReplay(name.unwrap().c_str(), &sim);
    if (rc != xErrno_Ok) return err(rc);
    return xpp::ok(Simulation(Loaded{}, sim, subscriber));
  }

  /// Configure before the first step. Bounded limits voluntary worker
  /// switches while the previous worker still has runnable work.
  xErrno configure(Schedule policy, uint64_t max_steps = 1000000, uint64_t switches = 0) {
    return xSimConfigure(handle(), static_cast<xSimPolicy>(policy), switches, max_steps);
  }

  Result<Node, xErrno> try_node(const char *name, size_t workers) {
    if (!xSimCanDrive(handle())) return err(xErrno_InvalidContext);
    auto raw = xSimAddNode(handle(), name, workers);
    if (!raw) return err(ok() ? xErrno_InvalidArg : status());
    Node node(handle(), raw, workers, m_world->subscriber);
    m_world->nodes.push(node);
    return xpp::ok(std::move(node));
  }

  Node node(const char *name, size_t workers) {
    return try_node(name, workers).unwrap();
  }
  Node node(const char *name) {
    return node(name, m_world->workers);
  }
  Network network() const {
    return Network(m_world->network);
  }
  uint64_t now_ns() const {
    return xSimNowNs(handle());
  }
  uint64_t now_ms() const {
    return now_ns() / 1000000;
  }
  uint64_t steps() const {
    return xSimSteps(handle());
  }
  xSimStats stats() const {
    return xSimGetStats(handle());
  }
  uint64_t seed() const {
    return xSimJournalSeed(xSimDecisions(handle()));
  }
  uint64_t decisions() const {
    return xSimJournalCount(xSimDecisions(handle()));
  }

  uint64_t random(uint64_t bound) {
    return xSimChoose(handle(), xSimDomain_Application, 0, bound);
  }

  /// Dispatch exactly one action, advancing over idle time as needed.
  bool step() {
    return drive(UINT64_MAX);
  }

  /// Drain only runnable actions and deadlines at the current instant.
  bool run_until_idle() {
    while (drive(now_ns())) {}
    return ok();
  }

  bool advance(uint64_t ms) {
    return advance_ns(xpp::_::deadline_after(0, ms));
  }

  bool advance_ns(uint64_t ns) {
    uint64_t now    = now_ns();
    uint64_t target = ns > UINT64_MAX - now ? UINT64_MAX : now + ns;
    while (drive(target)) {}
    if (ok() && target == UINT64_MAX && now_ns() < target)
      xTestClockAdvanceNs(xSimClock(handle()), target - now_ns());
    return ok();
  }

  /// Model a stall or an explicitly measured poll cost without dispatch.
  void elapse(uint64_t ms) {
    elapse_ns(xpp::_::deadline_after(0, ms));
  }
  void elapse_ns(uint64_t ns) {
    xTestClockAdvanceNs(xSimClock(handle()), ns);
  }

  /// A false result means the world stalled, diverged or reached its limit.
  template <class Predicate>
  auto run_until(Predicate &&ready) -> decltype(static_cast<bool>(ready())) {
    while (ok() && !ready())
      if (!step()) return false;
    return ok();
  }

  /// Consume a successful task result. Use the predicate overload and
  /// join().into_result() for expected stalls, cancellations or failed tasks.
  template <class T> T run_until(const task::JoinHandle<T> &job) {
    if (!run_until([&job] { return job.is_finished(); }))
      XPP_THROW_AS(std::runtime_error, "simulation stopped before task completion");
    return static_cast<T>(job.join().await());
  }

  xErrno status() const {
    return xSimStatus(handle());
  }
  bool ok() const {
    return status() == xErrno_Ok;
  }
  const char *message() const {
    return xSimMessage(handle());
  }
  xErrno save(Path path) const {
    auto name = path.to_c_string();
    if (!name) return xErrno_InvalidArg;
    return xSimJournalSave(xSimDecisions(handle()), name.unwrap().c_str());
  }

  /// The recorder freezes its history synchronously. Bind the virtual
  /// clock only for that cut. Wait for the file outside the simulation.
  Promise<io::Result<tracing::SnapshotInfo>> snapshot(const tracing::FlightRecorder &recorder,
                                                      Path                           path) const {
    xpp::_::SimulationClockScope clock(xSimClock(handle()));
    return recorder.snapshot(path);
  }
  xErrno finish() const {
    return xSimFinish(handle());
  }
  xSim handle() const {
    return m_world->handle;
  }

private:
  friend class Explorer;
  Simulation(Loaded, xSim sim, const tracing::Subscriber &subscriber)
      : m_world(xpp::_::new_object<World>(sim, subscriber)) {}

  bool drive(uint64_t target) {
    tracing::_::RuntimeDefault trace(m_world->subscriber);
    return xpp::_::LoopDispatch::step(handle(), target);
  }

  Own<World> m_world;
};

} // namespace test
} // namespace xpp

#endif
#endif
