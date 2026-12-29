/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_http_download [--max-bytes N] [--timeout-ms N] URL FILE [URL FILE ...]

#include "shutdown.h"

#include <unistd.h>

#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <xpp/cli.h>
#include <xpp/fs/file.h>
#include <xpp/http/client.h>
#include <xpp/io/utils.h>
#include <xpp/pair.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/vec.h>

namespace {

struct Args : xpp::cli::Parser<Args> {
  uint64_t max_bytes  = UINT64_MAX;
  uint32_t timeout_ms = 30000;

  xpp::Vec<xpp::Pair<xpp::CString, xpp::PathBuf>> files;

  static void cli(Command &cmd) {
    cmd.arg("max-bytes", &Args::max_bytes).short_name('m').help("Size limit per file in bytes");
    cmd.arg("timeout-ms", &Args::timeout_ms)
      .short_name('t')
      .min(1)
      .help("Deadline per attempt in milliseconds (default 30000)");
    cmd.arg("URL FILE", &Args::files).positional().help("Download each URL to a new file");
  }
};

// Create in the destination directory. The worker owns the temporary name
// even if the deadline expires before its result reaches the event loop.
struct PartialFile {
  PartialFile(xpp::Vec<char> name, int fd)
      : name(std::move(name)), file(xpp::fs::File::from_raw_fd(fd)) {}
  PartialFile(PartialFile &&) = default;
  ~PartialFile() {
    if (!name.empty() && ::unlink(name.data()) != 0)
      std::fprintf(stderr, "Cannot remove %s (errno %d)\n", name.data(), errno);
  }

  static xpp::io::Result<PartialFile> create(const xpp::CString &path) {
    const char       *text     = path.c_str();
    const char       *slash    = std::strrchr(text, '/');
    const size_t      prefix   = slash ? static_cast<size_t>(slash + 1 - text) : 0;
    static const char suffix[] = ".xpp-download-XXXXXX";
    xpp::Vec<char>    name;
    if (name.try_resize(prefix + sizeof(suffix), '\0').is_err())
      return xpp::err(xpp::io::Error(xpp::io::ErrorKind::OutOfMemory));
    std::memcpy(name.data(), text, prefix);
    std::memcpy(name.data() + prefix, suffix, sizeof(suffix));
    int fd = ::mkstemp(name.data());
    if (fd < 0) return xpp::err(xpp::io::Error::from_errno(errno));
    return xpp::ok(PartialFile(std::move(name), fd));
  }

  xpp::Vec<char> name;
  xpp::fs::File  file;
};

enum class Step {
  Saved,
  Retry,
  Failed
};

struct Save {
  Save(const xpp::CString &path, int attempt, uint64_t limit, xpp::http::Body body)
      : path(path), attempt(attempt), limit(limit), body(std::move(body)) {}

  const xpp::CString      &path;
  int                      attempt;
  uint64_t                 limit;
  xpp::http::Body          body;
  xpp::Option<PartialFile> output;
  uint64_t                 reported    = 0;
  bool                     interrupted = false;

  // A failed body read can be retried. A file error must reach the caller
  // even when both failures map to the same I/O error kind.
  xpp::Promise<xpp::io::Result<size_t>> read(void *buf, size_t len) {
    return body.read(buf, len).map_err([this](xpp::io::Error e) {
      interrupted = true;
      return e;
    });
  }

  xpp::Promise<Step> operator()() {
    // Copy the destination into the worker in case it outlives the root task.
    const auto &destination = path;
    return xpp::work([destination] { return PartialFile::create(destination); })
      .and_then([this](PartialFile file) {
        output = xpp::some(std::move(file));
        return xpp::io::copy_counted<65536>(*this, output.unwrap().file, limit, [this](uint64_t n) {
          if (n - reported < 1024 * 1024) return;
          reported = n;
          std::fprintf(stderr, "%s attempt=%d progress=%" PRIu64 "\n", path.c_str(), attempt, n);
        });
      })
      .and_then(
        [this](uint64_t n) { return output.unwrap().file.close().map_ok([n] { return n; }); })
      .and_then([this](uint64_t n) -> xpp::io::Result<uint64_t> {
        // Publish only a closed, complete file. link fails atomically if
        // another download or an existing file already occupies the path.
        if (::link(output.unwrap().name.data(), path.c_str()) != 0)
          return xpp::err(xpp::io::Error::from_errno(errno));
        return xpp::ok(n);
      })
      .then([this](xpp::io::Result<uint64_t> saved) {
        if (!saved) {
          std::fprintf(stderr, "%s attempt=%d %s\n", path.c_str(), attempt,
                       saved.unwrap_err().message());
          return interrupted ? Step::Retry : Step::Failed;
        }
        std::printf("%s bytes=%" PRIu64 " attempts=%d\n", path.c_str(), *saved, attempt);
        return Step::Saved;
      });
  }
};

struct Download {
  Download(xpp::http::Client &client, const Args &args, const xpp::sync::CancellationToken &stop,
           const xpp::CString &url, xpp::CString path)
      : client(client), args(args), stop(stop), url(url), path(std::move(path)) {}

  xpp::http::Client                  &client;
  const Args                         &args;
  const xpp::sync::CancellationToken &stop;
  const xpp::CString                 &url;
  xpp::CString                        path;
  int                                 attempts = 0;

  xpp::Promise<Step> attempt() {
    ++attempts;
    auto request =
      client.get(url.c_str()).then([this](xpp::http::Result<xpp::http::Response> reply) {
        if (!reply) {
          const auto &error = reply.unwrap_err();
          auto        text  = error.to_string();
          std::fprintf(stderr, "%s attempt=%d %.*s\n", path.c_str(), attempts,
                       static_cast<int>(text.len()),
                       reinterpret_cast<const char *>(text.as_bytes().data()));
          const bool retry = error.is_timeout() || error.is_connect() || error.is_io();
          return xpp::resolve(retry ? Step::Retry : Step::Failed);
        }
        const int status = reply->status_code();
        if (status != 200) {
          std::fprintf(stderr, "%s attempt=%d HTTP %d\n", path.c_str(), attempts, status);
          return xpp::resolve(status == 502 || status == 503 || status == 504 ? Step::Retry
                                                                              : Step::Failed);
        }
        return xpp::lazy(Save(path, attempts, args.max_bytes, reply->into_body()));
      });
    return xpp::timeout(args.timeout_ms, std::move(request)).then([this](xpp::Option<Step> step) {
      if (step) return step.unwrap();
      std::fprintf(stderr, "%s attempt=%d timed out\n", path.c_str(), attempts);
      return Step::Retry;
    });
  }

#if XPP_HAS_COROUTINES
  xpp::Promise<bool> operator()() {
    while (!stop.is_cancelled()) {
      auto step = co_await attempt();
      if (step != Step::Retry || attempts == 3 || stop.is_cancelled())
        co_return step == Step::Saved;
      co_await xpp::after(25 * attempts);
    }
    co_return false;
  }
#else
  bool saved = false;

  xpp::Promise<bool> run_once() {
    if (stop.is_cancelled()) return xpp::resolve(false);
    return attempt().then([this](Step step) {
      saved = step == Step::Saved;
      return step == Step::Retry && attempts < 3 && !stop.is_cancelled();
    });
  }

  xpp::Promise<bool> operator()() {
    // End each attempt's lifetime before waiting to retry. A recursive
    // continuation would keep earlier partial files and buffers alive.
    return xpp::repeat_while([this] {
             if (!attempts) return run_once();
             return xpp::after(25 * attempts).then([this] { return run_once(); });
           })
      .then([this] { return saved; });
  }
#endif
};

struct Downloads {
  explicit Downloads(Args args) : args(std::move(args)) {}

  xpp::Promise<int> operator()() {
    if (!stop->install()) {
      std::fprintf(stderr, "Cannot register shutdown signals\n");
      return xpp::resolve(1);
    }
    auto built = xpp::http::Client::builder().redirect(0).error_for_status(false).build();
    if (!built) {
      std::fprintf(stderr, "Cannot create HTTP client\n");
      return xpp::resolve(1);
    }
    client         = std::move(built).unwrap();
    auto downloads = xpp::all(worker(), worker()).then([this] {
      for (; next < args.files.len(); ++next) {
        auto        display = args.files[next].second.to_string_lossy();
        const char *text =
          display.empty() ? "" : reinterpret_cast<const char *>(display.as_bytes().data());
        std::fprintf(stderr, "%.*s cancelled\n", static_cast<int>(display.len()), text);
      }
      return success && !stop->signal.is_cancelled() ? 0 : 1;
    });
    return stop->drain(std::move(downloads),
                       "Cancelling unfinished downloads after shutdown timeout", 1);
  }

  // Both workers share the root task's loop. Claim a pair only when a
  // worker is free and admission is still open.
  xpp::Promise<void> worker() {
    return xpp::repeat_while([this] {
      if (next == args.files.len() || stop->signal.is_cancelled()) return xpp::resolve(false);
      const auto &file        = args.files[next++];
      auto        destination = file.second.as_path().to_c_string();
      if (!destination) {
        std::fprintf(stderr, "invalid destination path\n");
        success = false;
        return xpp::resolve(true);
      }
      return xpp::lazy(
               Download(client, args, stop->signal, file.first, std::move(destination).unwrap()))
        .then([this](bool saved) {
          if (!saved) success = false;
          return true;
        });
    });
  }

  Args                       args;
  size_t                     next = 0;
  xpp::Rc<example::Shutdown> stop = xpp::Rc<example::Shutdown>::make();
  xpp::http::Client          client;
  bool                       success = true;
};

} // namespace

int main(int argc, char **argv) {
  auto args = Args::parse(argc, argv);
  if (!args) return args.unwrap_err().report();
  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) {
    std::fprintf(stderr, "runtime: %s\n", xpp::runtime_error_message(runtime.unwrap_err()));
    return 1;
  }
  return runtime->block_on(Downloads(std::move(*args)));
}
