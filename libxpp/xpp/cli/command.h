/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_CLI_COMMAND_H
#define XPP_CLI_COMMAND_H

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/cli/argument.h>
#include <xpp/result.h>
#include <xpp/string.h>
#include <xpp/vec.h>

#include <x/base/flag_cursor.h>

namespace xpp {
namespace cli {

enum class ExitKind {
  Help   = 0,
  Schema = 1,
  Usage  = 2
};

/** A help request or a diagnostic. Only report() writes to a stream. */
struct Exit {
  ExitKind kind;
  int      code;
  int      index; // argv index, argc for missing arguments, -1 for declaration errors
  String   message;

  Exit(ExitKind reason, int at, const std::string &text)
      : kind(reason), code(static_cast<int>(reason)), index(at) {
    auto utf8 = String::from_utf8(text.data(), text.size());
    if (utf8) {
      message = std::move(*utf8);
    } else {
      // Program names and unknown options may themselves contain raw OS bytes.
      message = Bytes::from(std::move(utf8).unwrap_err().into_bytes()).to_string_lossy();
    }
  }

  int report() const {
    auto *out = kind == ExitKind::Help ? stdout : stderr;
    if (!message.empty()) std::fwrite(message.as_bytes().data(), 1, message.len(), out);
    std::fputc('\n', out);
    return code;
  }
};

namespace _ {
class Scope;
} // namespace _

/** Declares bindings to members of the argument object being parsed. */
template <class Args> class Command {
public:
  Command(const Command &)            = delete;
  Command &operator=(const Command &) = delete;

  template <class T> _::Field<T> arg(const char *name, T Args::*member) {
    static_assert(!std::is_const<T>::value && !std::is_volatile<T>::value,
                  "CLI requires a writable field");
    using Binding = _::Binding<T>;
    T *dest       = member ? std::addressof(m_value.*member) : nullptr;
    m_args.push(_::Argument(name, dest, Binding::kind, &Binding::read));
    return {m_args, m_args.len() - 1};
  }

private:
  friend class _::Scope;
  Command(Args &value, Vec<_::Argument> &args) : m_value(value), m_args(args) {}

  Args             &m_value;
  Vec<_::Argument> &m_args;
};

namespace _ {

using Names = Vec<std::string>;

inline bool valid_name(const std::string &name) {
  return !name.empty() && name[0] != '-' && name.find_first_of(" \t\n\r\f\v=") == std::string::npos;
}

// One stack frame per selected command. Descendants share the cursor and
// write inherited options directly into the declaring frame.
class Scope {
public:
  template <class T>
  Scope(T &value, Scope *parent, const char *name, const Names *children = nullptr)
      : m_parent(parent), m_name(name), m_children(children) {
    Command<T> command(value, m_args);
    T::cli(command);
  }

  // A group returns its selected child index. The leaf validates the path.
  Result<size_t, Exit> scan(xFlagCursor &input) {
    if (!m_name) return err(Exit(ExitKind::Usage, 0, "missing program name"));
    auto declaration = validate();
    if (!declaration) return err(std::move(declaration).unwrap_err());

    xFlagToken token;
    while (xFlagCursorNext(&input, &token)) {
      if (token.kind == xFlagToken_Word) {
        if (m_children) {
          for (size_t i = 0; i < m_children->len(); ++i) {
            if ((*m_children)[i] == token.name) return ok(i);
          }
          return err(usage(token.index, std::string("unknown command ") + token.name));
        }
        auto *arg = next_positional();
        if (!arg) return err(usage(token.index, "unexpected positional argument"));
        if (!arg->read(*arg, token.name))
          return err(usage(token.index, "invalid value for " + arg->name));
        arg->seen = true;
      } else {
        auto status = option(input, token);
        if (!status) return err(std::move(status).unwrap_err());
      }
    }

    if (input.next < input.argc) return err(usage(input.next, "null argument"));
    if (m_children) return err(usage(input.next, "missing command"));
    // Defer required checks until after help and any inherited options.
    for (auto *scope = this; scope; scope = scope->m_parent) {
      for (const auto &arg : scope->m_args) {
        if (arg.pending) return err(usage(input.next, "incomplete group " + arg.label()));
        if (arg.required && !arg.seen) return err(usage(input.next, "missing " + arg.label()));
      }
    }
    return ok(size_t{0});
  }

private:
  std::string path() const {
    return m_parent ? m_parent->path() + " " + m_name : m_name;
  }

  Exit usage(int index, const std::string &why) const {
    const auto context = path();
    return Exit(ExitKind::Usage, index, context + ": " + why + "\nTry '" + context + " --help'.");
  }

  Exit schema(const std::string &why) const {
    return Exit(ExitKind::Schema, -1, path() + ": " + why);
  }

  bool visible(const Scope *owner, const Argument &arg) const {
    return !arg.positional && (owner == this || arg.global);
  }

  Result<void, Exit> validate() const {
    if (m_children) {
      for (size_t i = 0; i < m_children->len(); ++i) {
        const auto &name = (*m_children)[i];
        if (!valid_name(name)) return err(schema("invalid command name"));
        for (size_t j = 0; j < i; ++j) {
          if ((*m_children)[j] == name) return err(schema("duplicate command " + name));
        }
      }
    }
    bool optional_seen = false;
    bool tail_seen     = false;
    for (const auto &arg : m_args) {
      if (!arg.dest || arg.invalid || arg.name.empty())
        return err(schema("invalid argument declaration for " + arg.label()));
      if (arg.positional) {
        if (m_children) return err(schema("a command group cannot declare a positional"));
        if (tail_seen || (optional_seen && arg.required))
          return err(schema("ambiguous positional " + arg.name));
        optional_seen = !arg.required;
        tail_seen     = arg.multiple();
      } else if (arg.kind == Kind::Pairs || !valid_name(arg.name) || arg.name == "help") {
        return err(schema("invalid option " + arg.label()));
      }
      for (auto *scope = this; scope; scope = scope->m_parent) {
        for (const auto &other : scope->m_args) {
          if (&other == &arg) break;
          if (scope == this && arg.dest == other.dest)
            return err(schema("duplicate field for " + arg.label()));
          if (arg.positional || !visible(scope, other)) continue;
          if (arg.name == other.name) return err(schema("duplicate option " + arg.label()));
          if (arg.short_name && arg.short_name == other.short_name)
            return err(schema(std::string("duplicate short option -") + arg.short_name));
        }
      }
    }
    return ok;
  }

  Argument *next_positional() {
    while (m_next < m_args.len()) {
      auto &arg = m_args[m_next];
      if (!arg.positional || !arg.multiple()) ++m_next;
      if (arg.positional) return &arg;
    }
    return nullptr;
  }

  Argument *find_option(const xFlagToken &token) {
    for (auto *scope = this; scope; scope = scope->m_parent) {
      for (auto &arg : scope->m_args) {
        if (!visible(scope, arg)) continue;
        if (token.kind == xFlagToken_Short) {
          if (arg.short_name == *token.name) return &arg;
        } else if (arg.name.size() == token.length &&
                   !std::memcmp(arg.name.data(), token.name, token.length)) {
          return &arg;
        }
      }
    }
    return nullptr;
  }

  Result<void, Exit> option(xFlagCursor &input, const xFlagToken &token) {
    const bool short_form = token.kind == xFlagToken_Short;
    const bool is_help =
      short_form ? *token.name == 'h' : token.length == 4 && !std::memcmp(token.name, "help", 4);
    if (is_help) {
      if (token.assigned) return err(usage(token.index, "--help takes no value"));
      return err(Exit(ExitKind::Help, token.index, help()));
    }
    auto *arg = find_option(token);
    if (!arg) {
      std::string label(short_form ? "-" : "--");
      label.append(token.name, token.length);
      return err(usage(token.index, "unknown option " + label));
    }
    const char *value = nullptr;
    if (arg->kind == Kind::Switch) {
      if (token.assigned) return err(usage(token.index, arg->label() + " takes no value"));
    } else {
      if (arg->seen && !arg->multiple())
        return err(usage(token.index, "repeated option " + arg->label()));
      value = xFlagCursorValue(&input, &token);
      if (!value) return err(usage(token.index, "missing value for " + arg->label()));
    }
    if (!arg->read(*arg, value))
      return err(usage(input.next - 1, "invalid value for " + arg->label()));
    arg->seen = true;
    return ok;
  }

  std::string help() const {
    std::string out = "Usage: " + path() + " [OPTIONS]";
    if (m_children) out += " <COMMAND>";
    for (const auto &arg : m_args) {
      if (!arg.positional) continue;
      out += arg.required ? " <" : " [";
      out += arg.name;
      out += arg.required ? ">" : "]";
      if (arg.multiple()) out += "...";
    }
    if (m_children) {
      out += "\n\nCommands:";
      for (const auto &key : *m_children)
        out += "\n  " + key;
    }
    bool arguments_header = false;
    for (const auto &arg : m_args) {
      if (!arg.positional || arg.help.empty()) continue;
      if (!arguments_header) out += "\n\nArguments:";
      arguments_header = true;
      out += "\n  " + arg.name + "  " + arg.help;
    }
    out += "\n\nOptions:\n  -h, --help  Show this help";
    for (auto *scope = this; scope; scope = scope->m_parent) {
      for (const auto &arg : scope->m_args) {
        if (!visible(scope, arg)) continue;
        out += "\n  ";
        if (arg.short_name)
          out += std::string("-") + arg.short_name + ", ";
        else
          out += "    ";
        out += arg.label();
        if (arg.kind != Kind::Switch) out += " <VALUE>";
        if (arg.multiple()) out += "...";
        if (arg.required) out += " (required)";
        if (!arg.help.empty()) out += "  " + arg.help;
      }
    }
    return out;
  }

  Scope        *m_parent;
  const char   *m_name;
  const Names  *m_children;
  Vec<Argument> m_args;
  size_t        m_next = 0;
};

template <class T> struct Leaf {
  using Parsed = T;

  Result<T, Exit> read(xFlagCursor &input, Scope *parent, const char *name) const {
    T     value{};
    Scope scope(value, parent, name);
    auto  status = scope.scan(input);
    if (!status) return err(std::move(status).unwrap_err());
    return ok(std::move(value));
  }
};

} // namespace _

template <class T> Result<T, Exit> parse(int argc, char **argv) {
  auto input = xFlagCursorStart(argc, argv);
  return _::Leaf<T>{}.read(input, nullptr, argc > 0 && argv ? argv[0] : nullptr);
}

/** Optional shorthand for Args::parse(argc, argv) and the nested Command type. */
template <class T> struct Parser {
  using Command = xpp::cli::Command<T>;

  static Result<T, Exit> parse(int argc, char **argv) {
    return xpp::cli::parse<T>(argc, argv);
  }
};

} // namespace cli
} // namespace xpp

#endif // XPP_CLI_COMMAND_H
