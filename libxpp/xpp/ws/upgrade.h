/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_WS_UPGRADE_H
#define XPP_WS_UPGRADE_H

#include <cstdint>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/http/response.h>
#include <xpp/io/utils.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/promise/allocator.h>
#include <xpp/promise/context.h>
#include <xpp/void.h>
#include <xpp/ws/socket.h>

#include <x/base/error.h>
#include <x/http/client.h>
#include <x/http/ws.h>

namespace xpp {
namespace ws {
namespace _ {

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
      XPP_TRY {
        auto result = handler->poll(cx);
        if (cx.failed()) return none;
        if (!result && state->handle) {
          state->session.wait(this, cx);
          return none;
        }
        if (result && !result.unwrap()) code = 1011;
      }
      XPP_CATCH(...) {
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

#endif // XPP_WS_UPGRADE_H
