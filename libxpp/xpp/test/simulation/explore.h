/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_SIMULATION_EXPLORE_H
#define XPP_TEST_SIMULATION_EXPLORE_H

#if defined(X_SIMULATION) && X_SIMULATION

#include <cstdlib>
#include <type_traits>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/option.h>
#include <xpp/path.h>
#include <xpp/result.h>
#include <xpp/test/simulation/driver.h>
#include <xpp/tracing/flight_recorder.h>
#include <xpp/tracing/subscriber.h>

namespace xpp {
namespace test {

struct SimulationFailure {
  xErrno            error = xErrno_Ok;
  CString           message;
  uint64_t          seed      = 0;
  uint64_t          steps     = 0;
  uint64_t          decisions = 0;
  uint64_t          now_ns    = 0;
  xSimStats         pending{};
  xSimNetworkStats  network{};
  xErrno            save_error = xErrno_Ok;
  Option<io::Error> snapshot_error;
};

/// Run the scenario in a fresh world per seed, stopping at the first failure.
/// Return false from the scenario for an invariant violation. A void scenario
/// still checks driver errors, the step budget and complete replay consumption.
class Explorer {
public:
  Explorer &seeds(uint64_t count) {
    m_seeds = count;
    return *this;
  }

  Explorer &start_at(uint64_t first) {
    m_first = first;
    return *this;
  }

  Explorer &workers(size_t count) {
    m_workers = count;
    return *this;
  }

  Explorer &max_steps(uint64_t count) {
    m_steps = count;
    return *this;
  }

  Explorer &schedule(Schedule policy, uint64_t switches = 0) {
    m_policy   = policy;
    m_switches = switches;
    return *this;
  }

  /// Record the failing iteration at the supplied paths. A requested
  /// timeline needs X_TRACING. Artifact errors retain the original failure.
  Explorer &on_failure(Path journal, Path timeline = {}) {
    m_journal  = PathBuf(journal);
    m_timeline = PathBuf(timeline);
    return *this;
  }

  /// Override the seed range with a single recorded schedule.
  Explorer &replay(Path path) {
    m_replay = PathBuf(path);
    return *this;
  }

  template <class Scenario> Result<uint64_t, SimulationFailure> run(Scenario &&scenario) const {
    Path input = m_replay.as_path();
    if (input.empty()) {
      const char *env = std::getenv("XPP_SIM_REPLAY");
      if (env) input = Path(env);
    }
    const uint64_t count = input.empty() ? m_seeds : 1;
    if (!count || !m_workers || !m_steps || count - 1 > UINT64_MAX - m_first)
      return err(failure(xErrno_InvalidArg, "invalid simulation range"));
    const Path output = input.empty() ? m_journal.as_path() : input;
    if (!output.empty() && output == m_timeline.as_path())
      return err(failure(xErrno_InvalidArg, "timeline and journal need distinct paths"));
    for (uint64_t i = 0; i < count; ++i) {
      tracing::Subscriber             subscriber;
      Option<tracing::FlightRecorder> recorder;
      if (!m_timeline.as_path().empty()) {
        recorder = tracing::flight_recorder();
        recorder.unwrap().history_ms(0);
        auto built = tracing::registry().with(recorder.unwrap()).build();
        if (!built) return err(failure(built.unwrap_err().raw_xerrno(), "cannot start recorder"));
        subscriber = std::move(built).unwrap();
      }
      auto created = input.empty()
                       ? Result<Simulation, xErrno>(ok, Simulation(m_first + i, subscriber))
                       : Simulation::replay(input, subscriber);
      if (!created) return err(failure(created.unwrap_err(), "cannot load simulation journal"));
      auto sim             = std::move(created).unwrap();
      sim.m_world->workers = m_workers;
      auto configured      = sim.configure(m_policy, m_steps, m_switches);
      if (configured) return err(failure(configured, "invalid simulation configuration"));

      using Output = decltype(scenario(sim));
      bool passed  = invoke(scenario, sim, std::is_void<Output>());
      auto status  = sim.finish();
      if (passed && status == xErrno_Ok) continue;

      auto info      = status ? failure(status, sim.message())
                              : failure(xErrno_InvalidState, "simulation invariant failed");
      info.seed      = sim.seed();
      info.now_ns    = sim.now_ns();
      info.steps     = sim.steps();
      info.decisions = sim.decisions();
      info.pending   = sim.stats();
      info.network   = sim.network().stats();
      if (input.empty() && !m_journal.as_path().empty()) info.save_error = sim.save(m_journal);
      if (recorder) {
        auto snapshot = sim.snapshot(recorder.unwrap(), m_timeline).await();
        if (!snapshot) info.snapshot_error = std::move(snapshot).unwrap_err();
      }
      return err(std::move(info));
    }
    return ok(count);
  }

private:
  static SimulationFailure failure(xErrno error, const char *message) {
    SimulationFailure result;
    result.error   = error;
    result.message = CString(message);
    return result;
  }

  template <class Scenario>
  static bool invoke(Scenario &scenario, Simulation &sim, std::true_type) {
    scenario(sim);
    return true;
  }

  template <class Scenario>
  static bool invoke(Scenario &scenario, Simulation &sim, std::false_type) {
    return static_cast<bool>(scenario(sim));
  }

  uint64_t m_first    = 0;
  uint64_t m_seeds    = 1;
  size_t   m_workers  = 1;
  uint64_t m_steps    = 100000;
  Schedule m_policy   = Schedule::Random;
  uint64_t m_switches = 0;
  PathBuf  m_journal, m_timeline, m_replay;
};

inline Explorer explore() {
  return Explorer();
}

} // namespace test
} // namespace xpp

#endif
#endif
