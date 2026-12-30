/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_EXAMPLES_SHUTDOWN_H
#define XPP_EXAMPLES_SHUTDOWN_H

#include <cstdio>
#include <utility>

#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/signal.h>
#include <xpp/sync/cancellation_token.h>

namespace example {

// Keep the subscription alive until the example has finished draining.
class Shutdown {
public:
  xpp::io::Result<void> install() {
    auto result = xpp::signal::listen_shutdown();
    XPP_IF_OK(watch, result) {
      signal  = watch->token();
      m_watch = std::move(*watch);
      return xpp::ok;
    }
    return xpp::err(result.unwrap_err());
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
  xpp::Option<xpp::signal::Signal> m_watch;
};

} // namespace example

#endif // XPP_EXAMPLES_SHUTDOWN_H
