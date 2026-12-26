# Command-line arguments

Include `<xpp/cli.h>` and bind argument names to data members. The field type determines how the parser reads each value. A call to `Args::parse(argc, argv)` returns `xpp::Result<Args, xpp::cli::Exit>`. Handle help and errors before starting a [Runtime](promise/executor.md). Use `xpp::PathBuf` for filesystem paths, `xpp::CString` for byte values and `xpp::OsString` for other native OS names.

With the project added to your CMake build, use `target_link_libraries(batch PRIVATE xpp)`. The `xpp` target supplies the include paths and links `xbase` for assertion reporting.

## Parse a command

This C++11 program prints the destinations in a batch of `URL FILE` pairs. Run it as `batch -vt5000 https://example.org/a a.txt https://example.org/b b.txt`.

```cpp
#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/cli.h>
#include <xpp/pair.h>
#include <xpp/path.h>

struct Args : xpp::cli::Parser<Args> {
  bool verbose = false;
  uint32_t timeout_ms = 30000;
  xpp::Vec<xpp::Pair<xpp::String, xpp::PathBuf>> files;

  static void cli(Command &cmd) {
    cmd.arg("verbose", &Args::verbose).short_name('v').help("Print the timeout");
    cmd.arg("timeout-ms", &Args::timeout_ms).short_name('t').min(1)
      .help("Deadline in milliseconds (default 30000)");
    cmd.arg("URL FILE", &Args::files).positional().help("Source and destination");
  }
};

int main(int argc, char **argv) {
  auto args = Args::parse(argc, argv);
  if (!args) return args.unwrap_err().report();

  if (args->verbose)
    std::printf("Timeout %lu ms\n", static_cast<unsigned long>(args->timeout_ms));
  for (const auto &file : args->files) {
    auto text = file.second.to_string_lossy();
    auto bytes = text.as_bytes();
    std::fwrite(bytes.data(), 1, bytes.size(), stdout);
    std::putchar('\n');
  }
}
```

`batch --help` generates the following text from the same declaration.

```text
Usage: batch [OPTIONS] <URL FILE>...

Arguments:
  URL FILE  Source and destination

Options:
  -h, --help  Show this help
  -v, --verbose  Print the timeout
  -t, --timeout-ms <VALUE>  Deadline in milliseconds (default 30000)
```

`Parser<Args>` supplies the nested `Command` type and the static `parse` function. A plain struct can instead define `static void cli(xpp::cli::Command<Args> &cmd)` and use `xpp::cli::parse<Args>(argc, argv)`. Each call constructs fresh arguments. Use the handles returned by `arg` within `cli`.

## Fields and values

| Field type | Input |
| --- | --- |
| `bool` | A named switch. Each occurrence sets the field to `true`. |
| Unsigned integer | Decimal digits within the type's range. Leading zeroes count toward `.max_digits(n)`. |
| [`xpp::String`](string.md) | One UTF-8 word. Invalid input produces a usage error. |
| [`xpp::PathBuf`](path.md) | One path word converted into native path units. Use `as_path()` for filesystem calls, `to_string_lossy()` for display, and `to_c_string()` only when a C API needs a narrow NUL-terminated path. |
| [`xpp::OsString`](path.md) | One native OS word. On Unix it keeps raw bytes. On Windows it decodes UTF-8/WTF-8 into native UTF-16 units and can preserve isolated surrogates. |
| `xpp::CString` | One argument word copied as bytes with a trailing NUL. `c_str()` exposes the terminator and `len()` excludes it. On Windows it keeps the UTF-8/WTF-8 byte form produced by `wmain`. CLI words cannot contain interior NULs, so `CString` is the only CLI field with `c_str()`. |
| [`xpp::Option<T>`](option.md) | An optional value. The default state distinguishes absence from an explicitly supplied empty string. |
| [`xpp::Vec<T>`](vec.md) | One value per occurrence, appended in input order. A positional vector consumes the remaining positional words. |
| `xpp::Vec<xpp::Pair<A, B>>` | A final positional argument that consumes pairs. An incomplete pair is a usage error. |

Named arguments retain their field initializers when omitted. Use `.required()` to require an explicit occurrence. Positional arguments are required by default, except for `Option<T>`. Use `.optional()` to keep a positional default, such as port zero for an OS-assigned port. Declare required positions first, optional positions next and a variable-length argument last.

Use a plain `bool` for a switch. Elements inside `Option`, `Vec` and positional pairs each need a [value reader](#custom-values) for one word. The parser reserves `-h` and `--help` at every level.

For unsigned values, `.min(n)` sets an inclusive lower bound and `.max_digits(n)` limits the input length. Both also apply to individual unsigned values in `Option` and `Vec`. For example, `uint16_t` with `.min(1).max_digits(5)` accepts `00080` and rejects `0`, `000080` and `65536`.

- Long options accept `--timeout-ms 5000` and `--timeout-ms=5000`. Names match exactly and are case-sensitive.
- Short options accept `-t 5000` and `-t5000`. In `-vt5000`, `v` sets the switch and `t` consumes the suffix.
- A single-value option can occur once, including across its long and short spellings. Switches and vectors accept repetitions.
- Options can appear between positional words, including between a URL and its file. A standalone `--` makes all later words literal, so `batch URL -- --help` uses `--help` as a filename. A lone `-` is a positional word.
- An option expecting a value consumes the next word even when it spells `--`, `--help` or a command name.

The parser borrows `argv` only during the call. Built-in values and diagnostics own their contents. Move the parsed object into a task if the task needs it after the caller returns. A pointer from `CString::c_str()` borrows that particular string. New native owners (`PathBuf`, `OsString`, `String`) do not guarantee NUL termination.

On Windows, `wmain(int argc, wchar_t **argv)` can pass its wide argument list to the same `parse` overload. Prefer it for file paths. The parser transports each wide word through an internal WTF-8 byte cursor. `PathBuf` and `OsString` fields decode UTF-8 and WTF-8 and reconstruct the original native UTF-16 units, including isolated surrogates. A `CString` field stores that internal byte sequence with a trailing NUL. `String` fields require strict UTF-8. An unpaired surrogate is reported as an invalid value. Narrow `main` input reaches the parser as bytes without ANSI code page conversion. `String` strictly validates those bytes as UTF-8. `PathBuf` and `OsString` decode UTF-8/WTF-8 and reject invalid bytes. `CString` keeps the original bytes. The narrow entry point cannot represent every Unicode path name. Use `wmain` when filenames must cover the full Windows Unicode range.

## Subcommands

Register each child by name and type. A group accepts named options and requires one child. A leaf can also accept positional arguments. Mark a named option `.global()` to make it available throughout its subtree.

```cpp
#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/cli.h>

struct Root : xpp::cli::Parser<Root> {
  bool verbose = false;
  static void cli(Command &cmd) {
    cmd.arg("verbose", &Root::verbose).short_name('v').global();
  }
};

struct Network : xpp::cli::Parser<Network> {
  uint32_t timeout_ms = 1000;
  static void cli(Command &cmd) {
    cmd.arg("timeout-ms", &Network::timeout_ms).min(1).global();
  }
};

struct Probe : xpp::cli::Parser<Probe> {
  uint16_t port = 0;
  static void cli(Command &cmd) {
    cmd.arg("PORT", &Probe::port).positional().min(1).max_digits(5);
  }
};

struct Status : xpp::cli::Parser<Status> {
  static void cli(Command &) {}
};

int main(int argc, char **argv) {
  auto net = xpp::cli::commands<Network>().subcommand<Probe>("probe");
  using Net = decltype(net)::Parsed;
  auto app = xpp::cli::commands<Root>()
               .subcommand("net", std::move(net))
               .subcommand<Status>("status");
  auto args = app.parse(argc, argv);
  if (!args) return args.unwrap_err().report();

  if (args->root.verbose) std::puts("Verbose mode");
  xpp::match(args->command,
    [](const Net &net) {
      std::printf("Probe port %u for %lu ms\n", static_cast<unsigned>(net.command.port),
                  static_cast<unsigned long>(net.root.timeout_ms));
    },
    [](const Status &) { std::puts("Ready"); });
}
```

`tool -v net probe 443 --timeout-ms=250` and `tool net --timeout-ms=250 probe 443 -v` write the same fields. The root owns `verbose` and the network group owns `timeout_ms`. The `status` branch only sees `verbose`. A local option must appear at its declaring level, before the child name.

The selected path shares one [argument cursor](../libx/base/flag.md#argument-cursor). A standalone `--` applies through child commands. The parser still matches the command names. `tool net probe --help` displays the full path and all visible options before checking required fields. A repeated global single-value option is an error even when its occurrences are on different levels.

### Result types

`decltype(app)::Parsed` names the success type. Apply the following rules at each level, using a nested group's success type as its child type.

| Declaration | Success type |
| --- | --- |
| `commands().subcommand<A>("a")` | `A` |
| `commands().subcommand<A>("a").subcommand<B>("b")` | `xpp::Enum<A, B>` |
| `commands<R>()` with child result `Choice` | `xpp::cli::Invocation<R, Choice>` with members `root` and `command` |

In the example, `Net` is `xpp::cli::Invocation<Network, Probe>` and the outer `command` is `xpp::Enum<Net, Status>`. [`xpp::match`](enum.md#matching-alternatives) selects a handler by type. Sibling result types must be distinct.

Call `app.parse` as many times as needed. Each call constructs objects only along the selected path and checks for conflicting visible names there. Independent branches can reuse option names. Passing `std::move(net)` transfers the subtree into `app`. Pass `net` by value to keep a separate copy for reuse.

## Custom values

Specialize `xpp::cli::Value<T>` before binding a field of type `T`. Read one borrowed word, store the converted value in `out` and return `true` on success. Returning `false` makes the parser identify the field and the offending argument. For optional and repeated values the parser default-constructs each element before calling `read`.

```cpp
#include <cstdio>

#include <xpp/c_string.h>
#include <xpp/cli.h>

enum class Format { Text, Json };

template <> struct xpp::cli::Value<Format> {
  static bool read(const char *text, Format &out) {
    xpp::CStr word(text);
    if (word == xpp::CStr("text")) out = Format::Text;
    else if (word == xpp::CStr("json")) out = Format::Json;
    else return false;
    return true;
  }
};

struct Output {
  Format format = Format::Text;
  static void cli(xpp::cli::Command<Output> &cmd) {
    cmd.arg("format", &Output::format).short_name('f').help("text or json");
  }
};

int main(int argc, char **argv) {
  auto args = xpp::cli::parse<Output>(argc, argv);
  if (!args) return args.unwrap_err().report();
  std::puts(args->format == Format::Json ? "{}" : "Ready");
}
```

## Help and diagnostics

The caller chooses whether to display an `Exit`. Its `message` is an owned `xpp::String`. `report()` prints the message with a newline and returns `code` for use in `main`.

| `ExitKind` | `code` | Stream used by `report()` | `index` |
| --- | --- | --- | --- |
| `Help` | 0 | stdout | Index of `-h` or `--help` |
| `Usage` | 2 | stderr | Offending `argv` index, counting the program as zero |
| `Schema` | 1 | stderr | −1 for an invalid declaration, such as a name collision |

A missing option value points to the option itself. A missing required field, missing command or incomplete pair points to `argc`. For example, `batch -t 0 URL FILE` reports index 2 and `batch URL` reports index 2 at the end of the input.
