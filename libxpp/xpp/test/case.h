/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_CASE_H
#define XPP_TEST_CASE_H

#include <cerrno>
#include <exception>
#include <functional>
#include <mutex>
#include <string>
#include <utility>

#include <xpp/compiler.h>
#include <xpp/path.h>
#include <xpp/result.h>
#include <xpp/vec.h>

namespace xpp {
namespace test {

/// One instance per selected test and repetition. The test runner always
/// calls tear_down(), including after a failed or skipped set_up().
class Fixture {
public:
  virtual ~Fixture() = default;
  virtual void set_up() {}
  virtual void tear_down() {}
  static void  set_up_suite() {}
  static void  tear_down_suite() {}
};

} // namespace test

namespace _ {
namespace testing {

struct Location {
  const char *file;
  int         line;
};

enum class Kind {
  Expectation,
  Fatal,
  Skip,
  Timeout,
  Runtime,
  Exception,
  Cleanup,
  Simulation,
  Replay
};

struct Diagnostic {
  Location    at;
  Kind        kind;
  std::string message;
};

struct SuiteHooks {
  void (*before)();
  void (*after)();
};

struct Case {
  std::string           suite;
  std::string           name;
  Location              at;
  SuiteHooks            hooks;
  std::function<void()> invoke;

  std::string label() const {
    return suite + "." + name;
  }
};

inline Vec<Case> &registry() {
  static Vec<Case> list;
  return list;
}

struct Exit {
  enum Mode {
    Death,
    Code,
    Signal
  } mode;
  int value;
};

struct Trace;

inline const void *thread_identity() {
  static thread_local char id;
  return &id;
}

// A process executes one case at a time. C callbacks, runtime workers and
// ordinary threads may report concurrently. No user code runs under gate.
struct State {
  std::mutex            gate;
  const Case           *current    = nullptr;
  const char           *executable = nullptr;
  Vec<Diagnostic>       diagnostics;
  unsigned              fatals  = 0;
  bool                  skipped = false;
  std::function<void()> on_stop;
  const void *(*trace_owner)() = thread_identity;
  Trace  *trace                = nullptr;
  PathBuf directory;
  Result<PathBuf, int> (*make_directory)() = nullptr;
  std::function<std::string(const std::function<void()> &, Exit, const char *)> check_exit;
};

inline State &state() {
  static State instance;
  return instance;
}

struct Trace {
  Trace(Location at, std::string text) : at(at), text(std::move(text)) {
    auto                       &s = state();
    std::lock_guard<std::mutex> lock(s.gate);
    owner   = s.trace_owner();
    next    = s.trace;
    s.trace = this;
  }

  Trace(const Trace &)            = delete;
  Trace &operator=(const Trace &) = delete;

  ~Trace() {
    auto                       &s = state();
    std::lock_guard<std::mutex> lock(s.gate);
    auto                      **link = &s.trace;
    while (*link != this)
      link = &(*link)->next;
    *link = next;
  }

  Location    at;
  std::string text;
  const void *owner;
  Trace      *next;
};

inline void report(Location at, Kind kind, std::string message) {
  auto                 &s = state();
  std::function<void()> notify;
  {
    std::lock_guard<std::mutex> lock(s.gate);
    const auto                 *owner = s.trace ? s.trace_owner() : nullptr;
    for (auto *trace = s.trace; trace; trace = trace->next) {
      if (trace->owner != owner) continue;
      message += "\n  ";
      message += trace->at.file;
      message += ":" + std::to_string(trace->at.line) + ": " + trace->text;
    }
    s.diagnostics.push(Diagnostic{at, kind, std::move(message)});
    if (kind == Kind::Skip)
      s.skipped = true;
    else if (kind != Kind::Expectation)
      ++s.fatals;
    if (kind != Kind::Expectation) notify = s.on_stop;
  }
  if (notify) notify();
}

inline unsigned fatal_count() {
  auto                       &s = state();
  std::lock_guard<std::mutex> lock(s.gate);
  return s.fatals;
}

inline bool stopped() {
  auto                       &s = state();
  std::lock_guard<std::mutex> lock(s.gate);
  return s.skipped || s.fatals;
}

template <class F> void guarded(Location at, F &&fn) {
#if XPP_HAS_EXCEPTIONS
  try {
    fn();
  } catch (const std::exception &e) {
    report(at, Kind::Exception, e.what());
  } catch (...) {
    report(at, Kind::Exception, "unknown exception");
  }
#else
  (void)at;
  fn();
#endif
}

} // namespace testing
} // namespace _

namespace test {

inline bool has_fatal_failure() {
  return _::testing::fatal_count() != 0;
}

inline bool has_failure() {
  auto                       &s = _::testing::state();
  std::lock_guard<std::mutex> lock(s.gate);
  for (const auto &d : s.diagnostics)
    if (d.kind != _::testing::Kind::Skip) return true;
  return false;
}

/// The runner creates a unique directory on first use. The view lives
/// through fixture and task cleanup. Creation errors carry the OS error code.
inline Result<Path, int> temp_dir() {
  auto                       &s = _::testing::state();
  std::lock_guard<std::mutex> lock(s.gate);
  if (!s.current) return err(EINVAL);
  if (s.directory.empty()) {
    auto directory = s.make_directory();
    if (!directory) return err(directory.unwrap_err());
    s.directory = std::move(*directory);
  }
  return ok(s.directory.as_path());
}

} // namespace test
} // namespace xpp

#endif // XPP_TEST_CASE_H
