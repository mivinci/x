/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_SIMULATION_CHECK_H
#define XPP_TEST_SIMULATION_CHECK_H

#if defined(X_SIMULATION) && X_SIMULATION

#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <string>
#include <type_traits>
#include <utility>

#include <xpp/panic.h>
#include <xpp/result.h>
#include <xpp/test/case.h>
#include <xpp/test/simulation/driver.h>

namespace xpp {
namespace _ {
namespace testing {

inline const char *schedule_name(test::Schedule policy) {
  switch (policy) {
  case test::Schedule::Random:
    return "random";
  case test::Schedule::Fifo:
    return "fifo";
  case test::Schedule::RoundRobin:
    return "round-robin";
  case test::Schedule::Bounded:
    return "bounded";
  }
  return "unknown";
}

inline std::string shell_arg(const std::string &value) {
  std::string quoted("'");
  for (char c : value) {
    if (c == '\'')
      quoted += "'\\''";
    else
      quoted += c;
  }
  return quoted + "'";
}

inline void simulation_failure(test::Simulation &sim, test::Schedule policy, const char *input,
                               xErrno status) {
  auto       &s       = state();
  const bool  replay  = input != nullptr;
  std::string message = "seed=" + std::to_string(sim.seed()) +
                        " schedule=" + schedule_name(policy) +
                        " decisions=" + std::to_string(sim.decisions());
  if (status) message += std::string(" ") + sim.message();

  // Reserve an exclusive file only on failure. Preserve the original
  // journal when replaying, including on a replay divergence.
  char path[] = "xpp-failure-XXXXXX.xsim";
  if (!input) {
    int fd = mkstemps(path, 5);
    if (fd >= 0) {
      close(fd);
      if (sim.save(path) == xErrno_Ok)
        input = path;
      else
        unlink(path);
    }
  }
  if (input) {
    message += "\n  XPP_SIM_REPLAY=" + shell_arg(input) + " " + shell_arg(s.executable) +
               " --filter=" + shell_arg(s.current->label());
  } else {
    message += "\n  could not save the decision journal";
  }
  report(s.current->at, status && replay ? Kind::Replay : Kind::Simulation, std::move(message));
}

} // namespace testing
} // namespace _

namespace test {

/// Run a synchronous controller. Failed assertions retain their original
/// location and add a replay command for this case and its decision journal.
template <class F>
void simulate(uint64_t seed, F &&scenario, Schedule policy = Schedule::Random,
              uint64_t switches = 0, uint64_t max_steps = 1000000) {
  static_assert(std::is_void<decltype(scenario(std::declval<Simulation &>()))>::value,
                "use test assertions in a void simulation scenario");
  XPP_ASSERT(_::testing::state().current, "simulate() requires a running test");
  const auto  at    = _::testing::state().current->at;
  const char *input = std::getenv("XPP_SIM_REPLAY");
  if (input && !*input) input = nullptr;
  auto created =
    input ? Simulation::replay(input) : Result<Simulation, xErrno>(xpp::ok, Simulation(seed));
  if (!created) {
    _::testing::report(at, _::testing::Kind::Replay, "could not load the decision journal");
    return;
  }
  auto &sim = *created;
  if (sim.configure(policy, max_steps, switches)) {
    _::testing::report(at, _::testing::Kind::Simulation, "invalid simulation configuration");
    return;
  }
  _::testing::guarded(at, [&] { scenario(sim); });
  auto status = sim.finish();
  if (status || has_failure()) _::testing::simulation_failure(sim, policy, input, status);
}

} // namespace test
} // namespace xpp

#endif

#endif // XPP_TEST_SIMULATION_CHECK_H
