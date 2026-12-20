/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_EXAMPLES_SERVER_H
#define XPP_EXAMPLES_SERVER_H

#include <csignal>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <utility>

#include <xpp/net/tcp.h>

#include <x/base/event.h>

namespace example {

inline std::string loopback(const char *port) {
  std::string value(port);
  if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos ||
      value.size() > 5 || std::stoul(value) > 65535)
    throw std::invalid_argument("expected a port from 0 to 65535");
  return "127.0.0.1:" + value;
}

inline xpp::net::TcpListener listen(const char *port) {
  auto address = loopback(port);
  auto bound = xpp::net::TcpListener::bind(address.c_str()).await();
  if (bound.is_err()) throw std::runtime_error("cannot bind " + address);
  auto listener = std::move(bound).unwrap();
  std::printf("Listening on 127.0.0.1:%u\n", listener.local_addr().unwrap().port());
  std::fflush(stdout);
  return listener;
}

// xSignal dispatches on the current loop. Unregister before destroying
// the resolver, including when startup fails or the server exits early.
class Shutdown {
public:
  Shutdown() {
    if (xSignal(SIGINT, stop, &signal.second) != xErrno_Ok ||
        xSignal(SIGTERM, stop, &signal.second) != xErrno_Ok) {
      xSignal(SIGINT, nullptr, nullptr);
      throw std::runtime_error("cannot register shutdown signals");
    }
  }

  ~Shutdown() {
    xSignal(SIGINT, nullptr, nullptr);
    xSignal(SIGTERM, nullptr, nullptr);
  }

  xpp::Promise<void> wait() {
    return std::move(signal.first);
  }

private:
  static void stop(int, void *arg) {
    static_cast<xpp::PromiseResolver<void> *>(arg)->resolve();
  }
  std::pair<xpp::Promise<void>, xpp::PromiseResolver<void>> signal = xpp::async<void>();
};

} // namespace example

#endif // XPP_EXAMPLES_SERVER_H
