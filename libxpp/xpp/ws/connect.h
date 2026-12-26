/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_WS_CONNECT_H
#define XPP_WS_CONNECT_H

#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/io/utils.h>
#include <xpp/net/tls.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/ws/socket.h>

#include <x/base/error.h>
#include <x/base/event.h>
#include <x/http/ws.h>
#include <x/net/tls.h>

namespace xpp {
namespace ws {
namespace _ {

struct Connect final : xpp::_::PromiseNode<Result<WebSocket>> {
  explicit Connect(Arc<Connection> state) : state(std::move(state)) {}

  Option<Result<WebSocket>> poll(const PromiseContext &cx) override {
    if (!state->ready(cx)) return none;
    if (state->pending) {
      state->connecting.wait(this, cx);
      return none;
    }
    state->connecting.release(this);
    // The peer may already have sent a message and closed in the same read.
    if (!state->opened) return Result<WebSocket>(err, state->error());
    return Result<WebSocket>(ok, WebSocket(std::move(state)));
  }

  Arc<Connection> state;
};

inline Promise<Result<WebSocket>> start(const char *url, const Options &options,
                                        const xTlsConf *tls) {
  if (!url || !valid(options) || !xEventLoopCurrent())
    return xpp::resolve(Result<WebSocket>(err, Error(Error::Kind::InvalidArgument)));
  auto           state = Arc<Connection>::make(options);
  xWsConnectConf conf  = {};
  conf.url             = url;
  conf.tls             = tls;
  conf.timeout_ms      = options.connect_timeout_ms;
  auto callbacks       = Connection::callbacks();
  auto rc              = xWsConnectStart(&conf, &callbacks, state.get(), &state->pending);
  if (rc != xErrno_Ok) {
    auto kind = rc == xErrno_InvalidArg ? Error::Kind::InvalidArgument : Error::Kind::Connect;
    return xpp::resolve(Result<WebSocket>(err, Error(kind)));
  }
  return io::_::operation<Result<WebSocket>, Connect>(std::move(state));
}

} // namespace _

/// Start DNS, TCP, TLS and HTTP Upgrade on the current loop. The URL and
/// TLS configuration are borrowed only until this function returns.
inline Promise<Result<WebSocket>> connect(const char *url, const Options &options = {},
                                          Option<const net::TlsConfig &> tls = none) {
  return _::start(url, options, tls ? tls.unwrap().raw() : nullptr);
}

inline Promise<Result<WebSocket>> connect(const String &url, const Options &options = {},
                                          Option<const net::TlsConfig &> tls = none) {
  auto text = CString::from_string(url);
  if (!text) return xpp::resolve(Result<WebSocket>(err, Error(Error::Kind::InvalidArgument)));
  return connect(text->c_str(), options, tls);
}

} // namespace ws
} // namespace xpp

#endif // XPP_WS_CONNECT_H
