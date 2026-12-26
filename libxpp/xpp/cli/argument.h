/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_CLI_ARGUMENT_H
#define XPP_CLI_ARGUMENT_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/cli/value.h>
#include <xpp/option.h>
#include <xpp/pair.h>
#include <xpp/result.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace xpp {
namespace cli {
namespace _ {

enum class Kind {
  Switch,
  Scalar,
  List,
  Pairs
};

inline void append_text(String &out, CStr text) {
  auto utf8 = text.to_str();
  if (utf8) {
    out.push_str(utf8.unwrap());
  } else {
    out.push_str(String::from_utf8_lossy(text.as_bytes()));
  }
}

// A binding lives only during one parse. Its destination is a member of the
// current argument object, which stays in place until all descendants finish.
struct Argument {
  CString name; // Matched byte-for-byte against the flag cursor.
  String  help;
  void   *dest;
  Kind    kind;
  bool (*read)(Argument &, const char *);
  uint64_t minimum              = 0;
  size_t   digit_limit          = 0;
  char     short_name           = 0;
  bool     positional           = false;
  bool     global               = false;
  bool     required             = false;
  bool     explicit_requirement = false;
  bool     invalid              = false;
  bool     seen                 = false;
  bool     pending              = false;

  Argument(const char *key, void *field, Kind type, bool (*parse)(Argument &, const char *))
      : name(key ? key : ""), dest(field), kind(type), read(parse) {}

  bool multiple() const {
    return kind == Kind::List || kind == Kind::Pairs;
  }

  void append_label(String &out) const {
    if (!positional) out.push_str("--");
    append_text(out, name.as_c_str());
  }
};

template <class T> struct Scalar {
  static bool read(const Argument &arg, const char *text, T &out) {
    if (arg.digit_limit && std::strlen(text) > arg.digit_limit) return false;
    return Value<T>::read(text, out) && in_range(out, arg.minimum, IsNumber<T>());
  }

  static bool in_range(const T &value, uint64_t low, std::true_type) {
    return value >= low;
  }
  static bool in_range(const T &, uint64_t, std::false_type) {
    return true;
  }
};

template <class T> struct Binding {
  using Item                 = T;
  static constexpr Kind kind = Kind::Scalar;

  static bool read(Argument &arg, const char *text) {
    return Scalar<T>::read(arg, text, *static_cast<T *>(arg.dest));
  }
};

template <> struct Binding<bool> {
  using Item                 = bool;
  static constexpr Kind kind = Kind::Switch;

  static bool read(Argument &arg, const char *) {
    *static_cast<bool *>(arg.dest) = true;
    return true;
  }
};

template <class T> struct Binding<Option<T>> {
  using Item                 = T;
  static constexpr Kind kind = Kind::Scalar;

  static bool read(Argument &arg, const char *text) {
    T value{};
    if (!Scalar<T>::read(arg, text, value)) return false;
    *static_cast<Option<T> *>(arg.dest) = some(std::move(value));
    return true;
  }
};

template <class T> struct Binding<Vec<T>> {
  using Item                 = T;
  static constexpr Kind kind = Kind::List;

  static bool read(Argument &arg, const char *text) {
    T value{};
    if (!Scalar<T>::read(arg, text, value)) return false;
    static_cast<Vec<T> *>(arg.dest)->push(std::move(value));
    return true;
  }
};

template <class A, class B> struct Binding<Vec<Pair<A, B>>> {
  using Item                 = Pair<A, B>;
  static constexpr Kind kind = Kind::Pairs;

  // Convert each word as it arrives so an error points at the right argv
  // element, even when named options occur between the two positions.
  static bool read(Argument &arg, const char *text) {
    auto &pairs = *static_cast<Vec<Item> *>(arg.dest);
    if (arg.pending) {
      if (!Value<B>::read(text, pairs[pairs.len() - 1].second)) return false;
    } else {
      Item pair{};
      if (!Value<A>::read(text, pair.first)) return false;
      pairs.push(std::move(pair));
    }
    arg.pending = !arg.pending;
    return true;
  }
};

enum class Form {
  Named,
  Short,
  Position
};

// Keep an index, since a subsequent arg() may grow the declaration vector.
// The form catches invalid chains at compile time. Reused handles also need
// their edits checked against the current declaration.
template <class T, Form form = Form::Named, bool inherited = false> class Field {
  using Item = typename Binding<T>::Item;

public:
  Field(Vec<Argument> &args, size_t index) : m_args(args), m_index(index) {}

  Field<T, Form::Position> positional() {
    static_assert(form == Form::Named, "a positional cannot also have a short name");
    static_assert(!inherited, "only named arguments can be global");
    static_assert(!std::is_same<T, bool>::value, "a boolean switch requires a name");
    auto &arg = m_args[m_index];
    if (arg.short_name || arg.positional || arg.global) arg.invalid = true;
    arg.positional = true;
    if (!arg.explicit_requirement) arg.required = !xpp::_::is_option<T>::value;
    return {m_args, m_index};
  }

  Field<T, Form::Short, inherited> short_name(char c) {
    static_assert(form == Form::Named, "short names apply once to named arguments only");
    auto &arg = m_args[m_index];
    if (arg.short_name || arg.positional || c < '!' || c > '~' || c == '-' || c == '=' || c == 'h')
      arg.invalid = true;
    arg.short_name = c;
    return {m_args, m_index};
  }

  Field<T, form, true> global() {
    static_assert(form != Form::Position, "only named arguments can be global");
    static_assert(!inherited, "global specified twice");
    auto &arg = m_args[m_index];
    if (arg.global || arg.positional) arg.invalid = true;
    arg.global = true;
    return {m_args, m_index};
  }

  Field optional() {
    return requirement(false);
  }
  Field required() {
    return requirement(true);
  }
  Field help(const char *text) {
    auto &help = m_args[m_index].help;
    help.clear();
    if (text) append_text(help, CStr(text));
    return *this;
  }

  Field max_digits(size_t limit) {
    static_assert(IsNumber<Item>::value, "max_digits requires an unsigned number");
    if (!limit) m_args[m_index].invalid = true;
    m_args[m_index].digit_limit = limit;
    return *this;
  }

  Field min(uint64_t minimum) {
    static_assert(IsNumber<Item>::value, "min requires an unsigned number");
    if (minimum > (std::numeric_limits<Item>::max)()) m_args[m_index].invalid = true;
    m_args[m_index].minimum = minimum;
    return *this;
  }

private:
  Field requirement(bool value) {
    auto &arg = m_args[m_index];
    if (arg.explicit_requirement && arg.required != value) arg.invalid = true;
    arg.explicit_requirement = true;
    arg.required             = value;
    return *this;
  }

  Vec<Argument> &m_args;
  size_t         m_index;
};

} // namespace _
} // namespace cli
} // namespace xpp

#endif // XPP_CLI_ARGUMENT_H
