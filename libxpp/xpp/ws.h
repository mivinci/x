/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_WS_H
#define XPP_WS_H

#include <cstring>
#include <type_traits>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/http/response.h>
#include <xpp/net/tls.h>
#include <xpp/ws/socket.h>

namespace xpp {
namespace ws {
namespace _ {

inline bool valid(const Options &options) {
  return options.max_message_bytes && options.max_write_bytes && options.connect_timeout_ms >= 0 &&
         options.close_timeout_ms <= INT64_MAX;
}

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

// Keep the handler alive until its returned operation completes. A disconnect
// also wakes the session when the handler is suspended on an unrelated task.
struct Session final : xpp::_::PromiseNode<void> {
  Session(Arc<Connection> state, Promise<Result<void>> handler)
      : state(std::move(state)), handler(xpp::_::_extract_node(std::move(handler))) {}

  ~Session() {
    state->session.release(this);
  }

  Option<Void> poll(const PromiseContext &cx) override {
    if (!state->ready(cx)) return none;
    if (!state->handle && !state->session.owner) return Void{};
    state->session.release(this);
    if (handler) {
      uint16_t code = 1000;
      try {
        auto result = handler->poll(cx);
        if (!result && state->handle) {
          state->session.wait(this, cx);
          return none;
        }
        if (result && !result.unwrap()) code = 1011;
      } catch (...) {
        code = 1011;
      }
      handler.reset();
      if (xWsIsOpen(state->handle)) xWsClose(state->handle, code);
    }
    if (!state->handle) return Void{};
    state->session.wait(this, cx);
    return none;
  }

  Arc<Connection>                      state;
  xpp::_::OwnPromiseNode<Result<void>> handler;
};

inline Promise<Result<void>> handler_result(Promise<void> handler) {
  return handler.then([] { return Result<void>(ok); });
}

inline Promise<Result<void>> handler_result(Promise<Result<void>> handler) {
  return handler;
}

template <class F> struct Upgrade final : http::_::Upgrade {
  template <class G>
  Upgrade(G &&handler, Options options) : handler(std::forward<G>(handler)), options(options) {}

  Promise<void> start(xHttpCtx *ctx) override {
    auto state     = Arc<Connection>::make(options);
    auto callbacks = Connection::callbacks();
    // Construct the whole task before switching protocols. The C upgrade can
    // release ctx synchronously, including when sending an error response.
    auto task    = handler_result(xpp::resolve(WebSocket(state)).then(std::move(handler)));
    auto session = io::_::operation<void, Session>(state, std::move(task));
    if (xWsUpgrade(ctx, &callbacks, state.get()) != xErrno_Ok) return xpp::resolve();
    return session;
  }

  F       handler;
  Options options;
};

} // namespace _

/// Start DNS, TCP, TLS and HTTP Upgrade on the current loop. The URL and
/// TLS configuration are borrowed only until this function returns.
inline Promise<Result<WebSocket>> connect(const char *url, const Options &options = {},
                                          Option<const net::TlsConfig &> tls = none) {
  return _::start(url, options, tls ? tls.unwrap().raw() : nullptr);
}

inline Promise<Result<WebSocket>> connect(const String &url, const Options &options = {},
                                          Option<const net::TlsConfig &> tls = none) {
  if (url.len() && std::memchr(url.as_bytes().data(), 0, url.len()))
    return xpp::resolve(Result<WebSocket>(err, Error(Error::Kind::InvalidArgument)));
  return connect(xpp::_::copy_c_string(url).data(), options, tls);
}

/// Return this response from a normal HTTP route. The handler receives an
/// owned socket and returns void, Result<void>, or a promise of either.
template <class F> http::Response upgrade(F &&handler, const Options &options = {}) {
  if (!_::valid(options)) return http::Response::internal_server_error("invalid WebSocket options");
  using Operation = _::Upgrade<typename std::decay<F>::type>;
  return http::_::Upgrade::response(http::_::Upgrade::Owner(
    xpp::_::promise::allocate<Operation>(nullptr, std::forward<F>(handler), options)));
}

} // namespace ws
} // namespace xpp

#endif // XPP_WS_H
