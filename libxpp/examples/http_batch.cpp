/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_http_batch URL [URL ...]  --  two active GETs, at most three attempts each.

#include <cstddef>
#include <cstdio>
#include <utility>

#include <xpp/http/client.h>
#include <xpp/join_set.h>
#include <xpp/promise_combinators.h>
#include <xpp/sync/semaphore.h>

namespace {

struct Outcome {
  int    status;
  size_t bytes;
  bool   timed_out;

  static Outcome failure(const xpp::http::Error &error) {
    return {error.status() ? static_cast<int>(error.status().unwrap()) : 0, 0, error.is_timeout()};
  }

  bool retry() const {
    return timed_out || status == 502 || status == 503 || status == 504;
  }
};

struct Report {
  const char *url;
  int         attempts;
  Outcome     result;
};

struct Fetch {
  xpp::http::Client   &client;
  xpp::sync::Semaphore slots;
  const char          *url;

  // Start the deadline on admission. Read the entire body before returning
  // the slot. Backoff and time in the FIFO use no connection capacity.
  xpp::Promise<xpp::Option<Outcome>> attempt() {
    return slots.with_permit([this] { return xpp::timeout(500, get()); });
  }

#if XPP_HAS_COROUTINES
  xpp::Promise<Outcome> get() {
    auto reply = co_await client.get(url);
    if (reply.is_err()) co_return Outcome::failure(reply.unwrap_err());
    auto status = reply.unwrap().status_code();
    auto bytes  = co_await reply.unwrap().bytes();
    if (bytes.is_err()) co_return Outcome::failure(bytes.unwrap_err());
    co_return Outcome{status, bytes.unwrap().size(), false};
  }

  xpp::Promise<Report> operator()() {
    for (int n = 1;; ++n) {
      auto result = (co_await attempt()).unwrap_or(Outcome{0, 0, true});
      if (n == 3 || !result.retry()) co_return Report{url, n, result};
      co_await xpp::after(25 * n);
    }
  }
#else
  xpp::Promise<Outcome> get() {
    return client.get(url).then([](xpp::http::Result<xpp::http::Response> reply) {
      if (reply.is_err()) return xpp::resolve(Outcome::failure(reply.unwrap_err()));
      auto status = reply.unwrap().status_code();
      return reply.unwrap().bytes().then([status](xpp::http::Result<xpp::Bytes> bytes) {
        if (bytes.is_err()) return Outcome::failure(bytes.unwrap_err());
        return Outcome{status, bytes.unwrap().size(), false};
      });
    });
  }

  xpp::Promise<Report> operator()(int n = 1) {
    return attempt().then([this, n](xpp::Option<Outcome> value) {
      auto result = std::move(value).unwrap_or(Outcome{0, 0, true});
      if (n == 3 || !result.retry()) return xpp::resolve(Report{url, n, result});
      return xpp::after(25 * n).then([this, n] { return (*this)(n + 1); });
    });
  }
#endif
};

} // namespace

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: xpp_http_batch URL [URL ...]\n");
    return 1;
  }
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           built = xpp::http::Client::builder().redirect(0).build();
  if (built.is_err()) {
    std::fprintf(stderr, "cannot create HTTP client\n");
    return 1;
  }
  auto                 client = std::move(built).unwrap();
  xpp::sync::Semaphore slots(2);
  xpp::JoinSet<Report> jobs;
  for (int i = 1; i < argc; ++i)
    jobs.spawn(Fetch{client, slots, argv[i]});

  bool success = true;
  while (auto next = jobs.join_next().await()) {
    const auto &report = next.unwrap();
    const auto &result = report.result;
    std::printf("%s status=%d bytes=%zu attempts=%d timeout=%d\n", report.url, result.status,
                result.bytes, report.attempts, result.timed_out);
    if (result.status < 200 || result.status >= 300) success = false;
  }
  return success ? 0 : 1;
}
