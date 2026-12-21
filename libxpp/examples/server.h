/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_EXAMPLES_SERVER_H
#define XPP_EXAMPLES_SERVER_H

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/io/error.h>
#include <xpp/net/tcp.h>
#include <xpp/promise.h>

#include <x/base/event.h>

namespace example {

inline int fail(const char *message) {
  std::fprintf(stderr, "%s\n", message);
  return 1;
}

inline xpp::io::Result<uint16_t> port_number(const char *text) {
  const xpp::io::Error invalid(xpp::io::ErrorKind::InvalidInput);
  if (!*text) return xpp::err(invalid);
  unsigned value = 0;
  for (unsigned i = 0; text[i]; ++i) {
    if (i >= 5 || text[i] < '0' || text[i] > '9') return xpp::err(invalid);
    value = value * 10 + (text[i] - '0');
  }
  if (value > 65535) return xpp::err(invalid);
  return xpp::ok(static_cast<uint16_t>(value));
}

inline xpp::io::Result<xpp::net::TcpListener> listen(const char *port) {
  auto number = port_number(port);
  if (number.is_err()) return xpp::err(number.unwrap_err());
  auto addr  = xpp::net::SocketAddrV4::from(xpp::net::Ipv4Addr::localhost(), number.unwrap());
  auto bound = xpp::net::TcpListener::bind(xpp::net::SocketAddr::from(addr)).await();
  if (bound.is_err()) return bound;
  auto local = bound.unwrap().local_addr();
  if (!local) return xpp::err(xpp::io::Error(xpp::io::ErrorKind::AddrNotAvailable));
  std::printf("Listening on 127.0.0.1:%u\n", static_cast<unsigned>(local.unwrap().port()));
  std::fflush(stdout);
  return bound;
}

// xSignal dispatches on the current loop. The resolver stays at a fixed
// address until both signal handlers have been unregistered.
class Shutdown {
public:
  xpp::io::Result<void> install() {
    auto rc = xSignal(SIGINT, stop, &signal.second);
    if (rc != xErrno_Ok) return xpp::err(xpp::io::Error::from_xerrno(rc));
    rc = xSignal(SIGTERM, stop, &signal.second);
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

  xpp::Promise<void> wait() {
    return std::move(signal.first);
  }

private:
  static void stop(int, void *arg) {
    static_cast<xpp::PromiseResolver<void> *>(arg)->resolve();
  }
  decltype(xpp::async<void>()) signal    = xpp::async<void>();
  bool                         installed = false;
};

} // namespace example

#endif // XPP_EXAMPLES_SERVER_H
