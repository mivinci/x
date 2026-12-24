/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_EXAMPLES_SHUTDOWN_H
#define XPP_EXAMPLES_SHUTDOWN_H

#include <csignal>
#include <cstdio>
#include <utility>

#include <xpp/io/error.h>
#include <xpp/promise/combinators.h>
#include <xpp/sync/cancellation_token.h>

#include <x/base/event.h>

namespace example {

// The root task owns the registration. xSignal borrows the token's address
// until the task unregisters both signals on the same loop.
class Shutdown {
public:
  Shutdown()                            = default;
  Shutdown(const Shutdown &)            = delete;
  Shutdown &operator=(const Shutdown &) = delete;

  xpp::io::Result<void> install() {
    auto rc = xSignal(SIGINT, stop, &signal);
    if (rc != xErrno_Ok) return xpp::err(xpp::io::Error::from_xerrno(rc));
    rc = xSignal(SIGTERM, stop, &signal);
    if (rc != xErrno_Ok) {
      xSignal(SIGINT, nullptr, nullptr);
      return xpp::err(xpp::io::Error::from_xerrno(rc));
    }
    installed = true;
    return xpp::ok;
  }

  ~Shutdown() {
    if (!installed) return;
    xSignal(SIGINT, nullptr, nullptr);
    xSignal(SIGTERM, nullptr, nullptr);
  }

  // Stop admission on the first signal. Start the grace period at that
  // point, even when the service has already run for a long time.
  xpp::Promise<int> drain(xpp::Promise<int> service, const char *message,
                          int timeout_status = 0) const {
    auto expired = signal.cancelled().then([] { return xpp::after(2000); });
    return xpp::race(std::move(service), expired.then([message, timeout_status] {
      std::fprintf(stderr, "%s\n", message);
      return timeout_status;
    }));
  }

  xpp::sync::CancellationToken signal;

private:
  static void stop(int, void *arg) {
    static_cast<xpp::sync::CancellationToken *>(arg)->cancel();
  }
  bool installed = false;
};

} // namespace example

#endif // XPP_EXAMPLES_SHUTDOWN_H
