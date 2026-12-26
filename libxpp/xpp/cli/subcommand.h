/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_CLI_SUBCOMMAND_H
#define XPP_CLI_SUBCOMMAND_H

#include <cstddef>
#include <type_traits>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/cli/command.h>
#include <xpp/enum.h>
#include <xpp/result.h>
#include <xpp/tuple.h>

#include <x/base/flag_cursor.h>

namespace xpp {
namespace cli {

/** Parsed options from one command group and its selected child. */
template <class Root, class Choice> struct Invocation {
  Root   root;
  Choice command;
};

namespace _ {
struct NoRoot {
  static void cli(Command<NoRoot> &) {}
};

template <class Root, class Choice> struct Return {
  using Type = Invocation<Root, Choice>;
  static Type make(Root &&root, Choice &&value) {
    return Type{std::move(root), std::move(value)};
  }
};
template <class Choice> struct Return<NoRoot, Choice> {
  using Type = Choice;
  static Type make(NoRoot &&, Choice &&value) {
    return std::move(value);
  }
};

template <class... Children> struct ChoiceOf {
  using Type = Enum<Children...>;
};
template <> struct ChoiceOf<> {
  struct Type {};
};
template <class Only> struct ChoiceOf<Only> {
  using Type = Only;
};

// The registry owns only names and child registries. Each invocation builds
// its own argument objects, and only along the selected path.
template <class Root, class... Nodes> class Branches {
  template <class, class...> friend class Branches;

  Names           m_keys;
  Tuple<Nodes...> m_children;
  using Indices = typename xpp::_::MakeIndexSequence<sizeof...(Nodes)>::Type;
  using Choice  = typename ChoiceOf<typename Nodes::Parsed...>::Type;

  // Only append() can add a name and the corresponding dispatch entry.
  Branches(Names names, Nodes &&...nodes)
      : m_keys(std::move(names)), m_children(std::move(nodes)...) {}

  template <class Node, size_t... I>
  Branches<Root, Nodes..., Node> append(const char *name, Node node, xpp::_::IndexSequence<I...>) {
    static_assert(xpp::_::TypeIndex<0, typename Node::Parsed, typename Nodes::Parsed...>::k_value ==
                    sizeof...(Nodes),
                  "a subcommand result type must be unique");
    m_keys.push(CString(name ? name : ""));
    return Branches<Root, Nodes..., Node>(std::move(m_keys), xpp::get<I>(std::move(m_children))...,
                                          std::move(node));
  }

  template <class Node>
  static Result<Choice, Exit> select(const Branches &tree, xFlagCursor &input, Scope &parent) {
    constexpr size_t index = xpp::_::TypeIndex<0, Node, Nodes...>::k_value;
    const auto      &node  = xpp::get<index>(tree.m_children);
    auto             value = node.read(input, &parent, tree.m_keys[index].c_str());
    if (!value) return err(std::move(value).unwrap_err());
    return ok(Choice(std::move(*value)));
  }

public:
  using Parsed = typename Return<Root, Choice>::Type;

  Branches() {
    static_assert(sizeof...(Nodes) == 0, "build a command tree with xpp::cli::commands()");
  }

  template <class T> Branches<Root, Nodes..., Leaf<T>> subcommand(const char *name) && {
    return append(name, Leaf<T>{}, Indices{});
  }

  template <class OtherRoot, class... OtherNodes>
  Branches<Root, Nodes..., Branches<OtherRoot, OtherNodes...>>
  subcommand(const char *name, Branches<OtherRoot, OtherNodes...> subtree) && {
    return append(name, std::move(subtree), Indices{});
  }

  Result<Parsed, Exit> parse(int argc, char **argv) const {
    auto input = xFlagCursorStart(argc, argv);
    return read(input, nullptr, argc > 0 && argv ? argv[0] : nullptr);
  }

#ifdef _WIN32
  template <class Char>
  typename std::enable_if<std::is_same<Char, wchar_t>::value, Result<Parsed, Exit>>::type
  parse(int argc, Char **argv) const {
    return parse(argc, WideArgs(argc, argv).data());
  }
#endif

private:
  Result<Parsed, Exit> read(xFlagCursor &input, Scope *parent, const char *name) const {
    static_assert(sizeof...(Nodes) > 0, "a group requires at least one subcommand");
    // Moving a tree transfers its names, but its tuple keeps the original
    // arity. Extending the moved-from tree must never dispatch by a stale index.
    if (m_keys.len() != sizeof...(Nodes))
      return err(Exit(ExitKind::Schema, -1, "cannot reuse a moved-from command tree"));
    Root  root{};
    Scope scope(root, parent, name, &m_keys);
    auto  index = scope.scan(input);
    if (!index) return err(std::move(index).unwrap_err());
    using Select = Result<Choice, Exit> (*)(const Branches &, xFlagCursor &, Scope &);
    static const Select select_child[] = {&select<Nodes>...};
    auto                branch         = select_child[*index](*this, input, scope);
    if (!branch) return err(std::move(branch).unwrap_err());
    return ok(Return<Root, Choice>::make(std::move(root), std::move(*branch)));
  }
};
} // namespace _

/** Start a command group. Chain subcommand<T>(name) or subcommand(name, subtree). */
template <class Root = _::NoRoot> _::Branches<Root> commands() {
  return {};
}
} // namespace cli
} // namespace xpp

#endif // XPP_CLI_SUBCOMMAND_H
