/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/cli.h>
#include <xpp/pair.h>

namespace {

struct Mode {
  std::unique_ptr<int> level;
};

} // namespace

template <> struct xpp::cli::Value<Mode> {
  static bool read(const char *text, Mode &out) {
    if (std::strcmp(text, "fast")) return false;
    out.level.reset(new int(7));
    return true;
  }
};

namespace {

// Destroy the input words before inspecting any result, including errors.
struct Input {
  explicit Input(std::initializer_list<const char *> args) : words{"app"} {
    for (auto word : args)
      words.emplace_back(word);
    for (auto &word : words)
      argv.push_back(&word[0]);
    argv.push_back(nullptr);
  }

  template <class T> xpp::Result<T, xpp::cli::Exit> parse() {
    return xpp::cli::parse<T>(static_cast<int>(words.size()), argv.data());
  }

  template <class Tree> xpp::Result<typename Tree::Parsed, xpp::cli::Exit> parse(const Tree &tree) {
    return tree.parse(static_cast<int>(words.size()), argv.data());
  }

  std::vector<std::string> words;
  std::vector<char *>      argv;
};

template <class T>
void usage(const xpp::Result<T, xpp::cli::Exit> &result, int index, const char *message) {
  ASSERT_FALSE(result);
  const auto &error = result.unwrap_err();
  EXPECT_EQ(error.kind, xpp::cli::ExitKind::Usage);
  EXPECT_EQ(error.code, 2);
  EXPECT_EQ(error.index, index);
  EXPECT_TRUE(error.message.contains(message)) << error.message;
}

template <class T> void schema(const xpp::Result<T, xpp::cli::Exit> &result) {
  ASSERT_FALSE(result);
  EXPECT_EQ(result.unwrap_err().kind, xpp::cli::ExitKind::Schema);
  EXPECT_EQ(result.unwrap_err().code, 1);
  EXPECT_EQ(result.unwrap_err().index, -1);
}

struct Fetch : xpp::cli::Parser<Fetch> {
  bool                      verbose = false;
  uint16_t                  port    = 80;
  uint64_t                  limit   = 1024;
  xpp::Option<Mode>         mode;
  xpp::Vec<uint8_t>         tags;
  xpp::String               url;
  xpp::Option<xpp::CString> output;

  static void cli(Command &cmd) {
    auto field = cmd.arg("port", &Fetch::port);
    cmd.arg("verbose", &Fetch::verbose).short_name('v');
    cmd.arg("limit", &Fetch::limit);
    cmd.arg("mode", &Fetch::mode);
    cmd.arg("tag", &Fetch::tags).short_name('t').min(1);
    cmd.arg("URL", &Fetch::url).positional().help("Source address");
    cmd.arg("OUTPUT", &Fetch::output).positional();
    field.short_name('p').min(1).max_digits(5);
  }
};

TEST(CliTest, DefaultsAreFreshAndFieldHandlesSurviveGrowth) {
  auto first = Input{"-vvp00080", "-t1", "url", "--tag=255", "\xff.bin"}.parse<Fetch>();
  ASSERT_TRUE(first);
  EXPECT_TRUE(first->verbose);
  EXPECT_EQ(first->port, 80);
  ASSERT_EQ(first->tags.len(), 2u);
  EXPECT_EQ(first->tags[0], 1);
  EXPECT_EQ(first->tags[1], 255);
  ASSERT_TRUE(first->output);
  auto copy = first->output.unwrap();
  EXPECT_EQ(copy.len(), 5u);
  EXPECT_STREQ(copy.c_str(), "\xff.bin");
  EXPECT_NE(copy.c_str(), first->output.unwrap().c_str());

  auto second = Input{"url"}.parse<Fetch>();
  ASSERT_TRUE(second);
  EXPECT_FALSE(second->verbose);
  EXPECT_EQ(second->port, 80);
  EXPECT_EQ(second->limit, 1024u);
  EXPECT_TRUE(second->tags.empty());
  EXPECT_FALSE(second->output);
  EXPECT_FALSE(second->mode);
}

TEST(CliTest, DecimalLimitsAndPreciseValueIndex) {
  auto args = Input{"--port=65535", "--limit", "18446744073709551615", "x"}.parse<Fetch>();
  ASSERT_TRUE(args);
  EXPECT_EQ(args->port, UINT16_MAX);
  EXPECT_EQ(args->limit, UINT64_MAX);
  for (auto bad : {"", "0", "65536", "000080", "0x10", "-1", "+3", "8 ", " 8"})
    usage(Input{"--port", bad, "x"}.parse<Fetch>(), 2, "--port");
  usage(Input{"--limit=18446744073709551616", "x"}.parse<Fetch>(), 1, "--limit");
  usage(Input{"-t1", "-t256", "x"}.parse<Fetch>(), 2, "--tag");
  usage(Input{"-t0", "x"}.parse<Fetch>(), 1, "--tag");
  usage(Input{"-p42", "x", "--port", "42"}.parse<Fetch>(), 3, "repeated option --port");
  usage(Input{"x", "-p"}.parse<Fetch>(), 2, "missing value for --port");
}

TEST(CliTest, ConvertsCustomMoveOnlyValuesAndChecksUtf8) {
  auto result = Input{"--mode=fast", "路径", ""}.parse<Fetch>();
  ASSERT_TRUE(result);
  auto args = std::move(*result);
  ASSERT_TRUE(args.mode);
  EXPECT_EQ(*args.mode.unwrap().level, 7);
  EXPECT_TRUE(args.url == "路径");
  ASSERT_TRUE(args.output);
  EXPECT_STREQ(args.output.unwrap().c_str(), "");
  usage(Input{"--mode=other", "x"}.parse<Fetch>(), 1, "--mode");
  usage(Input{"\xff"}.parse<Fetch>(), 1, "URL");
}

TEST(CliTest, TerminatorAndBareDashAreLiteral) {
  auto args = Input{"-", "--", "--help"}.parse<Fetch>();
  ASSERT_TRUE(args);
  EXPECT_TRUE(args->url == "-");
  ASSERT_TRUE(args->output);
  EXPECT_STREQ(args->output.unwrap().c_str(), "--help");
  usage(Input{}.parse<Fetch>(), 1, "missing URL");
  usage(Input{"x", "y", "z"}.parse<Fetch>(), 3, "unexpected positional");
  usage(Input{"--verbose=1"}.parse<Fetch>(), 1, "takes no value");
  usage(Input{"--help=1"}.parse<Fetch>(), 1, "takes no value");
  usage(Input{"--ver"}.parse<Fetch>(), 1, "unknown option --ver");
}

TEST(CliTest, DiagnosticsPreserveValidTextAroundInvalidBytes) {
  usage(Input{"--路径\xff名称"}.parse<Fetch>(), 1, "unknown option --路径\uFFFD名称");
  char  app[]  = "工具\xff";
  char  help[] = "--help";
  char *argv[] = {app, help};
  auto  result = Fetch::parse(2, argv);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.unwrap_err().kind, xpp::cli::ExitKind::Help);
  EXPECT_TRUE(result.unwrap_err().message.contains("Usage: 工具\uFFFD"));
}

TEST(CliTest, PreservesRawNameMatchingAndFormatsOnlyTheDiagnostic) {
  struct Raw : xpp::cli::Parser<Raw> {
    bool        flag = false;
    static void cli(Command &cmd) {
      cmd.arg("\xff", &Raw::flag).help("show \xff");
    }
  };
  auto result = Input{"--\xff"}.parse<Raw>();
  ASSERT_TRUE(result);
  EXPECT_TRUE(result->flag);
  usage(Input{"--\xfe=secret"}.parse<Raw>(), 1, "unknown option --\uFFFD\nTry 'app --help'.");
  auto help = Input{"--help"}.parse<Raw>();
  ASSERT_FALSE(help);
  EXPECT_TRUE(help.unwrap_err().message.contains("--\uFFFD  show \uFFFD"));
  auto cmd = xpp::cli::commands().subcommand<Raw>("\xff");
  EXPECT_TRUE(Input{"\xff"}.parse(cmd));
  usage(Input{"\xfe"}.parse(cmd), 1, "unknown command \uFFFD");
}

TEST(CliTest, ExitAcceptsOwnedTextAndEmbeddedNul) {
  auto           message = xpp::String::from_utf8("a\0b", 3).unwrap();
  auto           storage = message.as_bytes().data();
  xpp::cli::Exit first(xpp::cli::ExitKind::Usage, 1, std::move(message));
  EXPECT_EQ(first.message.as_bytes().data(), storage);
  EXPECT_EQ(first.message.len(), 3u);
  EXPECT_EQ(first.message.as_bytes()[1], 0);
  xpp::cli::Exit second(xpp::cli::ExitKind::Usage, 1, "invalid value");
  EXPECT_TRUE(second.message == "invalid value");
}

TEST(CliTest, ChecksArgvBoundsWithoutRequiringATrailingSentinel) {
  char  app[]  = "fetch";
  char  url[]  = "url";
  char *argv[] = {app, url, nullptr};
  auto  args   = Fetch::parse(2, argv);
  ASSERT_TRUE(args);
  EXPECT_TRUE(args->url == "url");
  usage(Fetch::parse(3, argv), 2, "null argument");
  usage(Fetch::parse(0, nullptr), 0, "program name");
  usage(Fetch::parse(2, nullptr), 0, "program name");
  usage(Fetch::parse(1, argv + 2), 0, "program name");
}

struct NativeArgs : xpp::cli::Parser<NativeArgs> {
  xpp::OsString name;
  xpp::CString  tag;
  static void   cli(Command &cmd) {
    cmd.arg("name", &NativeArgs::name).short_name('n').required();
    cmd.arg("tag", &NativeArgs::tag);
  }
};

TEST(CliTest, NativeAndCStringFieldsOwnTheirWords) {
  auto args = Input{"--name=雪", "--tag=\xff"}.parse<NativeArgs>();
  ASSERT_TRUE(args);
  EXPECT_EQ(args->name.to_string().unwrap(), "雪");
  EXPECT_STREQ(args->tag.c_str(), "\xff");
#ifndef _WIN32
  auto raw = Input{"-n\xff"}.parse<NativeArgs>();
  ASSERT_TRUE(raw);
  EXPECT_FALSE(raw->name.to_string());
  EXPECT_EQ(raw->name.as_os_str(), xpp::OsStr("\xff"));
#endif
}

struct PathArgs : xpp::cli::Parser<PathArgs> {
  xpp::PathBuf path;
  static void  cli(Command &cmd) {
    cmd.arg("PATH", &PathArgs::path).positional();
  }
};

TEST(CliTest, PathValuesReuseNativeConversionAndOwnTheWord) {
  auto unicode = Input{"目录/雪.txt"}.parse<PathArgs>();
  ASSERT_TRUE(unicode);
  EXPECT_EQ(unicode->path.to_string_lossy(), "目录/雪.txt");
#ifdef _WIN32
  EXPECT_EQ(unicode->path.parent().unwrap().as_os_str().to_string().unwrap(), "目录");
#else
  EXPECT_EQ(unicode->path.parent().unwrap().as_os_str(), xpp::OsStr("目录"));
#endif
#ifndef _WIN32
  auto raw = Input{"\xff/../a"}.parse<PathArgs>();
  ASSERT_TRUE(raw);
  EXPECT_EQ(raw->path.len(), sizeof("\xff/../a") - 1);
  EXPECT_EQ(raw->path.as_os_str(), xpp::OsStr("\xff/../a"));
  auto encoded = raw->path.to_c_string().unwrap();
  EXPECT_EQ(encoded.as_c_str(), xpp::CStr("\xff/../a"));
#endif
}

#ifdef _WIN32
TEST(CliTest, WideArgumentsPreserveUnpairedSurrogatesAndRejectThemAsText) {
  wchar_t  app[]  = L"工具";
  wchar_t  cmd[]  = L"读取";
  wchar_t  word[] = {L'-', L'-', L'n', L'a', L'm', L'e', L'=', 0xd800, L'雪', 0xdc00, 0};
  wchar_t *argv[] = {app, cmd, word};
  auto     tree   = xpp::cli::commands().subcommand<NativeArgs>("读取");
  auto     args   = tree.parse(3, argv);
  ASSERT_TRUE(args);
  EXPECT_EQ(args->name.as_os_str(), xpp::OsStr(word + 7));
  EXPECT_FALSE(args->name.to_string());
  wchar_t *plain[] = {app, word};
  EXPECT_TRUE(NativeArgs::parse(2, plain));
  plain[1] = word + 7;
  usage(Fetch::parse(2, plain), 1, "URL");
  plain[1] = nullptr;
  usage(NativeArgs::parse(2, plain), 1, "null argument");
  usage(NativeArgs::parse(0, nullptr), 0, "program name");
}

TEST(CliTest, WidePathArgumentsPreserveNativeUnits) {
  wchar_t  app[]  = L"工具";
  wchar_t  path[] = L"C:\\雪";
  wchar_t *arg[]  = {app, path, nullptr};
  auto     args   = PathArgs::parse(2, arg);
  ASSERT_TRUE(args);
  EXPECT_EQ(args->path.as_os_str(), xpp::OsStr(L"C:\\雪"));

  wchar_t  raw[]     = {L'C', L':', L'\\', 0xd800, L'a', L'\\', 0xdc00, 0};
  wchar_t *raw_arg[] = {app, raw, nullptr};
  auto     raw_args  = PathArgs::parse(2, raw_arg);
  ASSERT_TRUE(raw_args);
  EXPECT_EQ(raw_args->path.as_os_str(), xpp::OsStr(raw));
  EXPECT_FALSE(raw_args->path.to_string());
  EXPECT_FALSE(raw_args->path.to_c_string());
}
#endif

struct Groups {
  bool                                       quiet = false;
  xpp::Vec<xpp::Pair<xpp::String, uint16_t>> entries;

  static void cli(xpp::cli::Command<Groups> &cmd) {
    cmd.arg("NAME PORT", &Groups::entries).positional();
    cmd.arg("quiet", &Groups::quiet).short_name('q');
  }
};

TEST(CliTest, RepeatedPairsConvertEachWordAtItsOwnIndex) {
  auto args = Input{"first", "-q", "80", "second", "443"}.parse<Groups>();
  ASSERT_TRUE(args);
  EXPECT_TRUE(args->quiet);
  ASSERT_EQ(args->entries.len(), 2u);
  EXPECT_TRUE(args->entries[0].first == "first");
  EXPECT_EQ(args->entries[1].second, 443);
  usage(Input{"\xff", "-q", "80"}.parse<Groups>(), 1, "invalid value");
  usage(Input{"name", "-q", "65536"}.parse<Groups>(), 3, "invalid value");
  usage(Input{"a", "80", "b"}.parse<Groups>(), 4, "incomplete group");
  usage(Input{}.parse<Groups>(), 1, "missing NAME PORT");
}

struct Global : xpp::cli::Parser<Global> {
  xpp::String           profile;
  xpp::Vec<xpp::String> tags;
  bool                  local = false;

  static void cli(Command &cmd) {
    cmd.arg("profile", &Global::profile).short_name('P').global().required();
    cmd.arg("label", &Global::tags).global().short_name('L');
    cmd.arg("local", &Global::local);
  }
};

struct Network : xpp::cli::Parser<Network> {
  xpp::Option<uint32_t> timeout;

  static void cli(Command &cmd) {
    cmd.arg("timeout", &Network::timeout).global().min(1);
  }
};

struct Status : xpp::cli::Parser<Status> {
  static int constructed;
  Status() {
    ++constructed;
  }
  static void cli(Command &) {}
};
int Status::constructed = 0;

TEST(CommandsTest, NestedGroupsShareOnlyGlobalFieldsAlongTheSelectedPath) {
  auto nested = xpp::cli::commands<Network>().subcommand<Fetch>("get").subcommand<Groups>("add");
  using Sub   = decltype(nested)::Parsed;
  auto tree =
    xpp::cli::commands<Global>().subcommand("net", std::move(nested)).subcommand<Status>("status");
  using Expected = xpp::cli::Invocation<Global, xpp::Enum<Sub, Status>>;
  static_assert(std::is_same<decltype(tree)::Parsed, Expected>::value, "nested result");
  Status::constructed = 0;
  auto args =
    Input{"--local", "-L1", "net", "-L2", "get", "a", "-L3", "-Pdev", "--timeout", "5"}.parse(tree);
  ASSERT_TRUE(args);
  ASSERT_TRUE(args->command.is<Sub>());
  EXPECT_EQ(Status::constructed, 0);
  EXPECT_TRUE(args->root.profile == "dev");
  EXPECT_TRUE(args->root.local);
  ASSERT_EQ(args->root.tags.len(), 3u);
  EXPECT_TRUE(args->root.tags[2] == "3");
  const auto &net = args->command.get<Sub>();
  ASSERT_TRUE(net.root.timeout);
  EXPECT_EQ(net.root.timeout.unwrap(), 5u);
  EXPECT_TRUE(net.command.get<Fetch>().url == "a");

  auto status = Input{"status", "-Px"}.parse(tree);
  ASSERT_TRUE(status);
  EXPECT_TRUE(status->command.is<Status>());
  EXPECT_EQ(Status::constructed, 1);
  EXPECT_FALSE(status->root.local);
  EXPECT_TRUE(status->root.tags.empty());
  usage(Input{"net", "get", "a"}.parse(tree), 4, "missing --profile");
  usage(Input{"-Px", "net", "get", "--profile=a"}.parse(tree), 4, "repeated option --profile");
  usage(Input{"net", "get", "--local"}.parse(tree), 3, "unknown option --local");
  usage(Input{"net", "get", "--timeout=0"}.parse(tree), 3, "invalid value for --timeout");
  usage(Input{"status", "--timeout=1"}.parse(tree), 2, "unknown option --timeout");
}

TEST(CommandsTest, HelpUsesTheSelectedPathAndBypassesRequiredValues) {
  auto tree = xpp::cli::commands<Global>().subcommand(
    "net", xpp::cli::commands<Network>().subcommand<Fetch>("get").subcommand<Groups>("add"));
  auto result = Input{"net", "get", "-vh"}.parse(tree);
  ASSERT_FALSE(result);
  const auto &help = result.unwrap_err();
  EXPECT_EQ(help.kind, xpp::cli::ExitKind::Help);
  EXPECT_EQ(help.code, 0);
  EXPECT_EQ(help.index, 3);
  EXPECT_TRUE(help.message.contains("Usage: app net get"));
  EXPECT_TRUE(help.message.contains("Source address"));
  EXPECT_TRUE(help.message.contains("--profile"));
  EXPECT_TRUE(help.message.contains("--timeout"));
  EXPECT_FALSE(help.message.contains("--local"));
  auto parent = Input{"net", "--help"}.parse(tree);
  ASSERT_FALSE(parent);
  EXPECT_TRUE(parent.unwrap_err().message.contains("Commands:"));
  EXPECT_TRUE(parent.unwrap_err().message.contains("add"));
  EXPECT_FALSE(parent.unwrap_err().message.contains("--port"));
}

TEST(CommandsTest, ConsumesValuesBeforeInterpretingCommandsOrTerminators) {
  auto tree = xpp::cli::commands<Global>().subcommand<Fetch>("get");
  for (auto value : {"--", "--help", "get", ""}) {
    auto args = Input{"--profile", value, "get", "url"}.parse(tree);
    ASSERT_TRUE(args);
    EXPECT_TRUE(args->root.profile == value);
    EXPECT_TRUE(args->command.url == "url");
  }
  auto bare = xpp::cli::commands().subcommand<Fetch>("get");
  static_assert(std::is_same<decltype(bare)::Parsed, Fetch>::value, "one child");
  auto literal = Input{"--", "get", "--help"}.parse(bare);
  ASSERT_TRUE(literal);
  EXPECT_TRUE(literal->url == "--help");
  usage(Input{"--profile", "get"}.parse(tree), 3, "missing command");
  usage(Input{"ge"}.parse(bare), 1, "unknown command ge");
  usage(Input{"GET"}.parse(bare), 1, "unknown command GET");
}

TEST(CommandsTest, ExtendingAMovedFromTreeCannotDispatchTheWrongBranch) {
  auto base = xpp::cli::commands().subcommand<Status>("status");
  auto copy = xpp::cli::commands().subcommand("system", base);
  auto tree = std::move(base).subcommand<Fetch>("get");
  EXPECT_TRUE((Input{"system", "status"}.parse(copy)));
  auto get = Input{"get", "url"}.parse(tree);
  ASSERT_TRUE(get);
  EXPECT_TRUE(get->is<Fetch>());
  auto status = Input{"status"}.parse(tree);
  ASSERT_TRUE(status);
  EXPECT_TRUE(status->is<Status>());

  auto reused = std::move(base).subcommand<Groups>("add");
  schema(Input{"add"}.parse(reused));
}

TEST(CommandsTest, DetectsOnlyVisibleNameAndShortNameCollisions) {
  struct Clash : xpp::cli::Parser<Clash> {
    bool        flag = false;
    static void cli(Command &cmd) {
      cmd.arg("profile", &Clash::flag);
    }
  };
  struct Short : xpp::cli::Parser<Short> {
    bool        flag = false;
    static void cli(Command &cmd) {
      cmd.arg("flag", &Short::flag).short_name('P');
    }
  };
  auto tree =
    xpp::cli::commands<Global>().subcommand<Clash>("a").subcommand<Short>("b").subcommand<Status>(
      "ok");
  schema(Input{"a"}.parse(tree));
  schema(Input{"b"}.parse(tree));
  EXPECT_TRUE((Input{"ok", "-Px"}.parse(tree)));
  schema(Input{}.parse(xpp::cli::commands().subcommand<Fetch>("x").subcommand<Status>("x")));
  schema(Input{}.parse(xpp::cli::commands().subcommand<Status>("-bad")));
  schema(Input{}.parse(xpp::cli::commands<Fetch>().subcommand<Status>("child")));
}

TEST(CliTest, RejectsAmbiguousAndConflictingDeclarations) {
  struct Ambiguous : xpp::cli::Parser<Ambiguous> {
    xpp::Option<uint16_t> first;
    uint16_t              second = 0;
    static void           cli(Command &cmd) {
      cmd.arg("FIRST", &Ambiguous::first).positional();
      cmd.arg("SECOND", &Ambiguous::second).positional();
    }
  };
  struct Duplicate : xpp::cli::Parser<Duplicate> {
    bool        flag = false;
    static void cli(Command &cmd) {
      cmd.arg("one", &Duplicate::flag);
      cmd.arg("two", &Duplicate::flag);
    }
  };
  struct Reused : xpp::cli::Parser<Reused> {
    uint16_t    port = 0;
    static void cli(Command &cmd) {
      auto port = cmd.arg("port", &Reused::port);
      port.short_name('p');
      port.positional();
    }
  };
  struct Null : xpp::cli::Parser<Null> {
    static void cli(Command &cmd) {
      uint16_t Null::*member = nullptr;
      cmd.arg("port", member);
    }
  };
  schema(Input{}.parse<Ambiguous>());
  schema(Input{}.parse<Duplicate>());
  schema(Input{}.parse<Reused>());
  schema(Input{}.parse<Null>());
}

} // namespace
