/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_RUNNER_H
#define XPP_TEST_RUNNER_H

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/path.h>
#include <xpp/random_index.h>
#include <xpp/string.h>
#include <xpp/test/case.h>
#include <xpp/test/platform.h>
#include <xpp/test/registration.h>
#include <xpp/vec.h>

namespace xpp {
namespace _ {
namespace testing {

struct Options {
  std::string filter    = "*";
  const char *json      = nullptr;
  unsigned    repeat    = 1;
  unsigned    seed      = 1;
  unsigned    child     = 0;
  const char *child_dir = nullptr;
  bool        list      = false;
  bool        shuffle   = false;
  bool        fail_fast = false;
};

inline bool number(const char *value, unsigned &out) {
  if (*value < '0' || *value > '9') return false;
  char *end;
  errno       = 0;
  auto parsed = std::strtoul(value, &end, 10);
  if (errno || *end || parsed > UINT_MAX) return false;
  out = static_cast<unsigned>(parsed);
  return true;
}

inline bool parse(Options &options, int argc, char **argv) {
  for (int i = 1; i < argc; ++i) {
    const char *arg = argv[i];
    if (!std::strcmp(arg, "--list"))
      options.list = true;
    else if (!std::strcmp(arg, "--shuffle"))
      options.shuffle = true;
    else if (!std::strcmp(arg, "--fail-fast"))
      options.fail_fast = true;
    else if (!std::strncmp(arg, "--filter=", 9) && arg[9])
      options.filter = arg + 9;
    else if (!std::strncmp(arg, "--json=", 7) && arg[7])
      options.json = arg + 7;
    else if (!std::strncmp(arg, "--seed=", 7)) {
      if (!number(arg + 7, options.seed)) return false;
      options.shuffle = true;
    } else if (!std::strncmp(arg, "--repeat=", 9)) {
      if (!number(arg + 9, options.repeat) || !options.repeat) return false;
    } else if (!std::strncmp(arg, "--child=", 8)) {
      if (!number(arg + 8, options.child) || !options.child || i + 1 >= argc) return false;
      options.child_dir = argv[++i];
    } else {
      return false;
    }
  }
  // Internal reentry always supplies exactly a filter, an index and a directory.
  return !options.child || argc == 4;
}

inline bool glob(const char *p, const char *end, const char *text) {
  const char *star  = nullptr;
  const char *retry = nullptr;
  while (*text) {
    if (p != end && *p == '*') {
      star  = ++p;
      retry = text;
    } else if (p != end && (*p == '?' || *p == *text)) {
      ++p;
      ++text;
    } else if (star) {
      p    = star;
      text = ++retry;
    } else
      return false;
  }
  while (p != end && *p == '*')
    ++p;
  return p == end;
}

inline bool match_any(const char *start, const char *end, const char *label) {
  while (start != end) {
    auto *next = std::find(start, end, ':');
    if (glob(start, next, label)) return true;
    if (next == end) break;
    start = next + 1;
  }
  return false;
}

inline bool selected(const std::string &filter, const std::string &label) {
  const auto *first = filter.c_str();
  const auto *end   = first + filter.size();
  const auto *minus = std::find(first, end, '-');
  if (minus != first && !match_any(first, minus, label.c_str())) return false;
  return minus == end || !match_any(minus + 1, end, label.c_str());
}

struct DeathChecks {
  const char *executable;
  std::string label;
  unsigned    child;
  unsigned    count;

  std::string operator()(const std::function<void()> &fn, Exit expected, const char *pattern) {
    // Text-mode stderr translates newlines on Windows. Keep the framing
    // independent of line endings and out of the matched diagnostic.
    constexpr const char *entered  = "[xpp:entered]";
    constexpr const char *returned = "[xpp:returned]";
    unsigned              index;
    {
      std::lock_guard<std::mutex> lock(state().gate);
      index = ++count;
    }
    if (child) {
      if (child != index) return {};
      // A crash in a fixture or an earlier statement must not count as a
      // successful death assertion. Mark the exact invocation on the pipe.
      std::fputs(entered, stderr);
      std::fflush(stderr);
      guarded(Location{"death test", 0}, fn);
      std::fputs(returned, stderr);
      std::fflush(stderr);
      std::_Exit(0);
    }
    // A child that calls _Exit or abort cannot clean its own scratch files.
    // The parent exclusively creates and removes this directory.
    auto directory = create_directory();
    if (!directory) return "could not create a child directory";
    ChildResult result;
    bool        ran = spawn_child(executable, label, index, *directory, result);
    if (!remove_directory(*directory)) return "could not remove the child directory";
    if (!ran) return "could not run child process";
    if (result.truncated) return "child stderr exceeded the capture limit";
    auto start = result.output.find(entered);
    if (start == std::string::npos) return "child did not reach the assertion\n" + result.output;
    result.output.erase(0, start + std::strlen(entered));
    if (result.output.find(returned) != std::string::npos) return "statement returned normally";
    bool ok = false;
    switch (expected.mode) {
    case Exit::Death:
      ok = result.signal || result.code != 0;
      break;
    case Exit::Signal:
      ok = result.signal && result.signal == expected.value;
      break;
    case Exit::Code:
      ok = !result.signal && result.code == expected.value;
      break;
    }
    if (!ok)
      return "unexpected exit code " + std::to_string(result.code) + ", signal " +
             std::to_string(result.signal) + "\n" + result.output;
    if (*pattern && !matches(result.output, pattern))
      return std::string("stderr did not match ") + pattern + "\n" + result.output;
    return {};
  }
};

inline const char *kind_name(Kind kind) {
  switch (kind) {
  case Kind::Expectation:
    return "expect";
  case Kind::Fatal:
    return "require";
  case Kind::Skip:
    return "skip";
  case Kind::Timeout:
    return "timeout";
  case Kind::Runtime:
    return "runtime";
  case Kind::Exception:
    return "exception";
  case Kind::Cleanup:
    return "cleanup";
  case Kind::Simulation:
    return "simulation";
  case Kind::Replay:
    return "replay";
  }
  return "unknown";
}

inline void json_string(FILE *file, const std::string &value) {
  std::fputc('"', file);
  const auto utf8 = String::from_utf8_lossy(value.data(), value.size());
  for (auto c : utf8.as_bytes()) {
    if (c == '"' || c == '\\') std::fputc('\\', file);
    if (c < 32)
      std::fprintf(file, "\\u%04x", static_cast<unsigned>(c));
    else
      std::fputc(c, file);
  }
  std::fputc('"', file);
}

struct Reporter {
  FILE    *json    = nullptr;
  unsigned passed  = 0;
  unsigned skipped = 0;
  unsigned failed  = 0;

  void finish(const std::string &label, unsigned iteration) {
    const auto &s       = state();
    const bool  failure = test::has_failure();
    const auto *status  = failure ? "failed" : s.skipped ? "skipped" : "passed";
    if (json) {
      if (passed || skipped || failed) std::fputs(",\n", json);
      std::fprintf(json, "{\"iteration\":%u,\"name\":", iteration);
      json_string(json, label);
      std::fprintf(json, ",\"status\":\"%s\",\"diagnostics\":[", status);
    }
    bool first = true;
    for (const auto &d : s.diagnostics) {
      std::fprintf(stderr, "%s:%d: %s: %s\n", d.at.file, d.at.line, kind_name(d.kind),
                   d.message.c_str());
      if (json) {
        if (!first) std::fputc(',', json);
        first = false;
        std::fprintf(json, "{\"kind\":\"%s\",\"file\":", kind_name(d.kind));
        json_string(json, d.at.file);
        std::fprintf(json, ",\"line\":%d,\"message\":", d.at.line);
        json_string(json, d.message);
        std::fputc('}', json);
      }
    }
    if (json) std::fputs("]}", json);
    if (failure)
      ++failed;
    else if (s.skipped)
      ++skipped;
    else
      ++passed;
    std::printf("[ %8s ] %s\n", failure ? "FAILED" : s.skipped ? "SKIPPED" : "OK", label.c_str());
    std::fflush(stdout);
  }
};

struct Suite {
  std::string       name;
  SuiteHooks        hooks;
  Vec<const Case *> cases;
};

inline bool collect(const Options &options, Vec<Suite> &suites) {
  auto &list = registry();
  for (auto generate : generators())
    generate();
  generators().clear();
  // Keep registration order inside a suite. Repeated selection never
  // owns a fixture or runs a test while gathering metadata.
  for (const auto &entry : list) {
    const auto label = entry.label();
    if (options.child ? options.filter != label : !selected(options.filter, label)) continue;
    auto it = std::find_if(suites.begin(), suites.end(),
                           [&](const Suite &suite) { return suite.name == entry.suite; });
    if (it == suites.end()) {
      suites.push(Suite{entry.suite, entry.hooks, {}});
      it = &suites[suites.len() - 1];
    } else if (it->hooks.before != entry.hooks.before || it->hooks.after != entry.hooks.after) {
      const auto &first = it->cases[0]->at;
      std::fprintf(stderr, "%s:%d: conflicting suite hooks for %s, first registered at %s:%d\n",
                   entry.at.file, entry.at.line, entry.suite.c_str(), first.file, first.line);
      return false;
    }
    for (const auto *old : it->cases) {
      if (old->name != entry.name) continue;
      std::fprintf(stderr, "%s:%d: duplicate test %s, first registered at %s:%d\n", entry.at.file,
                   entry.at.line, label.c_str(), old->at.file, old->at.line);
      return false;
    }
    it->cases.push(&entry);
  }
  if (!suites.empty()) return true;
  std::fprintf(stderr, "No tests matched '%s'\n", options.filter.c_str());
  return false;
}

inline void clean_directory(State &s, Location at, bool child) {
  if (s.directory.empty()) return;
  if (!child && !remove_directory(s.directory))
    report(at, Kind::Cleanup, "could not remove the temporary directory");
  s.directory = PathBuf();
}

inline void execute(const Suite &suite, const Options &options, const char *exe, Reporter &reporter,
                    unsigned iteration) {
  auto &s            = state();
  bool  setup_failed = false;
  for (size_t i = 0; i < suite.cases.len(); ++i) {
    const auto &entry = *suite.cases[i];
    const auto  label = entry.label();
    s.current         = &entry;
    s.diagnostics.clear();
    s.fatals     = 0;
    s.skipped    = false;
    s.check_exit = DeathChecks{exe, label, options.child, 0};
    if (!options.child) {
      std::printf("[ RUN      ] %s\n", label.c_str());
      std::fflush(stdout);
    }
    if (i == 0) {
      guarded(entry.at, suite.hooks.before);
      setup_failed = stopped();
    } else if (setup_failed) {
      report(entry.at, Kind::Skip, "suite setup did not complete");
    }
    if (!setup_failed) guarded(entry.at, entry.invoke);
    // A cleanup failure can itself trigger fail-fast. In that case the
    // suite still needs its final hook, even with more cases selected.
    const bool last = i + 1 == suite.cases.len();
    if (!last) clean_directory(s, entry.at, options.child != 0);
    if (last || (options.fail_fast && test::has_failure())) {
      guarded(entry.at, suite.hooks.after);
      clean_directory(s, entry.at, options.child != 0);
    }
    s.check_exit = nullptr;
    s.current    = nullptr;
    if (options.child) return;
    reporter.finish(label, iteration);
    if (options.fail_fast && reporter.failed) return;
  }
}

// Use the same draws on every standard library so a seed can be replayed
// across platforms with the same registered tests.
template <class T> void permute(Vec<T> &items, uint64_t &seed) {
  for (size_t count = items.len(); count > 1; --count)
    std::swap(items[count - 1], items[select_index(seed, count)]);
}

inline int run_tests(const Options &options, const char *exe) {
  Vec<Suite> suites;
  if (!collect(options, suites)) return 2;
  if (options.list) {
    for (auto &suite : suites)
      for (auto *entry : suite.cases)
        std::puts(entry->label().c_str());
    return 0;
  }

  state().make_directory = create_directory;
  state().executable     = exe;
  if (options.child) {
    auto directory = child_directory(options.child_dir);
    if (!directory) return 2;
    state().directory = std::move(*directory);
  }
  Reporter reporter;
  if (options.json) {
    reporter.json = std::fopen(options.json, "wb");
    if (!reporter.json) {
      std::perror(options.json);
      return 2;
    }
    std::fputs("[\n", reporter.json);
  }

  uint64_t seed = options.seed;
  if (options.shuffle) std::printf("Shuffle seed: %u\n", options.seed);
  for (unsigned round = 0; round < options.repeat; ++round) {
    if (options.shuffle) permute(suites, seed);
    for (auto &suite : suites) {
      if (options.shuffle) permute(suite.cases, seed);
      execute(suite, options, exe, reporter, round + 1);
      if (options.fail_fast && reporter.failed) break;
    }
    if (options.fail_fast && reporter.failed) break;
  }

  if (reporter.json) {
    std::fputs("\n]\n", reporter.json);
    bool bad = std::ferror(reporter.json);
    if (std::fclose(reporter.json) || bad) {
      std::perror(options.json);
      return 2;
    }
  }
  if (options.child) return 2;
  std::printf("%u passed, %u skipped, %u failed\n", reporter.passed, reporter.skipped,
              reporter.failed);
  return reporter.failed ? 1 : 0;
}

} // namespace testing
} // namespace _

namespace test {

/// Run one test at a time. A test can use any number of worker threads.
/// Returns 0 for success, 1 for failed tests and 2 for a runner error.
inline int run(int argc, char **argv) {
  _::testing::Options options;
  if (argc <= 0 || !_::testing::parse(options, argc, argv)) {
    std::fputs("usage: test [--list] [--filter=patterns] [--repeat=N] [--shuffle] "
               "[--seed=N] [--fail-fast] [--json=file]\n",
               stderr);
    return 2;
  }
  return _::testing::run_tests(options, argv[0]);
}

#ifdef _WIN32
inline int run(int argc, wchar_t **argv) {
  Vec<CString> strings;
  Vec<char *>  args;
  for (int i = 0; i < argc; ++i) {
    auto arg = Path(argv[i]).to_c_string();
    if (!arg) return 2;
    strings.push(std::move(arg).unwrap());
  }
  for (auto &s : strings)
    args.push(const_cast<char *>(s.c_str()));
  return run(argc, args.data());
}
#endif

} // namespace test
} // namespace xpp

#endif // XPP_TEST_RUNNER_H
