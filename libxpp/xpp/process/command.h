/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * command.h - Native command lines without shell interpolation.
 */

#ifndef XPP_PROCESS_COMMAND_H
#define XPP_PROCESS_COMMAND_H

#include <cstddef>
#include <utility>

#include <xpp/panic.h>
#include <xpp/path.h>
#include <xpp/process/child.h>

namespace xpp {
namespace process {
namespace _ {

// Own the terminator with the native units. Build the pointer table only
// while submitting so copying or moving a Command never invalidates it.
class Argument {
public:
  Argument(std::nullptr_t) {}
  Argument(OsStr value) {
    if (value.contains_nul()) return;
    units.reserve(value.len() + 1);
    units.extend_from_slice(value.as_native());
    units.push(OsChar{});
  }
  Argument(const OsChar *value) {
    if (value) *this = Argument(OsStr(value));
  }
  Argument(const OsString &value) : Argument(value.as_os_str()) {}
  Argument(OsString &&value) {
    if (value.as_os_str().contains_nul()) return;
    units = std::move(value).into_native();
    units.push(OsChar{});
  }
  Argument(Path value) : Argument(value.as_os_str()) {}
  Argument(const PathBuf &value) : Argument(value.as_os_str()) {}
  Argument(Str value) : Argument(OsString::from_str(value)) {}
  Argument(const String &value) : Argument(value.as_str()) {}
  Argument(CStr value) : Argument(value.c_str()) {}
  Argument(const CString &value) : Argument(value.as_c_str()) {}
#ifdef _WIN32
  Argument(const char *value) {
    if (!value) return;
    auto text = Str::from_utf8(value);
    if (text) *this = Argument(*text);
  }
#endif

  Vec<OsChar> units;
};

inline Vec<const OsChar *> pointers(const Vec<Argument> &items) {
  Vec<const OsChar *> table;
  table.reserve(items.len() + 1);
  for (const auto &item : items)
    table.push(item.units.data());
  table.push(nullptr);
  return table;
}

} // namespace _

/// A reusable program, argument list and standard stream configuration.
/// A launch copies all configuration before returning to the caller.
class Command {
public:
  explicit Command(_::Argument program) : m_program(std::move(program)) {}

  Command &arg(_::Argument value) {
    if (value.units.empty()) m_invalid_arg = true;
    m_args.push(std::move(value));
    return *this;
  }

  Command &current_dir(_::Argument path) {
    m_cwd = std::move(path);
    return *this;
  }

  Command &env_clear() {
    m_clear_env   = true;
    m_invalid_env = false;
    m_env.clear();
    return *this;
  }

  Command &env(_::Argument key, _::Argument value) {
    if (key.units.len() < 2 || value.units.empty()) {
      m_invalid_env = true;
      return *this;
    }
    for (auto unit : key.units) {
      if (unit == '=') {
        m_invalid_env = true;
        return *this;
      }
    }
    key.units[key.units.len() - 1] = '=';
    key.units.extend_from_slice(value.units.as_span());
    m_env.push(std::move(key));
    return *this;
  }

  Command &stdin_mode(Stdio mode) {
    m_in = mode;
    return *this;
  }
  Command &stdout_mode(Stdio mode) {
    m_out = mode;
    return *this;
  }
  Command &stderr_mode(Stdio mode) {
    m_err = mode;
    return *this;
  }

  io::Result<Child> spawn(const task::Scope &group) const {
    return launch(group, Launch::Spawn);
  }
  io::Result<Child> spawn_service(const task::Scope &group) const {
    return launch(group, Launch::Service);
  }

  Promise<io::Result<ExitStatus>> status(const task::Scope &group) const {
    auto child = launch(group, Launch::Status);
    if (!child) return resolve(io::Result<ExitStatus>(err, child.unwrap_err()));
    return child->wait();
  }

  Promise<io::Result<Output>> output(const task::Scope &group,
                                     size_t             limit = default_output_limit) const {
    auto child = launch(group, Launch::Output);
    if (!child) return resolve(io::Result<Output>(err, child.unwrap_err()));
    return child->wait_with_output(limit);
  }

private:
  enum class Launch {
    Spawn,
    Service,
    Status,
    Output
  };

  io::Result<Child> launch(const task::Scope &group, Launch method) const {
    if (m_invalid_arg || m_invalid_env || m_program.units.len() < 2 ||
        (m_cwd && m_cwd.unwrap().units.len() < 2))
      return err(io::Error(io::ErrorKind::InvalidInput));
    auto                options = group.child(method == Launch::Service);
    const auto         &owner   = xpp::_::current_loop();
    auto                args    = _::pointers(m_args);
    Vec<const OsChar *> env;
    if (m_clear_env || !m_env.empty()) env = _::pointers(m_env);
    xProcessConf conf{};
    conf.program    = m_program.units.data();
    conf.args       = args.data();
    conf.env        = env.empty() ? nullptr : env.data();
    conf.extend_env = !m_clear_env;
    conf.cwd        = m_cwd ? m_cwd.unwrap().units.data() : nullptr;
    conf.in         = static_cast<xProcessStdio>(m_in);
    auto mode       = method == Launch::Output ? Stdio::Piped : Stdio::Inherit;
    conf.out        = static_cast<xProcessStdio>(m_out.unwrap_or(mode));
    conf.err        = static_cast<xProcessStdio>(m_err.unwrap_or(mode));

    // Pinned submission cannot run before this turn returns. Obtain task
    // admission first so even a concurrent shutdown always has a reaper.
    auto state = Arc<_::ProcessState>::make(owner, method == Launch::Status);
    auto driver =
      xpp::_::submit(owner, xpp::_::make_pending<void, _::Driver>(nullptr, state), options);
    if (driver.is_finished()) {
#if XPP_HAS_EXCEPTIONS
      XPP_THROW(ExecutorClosed(), "xpp executor closed");
#else
      return err(_::process_error(xErrno_Cancelled));
#endif
    }
    auto rc = state->start(conf);
    if (rc != xErrno_Ok) return err(_::process_error(rc));
    return ok(Child(state, std::move(driver)));
  }

  _::Argument         m_program;
  Vec<_::Argument>    m_args;
  Vec<_::Argument>    m_env;
  Option<_::Argument> m_cwd;
  Stdio               m_in = Stdio::Null;
  Option<Stdio>       m_out;
  Option<Stdio>       m_err;
  bool                m_clear_env   = false;
  bool                m_invalid_arg = false;
  bool                m_invalid_env = false;
};

} // namespace process
} // namespace xpp

#endif // XPP_PROCESS_COMMAND_H
