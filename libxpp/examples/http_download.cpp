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

#include <xpp/fs/file.h>
#include <xpp/http/client.h>
#include <xpp/io/utils.h>
#include <xpp/promise/combinators.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/vec.h>

namespace {

struct Options {
  uint64_t max_bytes  = UINT64_MAX;
  uint64_t timeout_ms = 30000;
};

bool parse_number(const char *text, uint64_t &value) {
  if (!*text) return false;
  value = 0;
  for (; *text; ++text) {
    if (*text < '0' || *text > '9') return false;
    const unsigned digit = *text - '0';
    if (value > (UINT64_MAX - digit) / 10) return false;
    value = value * 10 + digit;
  }
  return true;
}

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

  static xpp::io::Result<PartialFile> create(const char *path) {
    const char    *slash    = std::strrchr(path, '/');
    const size_t   prefix   = slash ? static_cast<size_t>(slash + 1 - path) : 0;
    constexpr char suffix[] = ".xpp-download-XXXXXX";
    xpp::Vec<char> name;
    if (name.try_resize(prefix + sizeof(suffix), '\0').is_err())
      return xpp::err(xpp::io::Error(xpp::io::ErrorKind::OutOfMemory));
    std::memcpy(name.data(), path, prefix);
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
  Save(const char *path, int attempt, uint64_t limit, xpp::http::Body body)
      : path(path), attempt(attempt), limit(limit), body(std::move(body)) {}

  const char              *path;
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
    const char *destination = path;
    return xpp::work([destination] { return PartialFile::create(destination); })
      .and_then([this](PartialFile file) {
        output = xpp::some(std::move(file));
        return xpp::io::copy_counted<65536>(*this, output.unwrap().file, limit, [this](uint64_t n) {
          if (n - reported < 1024 * 1024) return;
          reported = n;
          std::fprintf(stderr, "%s attempt=%d progress=%" PRIu64 "\n", path, attempt, n);
        });
      })
      .and_then(
        [this](uint64_t n) { return output.unwrap().file.close().map_ok([n] { return n; }); })
      .and_then([this](uint64_t n) -> xpp::io::Result<uint64_t> {
        // Publish only a closed, complete file. link fails atomically if
        // another download or an existing file already occupies the path.
        if (::link(output.unwrap().name.data(), path) != 0)
          return xpp::err(xpp::io::Error::from_errno(errno));
        return xpp::ok(n);
      })
      .then([this](xpp::io::Result<uint64_t> saved) {
        if (!saved) {
          std::fprintf(stderr, "%s attempt=%d %s\n", path, attempt, saved.unwrap_err().message());
          return interrupted ? Step::Retry : Step::Failed;
        }
        std::printf("%s bytes=%" PRIu64 " attempts=%d\n", path, *saved, attempt);
        return Step::Saved;
      });
  }
};

struct Download {
  Download(xpp::http::Client &client, const Options &options,
           const xpp::sync::CancellationToken &stop, const char *url, const char *path)
      : client(client), options(options), stop(stop), url(url), path(path) {}

  xpp::http::Client                  &client;
  const Options                      &options;
  const xpp::sync::CancellationToken &stop;
  const char                         *url;
  const char                         *path;
  int                                 attempts = 0;

  xpp::Promise<Step> attempt() {
    ++attempts;
    auto request = client.get(url).then([this](xpp::http::Result<xpp::http::Response> reply) {
      if (!reply) {
        const auto &error = reply.unwrap_err();
        auto        text  = error.to_string();
        std::fprintf(stderr, "%s attempt=%d %.*s\n", path, attempts, static_cast<int>(text.len()),
                     reinterpret_cast<const char *>(text.as_bytes().data()));
        const bool retry = error.is_timeout() || error.is_connect() || error.is_io();
        return xpp::resolve(retry ? Step::Retry : Step::Failed);
      }
      const int status = reply->status_code();
      if (status != 200) {
        std::fprintf(stderr, "%s attempt=%d HTTP %d\n", path, attempts, status);
        return xpp::resolve(status == 502 || status == 503 || status == 504 ? Step::Retry
                                                                            : Step::Failed);
      }
      return xpp::lazy(Save(path, attempts, options.max_bytes, reply->into_body()));
    });
    return xpp::timeout(options.timeout_ms, std::move(request))
      .then([this](xpp::Option<Step> step) {
        if (step) return step.unwrap();
        std::fprintf(stderr, "%s attempt=%d timed out\n", path, attempts);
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

int usage() {
  std::fprintf(
    stderr, "usage: xpp_http_download [--max-bytes N] [--timeout-ms N] URL FILE [URL FILE ...]\n");
  return 1;
}

struct Downloads {
  Downloads(int argc, int next, char **argv, const Options &options)
      : argc(argc), next(next), argv(argv), options(options) {}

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
      for (; next < argc; next += 2)
        std::fprintf(stderr, "%s cancelled\n", argv[next + 1]);
      return success && !stop->signal.is_cancelled() ? 0 : 1;
    });
    return stop->drain(std::move(downloads),
                       "Cancelling unfinished downloads after shutdown timeout", 1);
  }

  // Both workers share the root task's loop. Claim a pair only when a
  // worker is free and admission is still open.
  xpp::Promise<void> worker() {
    return xpp::repeat_while([this] {
      if (next == argc || stop->signal.is_cancelled()) return xpp::resolve(false);
      const char *url  = argv[next++];
      const char *path = argv[next++];
      return xpp::lazy(Download(client, options, stop->signal, url, path)).then([this](bool saved) {
        if (!saved) success = false;
        return true;
      });
    });
  }

  int                        argc;
  int                        next;
  char                     **argv;
  Options                    options;
  xpp::Rc<example::Shutdown> stop = xpp::Rc<example::Shutdown>::make();
  xpp::http::Client          client;
  bool                       success = true;
};

} // namespace

int main(int argc, char **argv) {
  Options options;
  int     next = 1;
  while (next < argc && argv[next][0] == '-') {
    if (next + 1 == argc) return usage();
    if (std::strcmp(argv[next], "--max-bytes") == 0) {
      if (!parse_number(argv[next + 1], options.max_bytes)) return usage();
    } else if (std::strcmp(argv[next], "--timeout-ms") == 0) {
      if (!parse_number(argv[next + 1], options.timeout_ms) || !options.timeout_ms ||
          options.timeout_ms > UINT32_MAX)
        return usage();
    } else {
      return usage();
    }
    next += 2;
  }
  if (next == argc || (argc - next) % 2) return usage();
  xpp::Runtime runtime;
  return runtime.block_on(Downloads(argc, next, argv, options));
}
