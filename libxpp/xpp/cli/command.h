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
#include <type_traits>
#include <utility>

#include <xpp/c_string.h>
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

  Exit(ExitKind reason, int at, String text)
      : kind(reason), code(static_cast<int>(reason)), index(at), message(std::move(text)) {}

  Exit(ExitKind reason, int at, const char *text)
      : Exit(reason, at, String::from_utf8_lossy(text)) {}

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

using Names = Vec<CString>;

inline bool valid_name(const CString &name) {
  return !name.empty() && name.c_str()[0] != '-' && !std::strpbrk(name.c_str(), " \t\n\r\f\v=");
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
            const auto &key = (*m_children)[i];
            if (key.len() == token.length && !std::memcmp(key.c_str(), token.name, token.length))
              return ok(i);
          }
          return err(usage(token.index, "unknown command ",
                           String::from_utf8_lossy(token.name, token.length)));
        }
        auto *arg = next_positional();
        if (!arg) return err(usage(token.index, "unexpected positional argument"));
        if (!arg->read(*arg, token.name))
          return err(usage(token.index, "invalid value for ", *arg));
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
        if (arg.pending) return err(usage(input.next, "incomplete group ", arg));
        if (arg.required && !arg.seen) return err(usage(input.next, "missing ", arg));
      }
    }
    return ok(size_t{0});
  }

private:
  void append_path(String &out) const {
    if (m_parent) {
      m_parent->append_path(out);
      out.push(' ');
    }
    append_text(out, CStr(m_name));
  }

  static void append_detail(String &out, const Argument &arg) {
    arg.append_label(out);
  }
  static void append_detail(String &out, const String &text) {
    out.push_str(text);
  }

  template <class Detail = String>
  Exit usage(int index, const char *why, const Detail &detail = {}, const char *suffix = "") const {
    String out;
    append_path(out);
    const size_t path_len = out.len();
    out.push_str(": ");
    out.push_str(why);
    append_detail(out, detail);
    out.push_str(suffix);
    out.push_str("\nTry '");
    out.push_str(out.as_str().substr(0, path_len));
    out.push_str(" --help'.");
    return Exit(ExitKind::Usage, index, std::move(out));
  }

  template <class Detail = String> Exit schema(const char *why, const Detail &detail = {}) const {
    String out;
    append_path(out);
    out.push_str(": ");
    out.push_str(why);
    append_detail(out, detail);
    return Exit(ExitKind::Schema, -1, std::move(out));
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
          if ((*m_children)[j] == name)
            return err(schema("duplicate command ", String::from_utf8_lossy(name.as_bytes())));
        }
      }
    }
    bool optional_seen = false;
    bool tail_seen     = false;
    for (const auto &arg : m_args) {
      if (!arg.dest || arg.invalid || arg.name.empty())
        return err(schema("invalid argument declaration for ", arg));
      if (arg.positional) {
        if (m_children) return err(schema("a command group cannot declare a positional"));
        if (tail_seen || (optional_seen && arg.required))
          return err(schema("ambiguous positional ", arg));
        optional_seen = !arg.required;
        tail_seen     = arg.multiple();
      } else if (arg.kind == Kind::Pairs || !valid_name(arg.name) ||
                 arg.name.as_c_str() == CStr("help")) {
        return err(schema("invalid option ", arg));
      }
      for (auto *scope = this; scope; scope = scope->m_parent) {
        for (const auto &other : scope->m_args) {
          if (&other == &arg) break;
          if (scope == this && arg.dest == other.dest)
            return err(schema("duplicate field for ", arg));
          if (arg.positional || !visible(scope, other)) continue;
          if (arg.name == other.name) return err(schema("duplicate option ", arg));
          if (arg.short_name && arg.short_name == other.short_name) {
            String key;
            key.push(arg.short_name);
            return err(schema("duplicate short option -", key));
          }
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
        } else if (arg.name.len() == token.length &&
                   !std::memcmp(arg.name.c_str(), token.name, token.length)) {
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
      return err(usage(token.index, short_form ? "unknown option -" : "unknown option --",
                       String::from_utf8_lossy(token.name, token.length)));
    }
    const char *value = nullptr;
    if (arg->kind == Kind::Switch) {
      if (token.assigned) return err(usage(token.index, "", *arg, " takes no value"));
    } else {
      if (arg->seen && !arg->multiple()) return err(usage(token.index, "repeated option ", *arg));
      value = xFlagCursorValue(&input, &token);
      if (!value) return err(usage(token.index, "missing value for ", *arg));
    }
    if (!arg->read(*arg, value)) return err(usage(input.next - 1, "invalid value for ", *arg));
    arg->seen = true;
    return ok;
  }

  String help() const {
    String out;
    out.push_str("Usage: ");
    append_path(out);
    out.push_str(" [OPTIONS]");
    if (m_children) out.push_str(" <COMMAND>");
    for (const auto &arg : m_args) {
      if (!arg.positional) continue;
      out.push_str(arg.required ? " <" : " [");
      arg.append_label(out);
      out.push(arg.required ? '>' : ']');
      if (arg.multiple()) out.push_str("...");
    }
    if (m_children) {
      out.push_str("\n\nCommands:");
      for (const auto &key : *m_children) {
        out.push_str("\n  ");
        append_text(out, key.as_c_str());
      }
    }
    bool arguments_header = false;
    for (const auto &arg : m_args) {
      if (!arg.positional || arg.help.empty()) continue;
      if (!arguments_header) out.push_str("\n\nArguments:");
      arguments_header = true;
      out.push_str("\n  ");
      arg.append_label(out);
      out.push_str("  ");
      out.push_str(arg.help);
    }
    out.push_str("\n\nOptions:\n  -h, --help  Show this help");
    for (auto *scope = this; scope; scope = scope->m_parent) {
      for (const auto &arg : scope->m_args) {
        if (!visible(scope, arg)) continue;
        out.push_str("\n  ");
        if (arg.short_name) {
          out.push('-');
          out.push(arg.short_name);
          out.push_str(", ");
        } else {
          out.push_str("    ");
        }
        arg.append_label(out);
        if (arg.kind != Kind::Switch) out.push_str(" <VALUE>");
        if (arg.multiple()) out.push_str("...");
        if (arg.required) out.push_str(" (required)");
        if (!arg.help.empty()) {
          out.push_str("  ");
          out.push_str(arg.help);
        }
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

#ifdef _WIN32
// xFlagCursor splits only on ASCII. Keep its storage alive until all bindings
// have consumed the words, including any attached value of a short option.
class WideArgs {
public:
  WideArgs(int argc, wchar_t **argv) {
    if (!argv || argc <= 0) return;
    m_words.reserve(static_cast<size_t>(argc));
    m_argv.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
      if (!argv[i]) {
        m_argv.resize(static_cast<size_t>(argc), nullptr);
        break;
      }
      const auto units = OsStr(argv[i]).as_native();
      Vec<char>  word(units.size() + 1);
      for (size_t pos = 0; pos < units.size();) {
        uint8_t      buf[4];
        const size_t n = xpp::_::encode_one(xpp::_::next_wide(units, pos), buf);
        for (size_t j = 0; j < n; ++j)
          word.push(static_cast<char>(buf[j]));
      }
      word.push('\0');
      m_argv.push(word.data());
      m_words.push(std::move(word));
    }
  }

  char **data() {
    return m_argv.data();
  }

private:
  Vec<Vec<char>> m_words;
  Vec<char *>    m_argv;
};
#endif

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

#ifdef _WIN32
template <class T, class Char>
typename std::enable_if<std::is_same<Char, wchar_t>::value, Result<T, Exit>>::type
parse(int argc, Char **argv) {
  return parse<T>(argc, _::WideArgs(argc, argv).data());
}
#endif

/** Optional shorthand for Args::parse(argc, argv) and the nested Command type. */
template <class T> struct Parser {
  using Command = xpp::cli::Command<T>;

  static Result<T, Exit> parse(int argc, char **argv) {
    return xpp::cli::parse<T>(argc, argv);
  }

#ifdef _WIN32
  template <class Char>
  static auto parse(int argc, Char **argv) -> decltype(xpp::cli::parse<T>(argc, argv)) {
    return xpp::cli::parse<T>(argc, argv);
  }
#endif
};

} // namespace cli
} // namespace xpp

#endif // XPP_CLI_COMMAND_H
