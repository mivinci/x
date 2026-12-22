/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_EXAMPLES_DROP_SIGNAL_H
#define XPP_EXAMPLES_DROP_SIGNAL_H

#include <cstdio>
#include <tuple>
#include <utility>

#include <xpp/arc.h>
#include <xpp/p2p.h>
#include <xpp/promise_combinators.h>
#include <xpp/serde/json.h>
#include <xpp/serde/macros.h>
#include <xpp/ws.h>

namespace example {

struct DropOffer {
  xpp::String sdp;
  xpp::String stun, turn, username, credential;
  bool        relay = false;
};

} // namespace example

XPP_SERDE(example::DropOffer, (sdp), (stun), (turn), (username), (credential), (relay))

namespace example {

// Send one offer, followed only by new candidates. The browser sends its
// answer before its first candidate. WebSocket closure ends this session.
inline xpp::Promise<void> receive_signals(xpp::ws::WebSocket       socket,
                                          xpp::p2p::PeerConnection peer) {
  return socket.messages()
    .for_each([peer](xpp::ws::Result<xpp::ws::Message> item) {
      if (!item || !item.unwrap().is_text())
        return xpp::resolve(xpp::p2p::Result<void>(xpp::err, xpp::p2p::Error::Closed));
      auto text = item.unwrap().data().to_string();
      if (!text)
        return xpp::resolve(xpp::p2p::Result<void>(xpp::err, xpp::p2p::Error::InvalidText));
      if (text.unwrap() == "keepalive") return xpp::resolve(xpp::p2p::Result<void>(xpp::ok));
      return xpp::resolve(text.unwrap().starts_with("candidate:")
                            ? peer.add_ice_candidate(text.unwrap())
                            : peer.set_remote_description(text.unwrap()));
    })
    .then([](xpp::p2p::Result<void>) {});
}

inline xpp::Promise<xpp::ws::Result<void>>
send_offer(xpp::ws::WebSocket socket, xpp::p2p::PeerConnection peer, DropOffer offer) {
  auto json = xpp::serde::json::to_string(offer);
  if (!json)
    return xpp::resolve(
      xpp::ws::Result<void>(xpp::err, xpp::ws::Error(xpp::ws::Error::Kind::Protocol)));
  auto sdp = xpp::Arc<xpp::String>::make(std::move(offer.sdp));
  return socket.send(xpp::ws::Message::text(std::move(json).unwrap()))
    .and_then([socket, peer, sdp]() {
      return peer.local_candidates().for_each([socket, sdp](xpp::p2p::Result<xpp::String> line) {
        if (!line)
          return xpp::resolve(
            xpp::ws::Result<void>(xpp::err, xpp::ws::Error(xpp::ws::Error::Kind::Transport)));
        xpp::String attribute;
        attribute.push_str("\r\na=");
        attribute.push_str(line.unwrap());
        attribute.push_str("\r\n");
        if (sdp->contains(attribute)) return xpp::resolve(xpp::ws::Result<void>(xpp::ok));
        return socket.send(xpp::ws::Message::text(std::move(line).unwrap()));
      });
    });
}

template <class Handler>
xpp::Promise<void> signal(xpp::ws::WebSocket socket, const xpp::p2p::Options &options,
                          bool share_turn, Handler handler) {
  auto created = xpp::p2p::PeerConnection::create(options);
  if (!created) return xpp::resolve();
  auto peer = std::move(created).unwrap();
  auto sdp  = peer.create_offer();
  if (!sdp) return xpp::resolve();

  DropOffer offer;
  offer.sdp = std::move(sdp).unwrap();
  if (options.stun_server) offer.stun = xpp::String::from_utf8(options.stun_server).unwrap();
  if (share_turn) {
    offer.turn       = xpp::String::from_utf8(options.turn_server).unwrap();
    offer.username   = xpp::String::from_utf8(options.turn_username).unwrap();
    offer.credential = xpp::String::from_utf8(options.turn_password).unwrap();
    offer.relay      = options.relay_only;
  }
  auto sending = send_offer(socket, peer, std::move(offer));
  auto opening = xpp::all(std::move(sending), peer.open_channel("xpp-drop"));
  using Open   = std::tuple<xpp::ws::Result<void>, xpp::p2p::Result<xpp::p2p::DataChannel>>;
  auto transfer =
    xpp::timeout(30000, std::move(opening)).then([handler](xpp::Option<Open> result) mutable {
      if (!result || !std::get<0>(result.unwrap()) || !std::get<1>(result.unwrap())) {
        std::fprintf(stderr, "Data channel negotiation failed\n");
        return xpp::resolve();
      }
      return handler(std::move(std::get<1>(result.unwrap())).unwrap());
    });
  return xpp::race(receive_signals(socket, peer), std::move(transfer));
}

} // namespace example

#endif // XPP_EXAMPLES_DROP_SIGNAL_H
