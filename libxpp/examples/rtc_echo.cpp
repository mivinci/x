/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// Exchange complete SDP over standard input/output, using an empty line as delimiter.
// The offerer opens "echo". With --restart, repeat the exchange after the first echo.

#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/rtc.h>
#include <xpp/runtime.h>
#include <xpp/string.h>

namespace {

using Done = xpp::rtc::Result<void>;

xpp::Option<xpp::String> read_sdp() {
  xpp::String sdp;
  char        line[4096];
  while (std::fgets(line, sizeof(line), stdin)) {
    if (!std::strcmp(line, "\n") || !std::strcmp(line, "\r\n")) break;
    if (sdp.len() + std::strlen(line) > 65536) return xpp::none;
    auto text = xpp::Str::from_utf8(line);
    if (!text) return xpp::none;
    sdp.push_str(text.unwrap());
  }
  if (sdp.empty()) return xpp::none;
  return sdp;
}

xpp::Promise<Done> wait_for(xpp::Promise<Done> operation) {
  return xpp::timeout(15000, std::move(operation)).then([](xpp::Option<Done> result) -> Done {
    if (!result) return xpp::err(xpp::rtc::error(xpp::rtc::ErrorKind::Timeout));
    return std::move(result).unwrap();
  });
}

struct EchoSession {
  xpp::rtc::PeerConnection peer;
  bool                     answer;
  bool                     restart_pending;

  xpp::Promise<Done> receive_sdp() {
    // Reading the next description must leave the runtime free to service ICE.
    return xpp::work(read_sdp).then([this](xpp::Option<xpp::String> sdp) -> Done {
      if (!sdp) return xpp::err(xpp::rtc::error(xpp::rtc::ErrorKind::InvalidArgument));
      auto signal  = answer ? xpp::rtc::Signal::offer(std::move(sdp).unwrap())
                            : xpp::rtc::Signal::answer(std::move(sdp).unwrap());
      auto applied = peer.apply_remote_signal(signal);
      if (!applied) std::fprintf(stderr, "Remote SDP error %d\n", applied.unwrap_err().cause);
      return applied;
    });
  }

  xpp::Promise<Done> send_sdp() {
    auto started = peer.set_local_description();
    if (!started) return xpp::resolve(std::move(started));
    return peer.local_signals().next_result().and_then(
      [](xpp::Option<xpp::rtc::Signal> item) -> Done {
        if (!item) return xpp::err(xpp::rtc::error(xpp::rtc::ErrorKind::Closed));
        const auto &sdp = item.unwrap().sdp();
        if (std::fwrite(sdp.as_bytes().data(), 1, sdp.len(), stdout) != sdp.len() ||
            std::fputs("\r\n", stdout) == EOF || std::fflush(stdout) != 0)
          return xpp::err(xpp::rtc::error(xpp::rtc::ErrorKind::System));
        return xpp::ok;
      });
  }

  xpp::Promise<Done> exchange() {
    if (answer) return receive_sdp().and_then([this] { return send_sdp(); });
    return send_sdp().and_then([this] { return receive_sdp(); });
  }

  xpp::Promise<Done> restart(xpp::rtc::DataChannel channel) {
    const auto before = peer.stats();
    if (!answer) {
      auto requested = peer.restart_ice();
      if (!requested) return xpp::resolve(std::move(requested));
    }
    // connected() can still succeed on the old path during negotiation.
    const auto generation  = before.state.generation;
    const auto association = before.association;
    return exchange().and_then([this, generation, association, channel] {
      auto changed = peer.states().filter([generation](const xpp::rtc::PeerState &state) {
        return state.selected_path && state.selected_path.unwrap().generation > generation;
      });
      return xpp::timeout(15000, changed.next())
        .then([this, association,
               channel](xpp::Option<xpp::Option<xpp::rtc::PeerState>> selected) -> Done {
          if (!selected) return xpp::err(xpp::rtc::error(xpp::rtc::ErrorKind::Timeout));
          if (!selected.unwrap() || peer.stats().association != association ||
              channel.state() != xpp::rtc::ChannelState::Open)
            return xpp::err(xpp::rtc::error(xpp::rtc::ErrorKind::InvalidState));
          return xpp::ok;
        });
    });
  }

  xpp::Promise<Done> echo(xpp::rtc::DataChannel channel) {
    return wait_for(channel.opened()).and_then([this, channel] {
      return channel.messages().for_each([this, channel](xpp::rtc::Result<xpp::rtc::Message> item) {
        if (!item) return xpp::resolve(Done(xpp::err, item.unwrap_err()));
        auto sent = channel.send(std::move(item).unwrap());
        if (!restart_pending) return sent;
        restart_pending = false;
        return sent.and_then([this, channel] { return restart(channel); });
      });
    });
  }

  xpp::Promise<Done> operator()() {
    xpp::Option<xpp::rtc::DataChannel> first;
    if (!answer) {
      auto channel = peer.create_data_channel("echo");
      if (!channel) return xpp::resolve(Done(xpp::err, channel.unwrap_err()));
      first = std::move(channel).unwrap();
    }
    return exchange()
      .and_then([this] { return wait_for(peer.connected()); })
      .and_then([this, first] {
        XPP_IF_SOME(channel, first) {
          return echo(*channel);
        }
        return xpp::resolve(Done(xpp::ok));
      })
      .and_then([this] {
        return peer.incoming_channels().for_each(
          [this](xpp::rtc::Result<xpp::rtc::DataChannel> item) {
            if (item) return echo(std::move(item).unwrap());
            // Browsers may abort SCTP after all channels have reset.
            if (item.unwrap_err().kind == xpp::rtc::ErrorKind::Closed)
              return xpp::resolve(Done(xpp::ok));
            return xpp::resolve(Done(xpp::err, item.unwrap_err()));
          });
      });
  }
};

xpp::Promise<int> run(bool answer, bool restart) {
  xpp::rtc::IceOptions options;
  options.include_loopback = true;
  auto result              = xpp::rtc::PeerConnection::builder()
                  .ice(std::move(options))
                  .signaling(xpp::rtc::SignalingMode::Complete)
                  .build();
  if (!result) return xpp::resolve(1);
  auto peer = std::move(result).unwrap();
  return xpp::lazy(EchoSession{peer, answer, restart}).then([peer](Done done) {
    if (!done) {
      const auto  stats = peer.stats();
      const auto &error = done.unwrap_err();
      std::fprintf(stderr,
                   "RTC error %d. ICE %d, connection %d, stage %d, cause %d, SCTP packets %llu\n",
                   static_cast<int>(error.kind), static_cast<int>(stats.state.ice),
                   static_cast<int>(stats.state.connection), static_cast<int>(error.stage),
                   error.cause, static_cast<unsigned long long>(stats.sctp_packets_sent));
    }
    peer.close();
    return done ? 0 : 1;
  });
}

} // namespace

int main(int argc, char **argv) {
  bool answer = false, restart = false;
  for (int i = 1; i < argc; ++i) {
    if (!answer && !std::strcmp(argv[i], "--answer"))
      answer = true;
    else if (!restart && !std::strcmp(argv[i], "--restart"))
      restart = true;
    else {
      std::fprintf(stderr, "Usage: xpp_rtc_echo [--answer] [--restart]\n");
      return 2;
    }
  }
  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) {
    std::fprintf(stderr, "runtime: %s\n", xpp::runtime_error_message(runtime.unwrap_err()));
    return 1;
  }
  return runtime->block_on(run, answer, restart);
}
