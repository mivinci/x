/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_EXAMPLES_DROP_SIGNAL_H
#define XPP_EXAMPLES_DROP_SIGNAL_H

#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/rtc.h>
#include <xpp/serde/json.h>
#include <xpp/serde/macros.h>
#include <xpp/string.h>
#include <xpp/ws.h>

namespace example {

struct DropOptions {
  const char *stun_server   = nullptr;
  const char *turn_server   = nullptr;
  const char *turn_username = nullptr;
  const char *turn_password = nullptr;
  bool        relay_only    = false;
};

struct DropOffer {
  xpp::String sdp;
  xpp::String stun, turn, username, credential;
  bool        relay       = false;
  uint64_t    negotiation = 0;
};

inline DropOffer browser_options(const DropOptions &options, bool share_turn) {
  DropOffer offer;
  if (options.stun_server) offer.stun = xpp::String::from_utf8(options.stun_server).unwrap();
  if (share_turn) {
    offer.turn       = xpp::String::from_utf8(options.turn_server).unwrap();
    offer.username   = xpp::String::from_utf8(options.turn_username).unwrap();
    offer.credential = xpp::String::from_utf8(options.turn_password).unwrap();
    offer.relay      = options.relay_only;
  }
  return offer;
}

// Answers and trickled candidates carry both the negotiation ID and the
// browser's ICE generation. An empty candidate marks just that generation.
struct DropSignal {
  xpp::String type;
  xpp::String data;
  xpp::String mid;
  uint64_t    index = 0;
  xpp::String ufrag;
  uint64_t    negotiation = 0;
};

} // namespace example

XPP_SERDE(example::DropOffer, (sdp), (stun), (turn), (username), (credential), (relay),
          (negotiation))
XPP_SERDE(example::DropSignal, (type), (data), (mid), (index), (ufrag), (negotiation))

namespace example {

inline xpp::rtc::IceOptions ice_options(const DropOptions &options) {
  xpp::rtc::IceOptions ice;
  ice.include_loopback = true;
  if (options.relay_only) ice.policy = xpp::rtc::IcePolicy::RelayOnly;
  if (options.stun_server) {
    xpp::rtc::IceServer server;
    xpp::String         url;
    url.push_str("stun:");
    url.push_str(options.stun_server);
    server.urls.push(std::move(url));
    ice.servers.push(std::move(server));
  }
  if (options.turn_server) {
    xpp::rtc::IceServer server;
    xpp::String         url;
    url.push_str("turn:");
    url.push_str(options.turn_server);
    server.urls.push(std::move(url));
    server.username = xpp::String::from_utf8(options.turn_username).unwrap();
    server.password = xpp::String::from_utf8(options.turn_password).unwrap();
    ice.servers.push(std::move(server));
  }
  return ice;
}

inline xpp::rtc::Result<void> apply_signal(const xpp::rtc::PeerConnection &peer,
                                           const xpp::String              &text) {
  if (text == "keepalive") return xpp::ok;
  auto invalid = xpp::rtc::error(xpp::rtc::ErrorKind::InvalidArgument);
  auto json    = xpp::serde::json::Deserializer::from_string(text);
  if (!json) return xpp::err(invalid);
  auto frame = xpp::serde::deserialize<DropSignal>(json.unwrap());
  if (!frame || !frame->negotiation || frame->index != 0) return xpp::err(invalid);
  using Signal = xpp::rtc::Signal;
  if (frame->type == "answer")
    return peer.apply_remote_signal(Signal::answer(std::move(frame->data), frame->negotiation));
  if (!(frame->type == "candidate")) return xpp::err(invalid);
  auto result = peer.apply_remote_signal(Signal::candidate(
    std::move(frame->data), std::move(frame->mid), 0, std::move(frame->ufrag), frame->negotiation));
  // Browser mDNS host candidates can still produce peer-reflexive checks.
  if (!result && result.unwrap_err().kind == xpp::rtc::ErrorKind::Unsupported) return xpp::ok;
  return result;
}

inline xpp::Promise<void> receive_signals(xpp::ws::WebSocket       socket,
                                          xpp::rtc::PeerConnection peer) {
  return socket.messages()
    .for_each([peer](xpp::ws::Result<xpp::ws::Message> item) {
      if (item && item->is_text()) {
        XPP_IF_OK(text, item->data().to_string()) {
          return xpp::resolve(apply_signal(peer, *text));
        }
      }
      return xpp::resolve(
        xpp::rtc::Result<void>(xpp::err, xpp::rtc::error(xpp::rtc::ErrorKind::InvalidArgument)));
    })
    .discard();
}

inline xpp::Promise<void> send_signals(xpp::ws::WebSocket socket, xpp::rtc::PeerConnection peer,
                                       DropOffer offer) {
  using Signal = xpp::rtc::Signal;
  return peer.local_signals()
    .for_each([socket, offer](xpp::rtc::Result<Signal> signal) mutable {
      using WsError = xpp::ws::Error;
      if (!signal)
        return xpp::resolve(xpp::ws::Result<void>(xpp::err, WsError(WsError::Kind::Transport)));
      bool       description = signal->kind() == Signal::Kind::Offer;
      DropSignal frame;
      if (description) {
        offer.sdp         = signal->sdp();
        offer.negotiation = signal->negotiation();
      } else {
        frame.type.push_str("candidate");
        frame.data        = signal->candidate();
        frame.mid         = signal->sdp_mid();
        frame.index       = signal->sdp_mline_index();
        frame.ufrag       = signal->username_fragment();
        frame.negotiation = signal->negotiation();
      }
      auto json =
        description ? xpp::serde::json::to_string(offer) : xpp::serde::json::to_string(frame);
      if (!json)
        return xpp::resolve(xpp::ws::Result<void>(xpp::err, WsError(WsError::Kind::Protocol)));
      return socket.send(xpp::ws::Message::text(std::move(json).unwrap()));
    })
    .discard();
}

template <class Handler>
xpp::Promise<void> signal(xpp::ws::WebSocket socket, const DropOptions &options, bool share_turn,
                          Handler handler) {
  auto created = xpp::rtc::PeerConnection::builder().ice(ice_options(options)).build();
  if (!created) return xpp::resolve();
  auto peer = std::move(created).unwrap();
  auto data = peer.create_data_channel("xpp-drop");
  if (!data || !peer.set_local_description()) return xpp::resolve();
  auto channel = std::move(data).unwrap();

  auto offer    = browser_options(options, share_turn);
  auto transfer = xpp::timeout(30000, channel.opened())
                    .then([handler, channel](xpp::Option<xpp::rtc::Result<void>> opened) mutable {
                      if (!opened || !opened.unwrap()) {
                        std::fprintf(stderr, "Data channel negotiation failed\n");
                        return xpp::resolve();
                      }
                      return handler(channel);
                    });
  // The local signal stream spans ICE restarts. Either WebSocket failure
  // cancels the transfer, and a completed transfer cancels both stream pulls.
  auto signaling =
    xpp::race(send_signals(socket, peer, std::move(offer)), receive_signals(socket, peer));
  return xpp::race(std::move(transfer), std::move(signaling)).then([peer] { peer.close(); });
}

} // namespace example

#endif // XPP_EXAMPLES_DROP_SIGNAL_H
