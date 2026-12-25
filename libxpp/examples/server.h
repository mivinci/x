/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_EXAMPLES_SERVER_H
#define XPP_EXAMPLES_SERVER_H

#include "shutdown.h"

#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/cli.h>
#include <xpp/io/error.h>
#include <xpp/net/tcp.h>
#include <xpp/path.h>

namespace example {

inline int fail(const char *message) {
  std::fprintf(stderr, "%s\n", message);
  return 1;
}

struct ListenArgs : xpp::cli::Parser<ListenArgs> {
  uint16_t port = 0;

  static void cli(Command &cmd) {
    cmd.arg("PORT", &ListenArgs::port)
      .positional()
      .optional()
      .max_digits(5)
      .help("Loopback port (default: let the OS choose)");
  }
};

struct TlsServerArgs : xpp::cli::Parser<TlsServerArgs> {
  xpp::PathBuf cert;
  xpp::PathBuf key;
  uint16_t     port = 0;

  static void cli(Command &cmd) {
    cmd.arg("CERT", &TlsServerArgs::cert).positional().help("PEM certificate chain");
    cmd.arg("KEY", &TlsServerArgs::key).positional().help("PEM private key");
    cmd.arg("PORT", &TlsServerArgs::port)
      .positional()
      .optional()
      .max_digits(5)
      .help("Loopback port (default: let the OS choose)");
  }
};

inline xpp::Promise<xpp::io::Result<xpp::net::TcpListener>> listen(uint16_t port) {
  auto addr = xpp::net::SocketAddrV4::from(xpp::net::Ipv4Addr::localhost(), port);
  return xpp::net::TcpListener::bind(xpp::net::SocketAddr::from(addr))
    .and_then([](xpp::net::TcpListener listener) -> xpp::io::Result<xpp::net::TcpListener> {
      auto local = listener.local_addr();
      if (!local) return xpp::err(xpp::io::Error(xpp::io::ErrorKind::AddrNotAvailable));
      std::printf("Listening on 127.0.0.1:%u\n", static_cast<unsigned>(local.unwrap().port()));
      std::fflush(stdout);
      return xpp::ok(std::move(listener));
    });
}

} // namespace example

#endif // XPP_EXAMPLES_SERVER_H
