/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_WEBTORRENT_H
#define XPP_BT_WEBTORRENT_H

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/box.h>
#include <xpp/bt/transport.h>
#include <xpp/c_string.h>
#include <xpp/handle.h>
#include <xpp/pair.h>
#include <xpp/rtc.h>
#include <xpp/serde/json.h>
#include <xpp/string.h>
#include <xpp/sync/list.h>
#include <xpp/tree_map.h>
#include <xpp/vec.h>
#include <xpp/ws.h>

#include <x/base/random.h>
#include <x/json/json.h>

namespace xpp {
namespace bt {

struct WebTorrentOptions {
  rtc::IceOptions ice;
  rtc::Limits     limits;
  ws::Options     websocket;
  size_t          max_pending      = 8;
  uint64_t        offer_timeout_ms = 30000;
};

namespace _ {

struct WebId {
  uint8_t bytes[20];

  bool operator==(const WebId &other) const noexcept {
    return !std::memcmp(bytes, other.bytes, sizeof(bytes));
  }
};

struct FreeJson {
  void deallocate(void *node, Layout) const noexcept {
    xJsonFree(static_cast<xJson *>(node));
  }
};

/// WebTorrent represents binary IDs as twenty Latin-1 code points inside a
/// UTF-8 JSON message. In particular, an ID may contain embedded zeroes.
inline void append_web_id(String &text, const uint8_t (&id)[20]) {
  static const char digits[] = "0123456789abcdef";
  text.push('"');
  for (auto byte : id) {
    text.push_str("\\u00");
    text.push(digits[byte >> 4]);
    text.push(digits[byte & 15]);
  }
  text.push('"');
}

inline bool web_id(const xJson *node, WebId &out) {
  if (!node || xJsonType(node) != XJSON_STRING) return false;
  size_t n    = xJsonStringLength(node);
  auto  *data = reinterpret_cast<const uint8_t *>(xJsonString(node));
  size_t pos  = 0;
  for (auto &byte : out.bytes) {
    if (pos == n) return false;
    byte = data[pos++];
    if (byte < 128) continue;
    if ((byte != 0xc2 && byte != 0xc3) || pos == n || (data[pos] & 0xc0) != 0x80) return false;
    byte = static_cast<uint8_t>(((byte & 3) << 6) | (data[pos++] & 63));
  }
  return pos == n;
}

inline bool web_text(const xJson *node, const char *expected) {
  return node && xJsonType(node) == XJSON_STRING &&
         xJsonStringLength(node) == std::strlen(expected) &&
         !std::memcmp(xJsonString(node), expected, std::strlen(expected));
}

inline String description(const rtc::Signal &signal, bool offer) {
  auto escaped = serde::json::to_string(signal.sdp());
  if (!escaped || escaped->empty() || *escaped == "null") return {};
  String result;
  result.push_str(offer ? "{\"type\":\"offer\",\"sdp\":" : "{\"type\":\"answer\",\"sdp\":");
  result.push_str(*escaped);
  result.push('}');
  return result;
}

class WebPipe final : public Pipe {
public:
  WebPipe(rtc::PeerConnection peer, rtc::DataChannel channel, size_t cap)
      : m_peer(std::move(peer)), m_channel(std::move(channel)), m_messages(m_channel.messages()),
        m_limit(std::min(cap, m_peer.stats().max_send_size)) {}
  ~WebPipe() override {
    m_peer.close();
  }
  Promise<io::Result<size_t>> read(uint8_t *dst, size_t size) override {
    if (!m_tail.empty()) return resolve(copy(dst, size));
    return m_messages.next_result().then(
      [this, dst, size](rtc::Result<Option<rtc::Message>> next) -> io::Result<size_t> {
        if (!next) return err(io::Error(io::ErrorKind::ConnectionReset));
        if (!*next) return ok(size_t{0});
        const auto &message = next->unwrap();
        if (message.is_text() || !message.size()) return err(io::Error(io::ErrorKind::InvalidData));
        m_tail = message.data();
        return copy(dst, size);
      });
  }
  xErrno write(const uint8_t *data, size_t size, size_t &bytes) override {
    m_needed = std::min(m_limit, size);
    if (!m_needed) return xErrno_InvalidState;
    auto result = m_channel.try_send(rtc::Message::binary(Bytes::from(data, m_needed)));
    if (!result)
      return result.unwrap_err().kind == rtc::ErrorKind::Again ? xErrno_Again : xErrno_SysError;
    bytes = m_needed;
    return xErrno_Ok;
  }
  Promise<io::Result<void>> writable() override {
    return m_channel.writable(m_needed).then([](rtc::Result<void> ready) -> io::Result<void> {
      if (!ready) return err(io::Error(io::ErrorKind::BrokenPipe));
      return ok;
    });
  }

private:
  io::Result<size_t> copy(uint8_t *dst, size_t size) {
    size_t n = std::min(size, m_tail.size());
    std::memcpy(dst, m_tail.data(), n);
    m_tail = m_tail.slice_from(n);
    return ok(n);
  }

  rtc::PeerConnection               m_peer;
  rtc::DataChannel                  m_channel;
  Stream<rtc::Result<rtc::Message>> m_messages;
  size_t                            m_limit;
  size_t                            m_needed = 0;
  Bytes                             m_tail;
};

struct Negotiation {
  Negotiation(rtc::PeerConnection peer, WebId key, bool initiator, uint64_t timeout)
      : pc(std::move(peer)), id(key), offering(initiator) {
    expiry.start(after(timeout));
  }
  ~Negotiation() {
    if (!delivered) pc.close();
  }
  bool start(Option<String> remote) {
    auto signals = pc.local_signals();
    if (offering) {
      auto opened = pc.create_data_channel("webtorrent");
      if (!opened) return false;
      channel = std::move(*opened);
    } else {
      auto channels = pc.incoming_channels();
      incoming.start(channels.next_result());
      if (!pc.apply_remote_signal(rtc::Signal::offer(std::move(remote).unwrap()))) return false;
    }
    if (!pc.set_local_description()) return false;
    local.start(signals.next_result());
    return true;
  }

  bool answer(String sdp) {
    if (!offering || !generation || applied) return false;
    applied = pc.apply_remote_signal(rtc::Signal::answer(std::move(sdp), generation)).is_ok();
    return applied;
  }

  rtc::PeerConnection                            pc;
  WebId                                          id;
  WebId                                          remote_id = {};
  bool                                           offering;
  bool                                           delivered  = false;
  bool                                           applied    = false;
  uint64_t                                       generation = 0;
  Option<rtc::DataChannel>                       channel;
  Pending<rtc::Result<Option<rtc::Signal>>>      local;
  Pending<rtc::Result<Option<rtc::DataChannel>>> incoming;
  Pending<rtc::Result<void>>                     opened;
  Pending<void>                                  expiry;
};

struct WebMessage {
  String json;
  bool   announce;
};

using WebQueue = Pair<sync::list::UnboundedTx<WebMessage>, sync::list::UnboundedRx<WebMessage>>;

class WebTracker {
public:
  WebTracker(const WebTorrentOptions &options, const xBtJobInfo &info)
      : m_options(options), m_url(info.name), m_torrent(info.torrent) {
    m_connect.start(ws::connect(m_url.c_str(), m_options.websocket));
  }

  bool matches(const xBtJobInfo &info) const {
    return !m_dead && !m_result && m_url.as_c_str() == CStr(info.name) &&
           !std::memcmp(m_info.info_hash, info.announce.info_hash, 20);
  }

  Promise<io::Result<uint32_t>> announce(const xBtJobInfo &info) {
    auto pair       = xpp::async<io::Result<uint32_t>>();
    m_result        = std::move(pair.second);
    m_waiting_offer = none;
    m_sent          = false;
    m_info          = info.announce;
    m_identity      = info.announce.identity;
    if (m_info.event == xBtAnnounceEvent_Stopped || m_info.event == xBtAnnounceEvent_Completed) {
      if (m_info.event == xBtAnnounceEvent_Stopped) m_pending.clear();
      auto message = base();
      message.push('}');
      m_queue.first.push(WebMessage{std::move(message), true});
    } else {
      WebId id = {};
      if (xRandomBytes(id.bytes, sizeof(id.bytes)) || !negotiate(id, {}, none))
        fail();
      else
        m_waiting_offer = id;
    }
    return std::move(pair.first);
  }

  Option<Incoming> poll(const PromiseContext &cx) {
    if (m_dead) return none;
    if (m_result && !m_result.unwrap().is_pending()) {
      fail();
      return none;
    }
    if (m_connect) {
      auto result = m_connect.poll(cx);
      if (!result) return none;
      auto &connected = result.unwrap();
      if (!connected || !connected.unwrap()) {
        fail();
        return none;
      }
      m_socket   = std::move(*connected.unwrap());
      m_messages = m_socket.unwrap().messages();
    }
    if (!m_read) m_read.start(m_messages.unwrap().next_result());
    XPP_IF_SOME(next, m_read.poll(cx)) {
      if (!*next || !next->unwrap() || !*next->unwrap()) {
        fail();
        return none;
      }
      const auto &message = next->unwrap()->unwrap();
      if (message.is_text()) handle(message.data());
      cx.reschedule();
    }
    if (m_dead) return none;
    Option<Incoming> incoming;
    m_pending.retain([&](const Box<Negotiation> &pending) {
      if (incoming) return true;
      auto &peer = *pending;
      if (peer.expiry.poll(cx) || !advance(peer, cx)) return false;
      if (!peer.delivered) return true;
      Incoming connection;
      connection.torrent = m_torrent;
      connection.pipe.reset(
        new WebPipe(peer.pc, peer.channel.unwrap(), m_options.limits.max_buffered_bytes));
      connection.peer.transport = xBtTransport_WebRtc;
      connection.peer.identity  = m_identity;
      incoming                  = std::move(connection);
      return false;
    });
    if (incoming) {
      cx.reschedule();
      return incoming;
    }
    if (!m_send) {
      XPP_IF_SOME(message, m_queue.second.try_pop()) {
        if (message->announce) m_sent = true;
        m_send.start(m_socket.unwrap().send(ws::Message::text(std::move(message->json))));
      }
    }
    if (m_send) {
      XPP_IF_SOME(sent, m_send.poll(cx)) {
        if (!*sent || !sent->unwrap()) {
          fail();
          return none;
        }
        cx.reschedule();
      }
    }
    return none;
  }
  bool dead() const {
    return m_dead;
  }

private:
  bool negotiate(WebId id, WebId remote, Option<String> sdp) {
    if (m_pending.size() >= m_options.max_pending) return false;
    auto built = rtc::PeerConnection::builder()
                   .ice(m_options.ice)
                   .limits(m_options.limits)
                   .signaling(rtc::SignalingMode::Complete)
                   .build();
    if (!built) return false;
    auto peer = Box<Negotiation>::from_raw(
      new Negotiation(std::move(*built), id, !sdp, m_options.offer_timeout_ms));
    peer->remote_id = remote;
    if (!peer->start(std::move(sdp))) return false;
    m_pending.push(std::move(peer));
    return true;
  }

  String identity() const {
    String result;
    result.push_str("{\"action\":\"announce\",\"info_hash\":");
    append_web_id(result, m_info.info_hash);
    result.push_str(",\"peer_id\":");
    append_web_id(result, m_info.peer_id);
    return result;
  }
  String base() const {
    static const char *events[] = {"", "completed", "started", "stopped"};
    auto               result   = identity();
    char               counters[128];
    std::snprintf(
      counters, sizeof(counters),
      ",\"uploaded\":%" PRIu64 ",\"downloaded\":%" PRIu64 ",\"left\":%" PRIu64 ",\"port\":%u",
      m_info.uploaded, m_info.downloaded, m_info.left, static_cast<unsigned>(m_info.port));
    result.push_str(counters);
    if (m_info.event) {
      result.push_str(",\"event\":\"");
      result.push_str(events[m_info.event]);
      result.push('"');
    }
    return result;
  }

  bool advance(Negotiation &peer, const PromiseContext &cx) {
    if (peer.local) {
      auto value = peer.local.poll(cx);
      if (!value) return true;
      auto &local = value.unwrap();
      if (!local || !local.unwrap() || !*local.unwrap()) return false;
      const auto &signal = local.unwrap()->unwrap();
      peer.generation    = signal.negotiation();
      auto desc          = description(signal, peer.offering);
      if (desc.empty()) return false;
      auto message = peer.offering ? base() : identity();
      if (peer.offering) {
        message.push_str(",\"numwant\":1,\"offers\":[{\"offer_id\":");
        append_web_id(message, peer.id.bytes);
        message.push_str(",\"offer\":");
      } else {
        message.push_str(",\"offer_id\":");
        append_web_id(message, peer.id.bytes);
        message.push_str(",\"to_peer_id\":");
        append_web_id(message, peer.remote_id.bytes);
        message.push_str(",\"answer\":");
      }
      message.push_str(desc);
      message.push_str(peer.offering ? "}]}" : "}");
      m_queue.first.push(WebMessage{std::move(message), peer.offering});
    }
    if (peer.incoming) {
      auto value = peer.incoming.poll(cx);
      if (!value) return true;
      auto &channel = value.unwrap();
      if (!channel || !channel.unwrap() || !*channel.unwrap()) return false;
      peer.channel = std::move(*channel.unwrap()).unwrap();
    }
    if (!peer.channel || (peer.offering && !peer.applied)) return true;
    auto &channel = peer.channel.unwrap();
    if (!channel.options().ordered ||
        channel.options().reliability.kind() != rtc::Reliability::Kind::Reliable)
      return false;
    if (!peer.opened) peer.opened.start(channel.opened());
    XPP_IF_SOME(opened, peer.opened.poll(cx)) {
      if (!*opened || !opened->unwrap()) return false;
      peer.delivered = true;
    }
    return true;
  }

  void complete(uint32_t interval) {
    m_sent          = false;
    m_waiting_offer = none;
    XPP_IF_SOME(resolver, m_result.take()) {
      resolver->resolve(io::Result<uint32_t>(ok, interval));
    }
  }
  void fail() {
    m_dead = true;
    XPP_IF_SOME(resolver, m_result.take()) {
      resolver->resolve(io::Result<uint32_t>(err, io::Error(io::ErrorKind::ConnectionReset)));
    }
  }

  void handle(const Bytes &msg) {
    auto                 *root = xJsonParse(reinterpret_cast<const char *>(msg.data()), msg.size());
    OwnedHandle<FreeJson> parsed(root);
    if (!root || xJsonType(root) != XJSON_OBJECT ||
        !web_text(xJsonObjectGet(root, "action"), "announce"))
      return;
    WebId hash;
    if (!web_id(xJsonObjectGet(root, "info_hash"), hash) ||
        std::memcmp(hash.bytes, m_info.info_hash, sizeof(hash.bytes)))
      return;
    if (xJsonObjectGet(root, "failure reason")) return fail();
    auto *interval = xJsonObjectGet(root, "interval");
    if (m_sent && interval && xJsonType(interval) == XJSON_INT && xJsonInt(interval) > 0 &&
        xJsonInt(interval) <= UINT32_MAX) {
      complete(static_cast<uint32_t>(xJsonInt(interval)));
      if (m_info.event == xBtAnnounceEvent_Stopped) {
        m_dead = true;
        return;
      }
    }
    if (m_info.event == xBtAnnounceEvent_Stopped) return;
    WebId id, remote;
    if (!web_id(xJsonObjectGet(root, "offer_id"), id) ||
        !web_id(xJsonObjectGet(root, "peer_id"), remote) ||
        !std::memcmp(remote.bytes, m_info.peer_id, sizeof(remote.bytes)))
      return;
    auto *signal = xJsonObjectGet(root, "answer");
    bool  answer = signal != nullptr;
    if (!signal) signal = xJsonObjectGet(root, "offer");
    if (!signal || xJsonType(signal) != XJSON_OBJECT ||
        !web_text(xJsonObjectGet(signal, "type"), answer ? "answer" : "offer"))
      return;
    auto *text = xJsonObjectGet(signal, "sdp");
    if (!text || xJsonType(text) != XJSON_STRING || xJsonStringLength(text) > 65536) return;
    auto sdp = String::from_utf8(xJsonString(text), xJsonStringLength(text));
    if (!sdp) return;
    for (auto &peer : m_pending) {
      if (!(peer->id == id)) continue;
      // A late answer can still open its channel, but it cannot complete
      // another offer or a later completed/stopped announcement.
      if (answer && peer->answer(std::move(*sdp)) && m_waiting_offer &&
          m_waiting_offer.unwrap() == id)
        complete(60);
      return;
    }
    if (!answer) negotiate(id, remote, std::move(*sdp));
  }

  const WebTorrentOptions &m_options;
  CString                  m_url;
  TorrentId                m_torrent;
  xBtAnnounce              m_info     = {};
  xBtHashKind              m_identity = 0;
  bool                     m_dead     = false;
  bool                     m_sent     = false;
  Option<WebId>            m_waiting_offer;
  Vec<Box<Negotiation>>    m_pending;
  WebQueue                 m_queue = sync::list::unbounded_channel<WebMessage>();
  Option<PromiseResolver<io::Result<uint32_t>>> m_result;
  Option<ws::WebSocket>                         m_socket;
  Option<Stream<ws::Result<ws::Message>>>       m_messages;
  Pending<ws::Result<ws::WebSocket>>            m_connect;
  Pending<ws::Result<void>>                     m_send;
  Pending<ws::Result<Option<ws::Message>>>      m_read;
};

class WebAdapter final : public Adapter {
public:
  explicit WebAdapter(WebTorrentOptions options) : m_options(std::move(options)) {}
  Promise<io::Result<uint32_t>> announce(const xBtJobInfo &info) override {
    auto &tracker = m_trackers.entry(info.torrent).or_insert(Own<WebTracker>());
    if (!tracker || !tracker->matches(info)) tracker.reset(new WebTracker(m_options, info));
    return tracker->announce(info);
  }
  Option<Incoming> poll(const PromiseContext &cx) override {
    for (auto it = m_trackers.begin(); it != m_trackers.end();) {
      auto entry    = *it++;
      auto incoming = entry.second->poll(cx);
      if (incoming) return incoming;
      if (entry.second->dead()) m_trackers.remove(entry.first);
    }
    return none;
  }
  void remove(TorrentId torrent) override {
    m_trackers.remove(torrent);
  }

private:
  WebTorrentOptions                   m_options;
  TreeMap<TorrentId, Own<WebTracker>> m_trackers;
};

} // namespace _

inline Own<_::Adapter> webtorrent(WebTorrentOptions options = {}) {
  return Own<_::Adapter>(new _::WebAdapter(std::move(options)));
}

} // namespace bt
} // namespace xpp
#endif // XPP_BT_WEBTORRENT_H
