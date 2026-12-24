/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_http_batch URL [URL ...]  --  two active GETs, at most three attempts each.

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/http/client.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>
#include <xpp/sync/semaphore.h>

namespace {

struct Outcome {
  int      status;
  uint64_t bytes;
  bool     timed_out;

  static Outcome failure(const xpp::http::Error &error) {
    return {error.status() ? static_cast<int>(error.status().unwrap()) : 0, 0, error.is_timeout()};
  }

  bool retry() const {
    return timed_out || status == 502 || status == 503 || status == 504;
  }
};

struct Fetch {
  xpp::http::Client    &client;
  xpp::sync::Semaphore &slots;
  const char           *url;
  int                   attempts;

  // Start the deadline on admission. Read the entire body before returning
  // the slot. Backoff and time in the FIFO use no connection capacity.
  xpp::Promise<xpp::Option<Outcome>> attempt() {
    return slots.with_permit([this] {
      ++attempts;
      auto request = client.get(url).then([](xpp::http::Result<xpp::http::Response> reply) {
        if (!reply) return xpp::resolve(Outcome::failure(reply.unwrap_err()));
        if (auto size = reply->body().remaining_size())
          return xpp::resolve(Outcome{reply->status_code(), size.unwrap(), false});
        Outcome initial{reply->status_code(), 0, false};
        return reply->into_body().into_stream().fold(
          initial, [](Outcome total, xpp::http::Result<xpp::Bytes> chunk) -> Outcome {
            if (!chunk) return Outcome::failure(chunk.unwrap_err());
            total.bytes += chunk->size();
            return total;
          });
      });
      return xpp::timeout(500, std::move(request));
    });
  }

  bool report(Outcome result) const {
    std::printf("%s status=%d bytes=%" PRIu64 " attempts=%d timeout=%d\n", url, result.status,
                result.bytes, attempts, result.timed_out);
    return result.status >= 200 && result.status < 300;
  }

  xpp::Promise<bool> operator()() {
#if XPP_HAS_COROUTINES
    for (;;) {
      auto result = (co_await attempt()).unwrap_or(Outcome{0, 0, true});
      if (attempts == 3 || !result.retry()) co_return report(result);
      co_await xpp::after(25 * attempts);
    }
#else
    return attempt().then([this](xpp::Option<Outcome> value) {
      auto result = std::move(value).unwrap_or(Outcome{0, 0, true});
      if (attempts == 3 || !result.retry()) return xpp::resolve(report(result));
      return xpp::after(25 * attempts).then([this] { return (*this)(); });
    });
#endif
  }
};

struct Batch {
  xpp::Promise<int> operator()(int argc, char **argv) {
    auto built = xpp::http::Client::builder().redirect(0).build();
    if (built.is_err()) {
      std::fprintf(stderr, "cannot create HTTP client\n");
      return xpp::resolve(1);
    }
    client = std::move(built).unwrap();
    // Allow two more URLs to make progress while other URLs are backing off.
    auto requests = xpp::for_each_concurrent(argv + 1, argv + argc, 4, [this](const char *url) {
      return xpp::lazy(Fetch{client, slots, url, 0}).then([this](bool ok) {
        if (!ok) success = false;
      });
    });
    return requests.then([this] { return success ? 0 : 1; });
  }

  xpp::http::Client    client;
  xpp::sync::Semaphore slots{2};
  bool                 success = true;
};

} // namespace

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: xpp_http_batch URL [URL ...]\n");
    return 1;
  }
  xpp::Runtime runtime;
  return runtime.block_on(Batch{}, argc, argv);
}
