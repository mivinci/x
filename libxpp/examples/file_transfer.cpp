/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_file_transfer host:port file [file ...]  --  verify files against xpp_framed_echo.

#include <arpa/inet.h>

#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/cli.h>
#include <xpp/fs/file.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/task/join_set.h>
#include <xpp/vec.h>

namespace {

constexpr size_t kFrameSize = 64 * 1024;

struct Args : xpp::cli::Parser<Args> {
  xpp::CString           address;
  xpp::Vec<xpp::PathBuf> files;

  static void cli(Command &cmd) {
    cmd.arg("HOST:PORT", &Args::address).positional().help("Address of xpp_framed_echo");
    cmd.arg("FILE", &Args::files).positional().help("Files to send and verify");
  }
};

// xpp::io::copy_counted owns the input buffer until write() settles. Reuse a single
// frame for the request and reply, and compare it with that original input.
struct Transfer {
  Transfer(const xpp::CString &address, const xpp::PathBuf &path) : address(address), path(path) {}

  xpp::io::Result<size_t> verify(const void *data, size_t len) {
    uint32_t size;
    std::memcpy(&size, frame.data(), sizeof(size));
    if (ntohl(size) != len || std::memcmp(frame.data() + sizeof(size), data, len) != 0)
      return xpp::err(xpp::io::Error(xpp::io::ErrorKind::InvalidData));
    return xpp::ok(len);
  }

  xpp::Promise<xpp::io::Result<size_t>> write(const void *data, size_t len) {
    // Match the copy buffer and allow short writes for larger inputs.
    if (len > kFrameSize) len = kFrameSize;
    const uint32_t size = htonl(static_cast<uint32_t>(len));
    if (frame.try_resize(sizeof(size) + len, 0).is_err())
      return xpp::resolve<xpp::io::Result<size_t>>(
        xpp::err(xpp::io::Error(xpp::io::ErrorKind::OutOfMemory)));
    std::memcpy(frame.data(), &size, sizeof(size));
    std::memcpy(frame.data() + sizeof(size), data, len);
    return exchange(data, len);
  }

  xpp::Promise<xpp::io::Result<size_t>> exchange(const void *data, size_t len) {
#if XPP_HAS_COROUTINES
    auto sent = co_await xpp::io::write_all(peer, frame.data(), frame.len());
    if (!sent) co_return xpp::err(sent.unwrap_err());
    auto reply = co_await xpp::io::read_exact(peer, frame.data(), frame.len());
    if (!reply) co_return xpp::err(reply.unwrap_err());
    co_return verify(data, len);
#else
    return xpp::io::write_all(peer, frame.data(), frame.len())
      .and_then([this] { return xpp::io::read_exact(peer, frame.data(), frame.len()); })
      .and_then([this, data, len] { return verify(data, len); });
#endif
  }

  xpp::Promise<xpp::io::Result<uint64_t>> operator()() {
#if XPP_HAS_COROUTINES
    auto opened = co_await xpp::fs::File::open(path.as_path());
    if (!opened) co_return xpp::err(opened.unwrap_err());
    auto connected = co_await xpp::net::TcpStream::connect(address.c_str());
    if (!connected) co_return xpp::err(connected.unwrap_err());
    peer = std::move(connected).unwrap();
    co_return co_await xpp::io::copy_counted<kFrameSize>(*opened, *this);
#else
    return xpp::fs::File::open(path.as_path())
      .and_then([this](xpp::fs::File opened) {
        file = std::move(opened);
        return xpp::net::TcpStream::connect(address.c_str());
      })
      .and_then([this](xpp::net::TcpStream connected) {
        peer = std::move(connected);
        return xpp::io::copy_counted<kFrameSize>(file, *this);
      });
#endif
  }

  xpp::CString address;
  xpp::PathBuf path;
#if !XPP_HAS_COROUTINES
  xpp::fs::File file;
#endif
  xpp::net::TcpStream peer;
  xpp::Vec<uint8_t>   frame;
};

struct Report {
  xpp::PathBuf                           path;
  xpp::Option<xpp::io::Result<uint64_t>> outcome; // None means a sibling failed first.

  void print() const {
    if (outcome && outcome.unwrap().is_ok()) {
      const auto native = path.as_path().as_native();
      if (!native.empty()) std::fwrite(native.data(), 1, native.size(), stdout);
      std::printf(" verified=%" PRIu64 "\n", *outcome.unwrap());
      return;
    }
    auto        display = path.to_string_lossy();
    const int   length  = static_cast<int>(display.len());
    const char *text    = length ? reinterpret_cast<const char *>(display.as_bytes().data()) : "";
    if (!outcome)
      std::fprintf(stderr, "%.*s cancelled\n", length, text);
    else
      std::fprintf(stderr, "%.*s failed: %s\n", length, text,
                   outcome.unwrap().unwrap_err().message());
  }
};

struct FileJob {
  xpp::CString                 address;
  xpp::PathBuf                 path;
  xpp::sync::CancellationToken stop;

  xpp::Promise<Report> operator()() {
    auto cancelled =
      stop.cancelled().then([] { return xpp::Option<xpp::io::Result<uint64_t>>(xpp::none); });
    auto admitted = xpp::timeout(5000, xpp::lazy(Transfer(address, path)))
                      .then([this](xpp::Option<xpp::io::Result<uint64_t>> result) {
                        if (!result)
                          result = xpp::io::Result<uint64_t>(
                            xpp::err, xpp::io::Error(xpp::io::ErrorKind::TimedOut));
                        if (result.unwrap().is_err()) stop.cancel();
                        return result;
                      });
    return xpp::race(std::move(cancelled), std::move(admitted))
      .then([this](xpp::Option<xpp::io::Result<uint64_t>> result) {
        return Report{std::move(path), std::move(result)};
      });
  }
};

struct Batch {
  explicit Batch(Args args) : args(std::move(args)) {}

  xpp::Promise<bool> step() {
    while (index < args.files.len() && tasks.size() < 2 && !stop.is_cancelled()) {
      tasks.spawn_local(FileJob{args.address, std::move(args.files[index++]), stop});
    }
    if (tasks.empty()) return xpp::resolve(false);
    return tasks.join_next().then([](xpp::Option<Report> next) {
      next.unwrap().print();
      return true;
    });
  }

  xpp::Promise<int> operator()() {
    return xpp::repeat_while([this] { return step(); }).then([this] {
      for (; index < args.files.len(); ++index)
        Report{std::move(args.files[index]), xpp::none}.print();
      return stop.is_cancelled() ? 1 : 0;
    });
  }

  Args                         args;
  size_t                       index = 0;
  xpp::sync::CancellationToken stop;
  xpp::task::JoinSet<Report>   tasks;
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
  return runtime->block_on(Batch(std::move(*args)));
}
