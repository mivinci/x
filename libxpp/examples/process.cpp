/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_process [--timeout-ms N] [--max-bytes N] -- PROGRAM [ARG ...]

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include <cstddef>
#include <cstdint>
#include <cstdio>

#include <xpp/cli.h>
#include <xpp/process.h>
#include <xpp/runtime.h>

namespace {

struct Args : xpp::cli::Parser<Args> {
  uint64_t                timeout_ms = 30000;
  size_t                  max_bytes  = xpp::process::default_output_limit;
  xpp::OsString           program;
  xpp::Vec<xpp::OsString> arguments;

  static void cli(Command &cmd) {
    cmd.arg("timeout-ms", &Args::timeout_ms)
      .short_name('t')
      .min(1)
      .help("Deadline in milliseconds (default 30000)");
    cmd.arg("max-bytes", &Args::max_bytes)
      .short_name('m')
      .help("Combined stdout and stderr limit in bytes (default 16 MiB)");
    cmd.arg("PROGRAM", &Args::program).positional().help("Executable to run");
    cmd.arg("ARG", &Args::arguments)
      .positional()
      .optional()
      .help("Child arguments. Use -- before PROGRAM to pass options through");
  }
};

bool forward(FILE *file, const xpp::Bytes &bytes) {
  if (bytes.empty()) return true;
  return std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size() && std::fflush(file) == 0;
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stderr), _O_BINARY);
#else
int main(int argc, char **argv) {
#endif
  auto args = Args::parse(argc, argv);
  if (!args) return args.unwrap_err().report();

  xpp::process::Command command(args->program);
  for (const auto &arg : args->arguments)
    command.arg(arg);

  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) {
    std::fprintf(stderr, "runtime: %s\n", xpp::runtime_error_message(runtime.unwrap_err()));
    return 1;
  }
  auto result = runtime->block_on([&] {
    return xpp::task::scope_for(
      args->timeout_ms,
      [&](xpp::task::Scope group) { return command.output(group, args->max_bytes); }, 250);
  });

  if (!result) {
    std::fprintf(stderr, "process timed out\n");
    return 124;
  }
  auto &output = result.unwrap();
  if (!output) {
    auto error = output.unwrap_err();
    std::fprintf(stderr, "process failed: %s\n", error.message());
    return error.kind() == xpp::io::ErrorKind::NotFound ? 127 : 125;
  }

  bool sent = forward(stdout, output->out);
  if (!forward(stderr, output->err) || !sent) return 125;
  if (auto signal = output->status.signal()) return 128 + signal.unwrap();
  return output->status.code().unwrap();
}
