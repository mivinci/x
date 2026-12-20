/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_http_batch URL [URL ...]  --  two active GETs, at most three attempts each.

#include <cstddef>
#include <cstdio>
#include <stdexcept>
#include <utility>

#include <xpp/http/client.h>
#include <xpp/join_set.h>
#include <xpp/sync/semaphore.h>

namespace {

using namespace xpp;

struct Outcome {
  int status;
  size_t bytes;
  bool timed_out;

  static Outcome failure(const http::Error &error) {
    return {error.status() ? static_cast<int>(error.status().unwrap()) : 0, 0, error.is_timeout()};
  }

  bool retry() const {
    return timed_out || status == 502 || status == 503 || status == 504;
  }
};

struct Report {
  const char *url;
  int attempts;
  Outcome result;
};

struct Fetch {
  http::Client &client;
  sync::Semaphore slots;
  const char *url;

  // Start the deadline on admission. Read the entire body before returning
  // the slot. Backoff and time in the FIFO use no connection capacity.
  Promise<Option<Outcome>> attempt() {
    return slots.with_permit([this] { return timeout(500, get()); });
  }

#if XPP_HAS_COROUTINES
  Promise<Outcome> get() {
    auto reply = co_await client.get(url);
    if (reply.is_err()) co_return Outcome::failure(reply.unwrap_err());
    auto status = reply.unwrap().status_code();
    auto bytes = co_await reply.unwrap().bytes();
    if (bytes.is_err()) co_return Outcome::failure(bytes.unwrap_err());
    co_return Outcome{status, bytes.unwrap().size(), false};
  }

  Promise<Report> operator()() {
    for (int n = 1;; ++n) {
      auto result = (co_await attempt()).unwrap_or(Outcome{0, 0, true});
      if (n == 3 || !result.retry()) co_return Report{url, n, result};
      co_await after(25 * n);
    }
  }
#else
  Promise<Outcome> get() {
    return client.get(url).then([](http::Result<http::Response> reply) {
      if (reply.is_err()) return resolve(Outcome::failure(reply.unwrap_err()));
      auto status = reply.unwrap().status_code();
      return reply.unwrap().bytes().then([status](http::Result<Bytes> bytes) {
        if (bytes.is_err()) return Outcome::failure(bytes.unwrap_err());
        return Outcome{status, bytes.unwrap().size(), false};
      });
    });
  }

  Promise<Report> operator()(int n = 1) {
    return attempt().then([this, n](Option<Outcome> value) {
      auto result = std::move(value).unwrap_or(Outcome{0, 0, true});
      if (n == 3 || !result.retry()) return resolve(Report{url, n, result});
      return after(25 * n).then([this, n] { return (*this)(n + 1); });
    });
  }
#endif
};

} // namespace

int main(int argc, char **argv) try {
  if (argc < 2) throw std::invalid_argument("usage: xpp_http_batch URL [URL ...]");
  EventLoop loop;
  WaitScope scope(loop);
  auto built = http::Client::builder().redirect(0).build();
  if (built.is_err()) throw std::runtime_error("cannot create HTTP client");
  auto client = std::move(built).unwrap();
  sync::Semaphore slots(2);
  JoinSet<Report> jobs;
  for (int i = 1; i < argc; ++i) jobs.spawn(Fetch{client, slots, argv[i]});

  bool success = true;
  while (auto next = jobs.join_next().await()) {
    const auto &report = next.unwrap();
    const auto &result = report.result;
    std::printf("%s status=%d bytes=%zu attempts=%d timeout=%d\n", report.url, result.status,
                result.bytes, report.attempts, result.timed_out);
    if (result.status < 200 || result.status >= 300) success = false;
  }
  return success ? 0 : 1;
} catch (const std::exception &e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}
