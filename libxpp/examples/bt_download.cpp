/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <xpp/bt.h>
#if XPP_BT_EXAMPLE_UTP
#include <xpp/bt/utp.h>
#endif
#if XPP_BT_EXAMPLE_WEBTORRENT
#include <xpp/bt/webtorrent.h>
#endif

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/fs/file.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/vec.h>

namespace {

int failure(const xpp::bt::Error &error) {
  std::fprintf(stderr, "BT error %d in state %d (%s, errno %d)\n", static_cast<int>(error.kind),
               error.stage, xstrerror(error.cause), error.system_error);
  return 1;
}

bool is_magnet(const char *text) {
  for (const char *prefix = "magnet:?"; *prefix; ++prefix, ++text) {
    char c = *text;
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (c != *prefix) return false;
  }
  return true;
}

bool configure_peer(xpp::bt::ClientBuilder &builder, xpp::bt::AddOptions &options,
                    const char *text) {
#if XPP_BT_EXAMPLE_WEBTORRENT
  if (std::strcmp(text, "--webtorrent") == 0) {
    xpp::bt::WebTorrentOptions web;
    web.ice.include_loopback = true;
    builder.webtorrent(xpp::bt::webtorrent(std::move(web)));
    return true;
  }
#endif
  auto transport = xpp::bt::Transport::Tcp;
#if XPP_BT_EXAMPLE_UTP
  if (std::strncmp(text, "utp://", 6) == 0) {
    text += 6;
    transport = xpp::bt::Transport::Utp;
    builder.utp(xpp::bt::utp());
  }
#elif !XPP_BT_EXAMPLE_WEBTORRENT
  (void)builder;
#endif
  XPP_IF_OK(peer, xpp::net::SocketAddr::parse(text)) {
    options.peers.push(xpp::bt::Peer(*peer, transport));
    return true;
  }
  return false;
}

xpp::Promise<int> publish(xpp::Promise<xpp::bt::Result<xpp::bt::Torrent>> added) {
  return added
    .and_then([](xpp::bt::Torrent torrent) {
      return torrent.finished().map_ok(
        [torrent] { return torrent.stats().wanted_available_bytes; });
    })
    .then([](xpp::bt::Result<uint64_t> bytes) {
      if (!bytes) return failure(bytes.unwrap_err());
      std::printf("Published %llu bytes\n", static_cast<unsigned long long>(*bytes));
      return 0;
    });
}

xpp::Promise<int> download(xpp::bt::Client client, const char *source,
                           xpp::bt::AddOptions &options) {
  if (is_magnet(source)) {
    XPP_IF_OK(uri, xpp::String::from_utf8(source)) {
      return publish(client.add_magnet(std::move(*uri), std::move(options)));
    }
    return xpp::resolve(2);
  }
  // main owns the move-only options until block_on returns.
  return xpp::fs::read(source).then([client, &options](xpp::io::Result<xpp::Vec<uint8_t>> data) {
    if (!data) {
      std::fprintf(stderr, "Cannot read torrent file (errno %d)\n",
                   data.unwrap_err().raw_os_error());
      return xpp::resolve(1);
    }
    return publish(client.add_torrent(xpp::Bytes::from(std::move(*data)), std::move(options)));
  });
}

xpp::Promise<int> run(xpp::bt::ClientBuilder &builder, const char *source,
                      xpp::bt::AddOptions &options) {
  auto built = builder.build();
  if (!built) return xpp::resolve(failure(built.unwrap_err()));
  auto client = std::move(*built);
  return download(client, source, options)
    .into_result()
    .then([client](xpp::Result<int, xpp::AsyncError> status) {
      client.close();
      return client.closed().then([status](xpp::bt::Result<void> closed) {
        if (!closed) return failure(closed.unwrap_err());
        return status.unwrap_or(1);
      });
    });
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 3 || argc > 4) {
    std::fprintf(stderr, "usage: xpp_bt_download TORRENT_OR_MAGNET DIRECTORY "
                         "[IP:PORT"
#if XPP_BT_EXAMPLE_UTP
                         " | utp://IP:PORT"
#endif
#if XPP_BT_EXAMPLE_WEBTORRENT
                         " | --webtorrent"
#endif
                         "]\n");
    return 2;
  }
  xpp::bt::AddOptions options;
#ifdef _WIN32
  auto directory = xpp::String::from_utf8(argv[2]);
  if (!directory) return 2;
  options.directory = xpp::PathBuf::from_string(*directory);
#else
  options.directory = xpp::PathBuf(argv[2]);
#endif
  auto builder = xpp::bt::Client::builder();
  if (argc == 4 && !configure_peer(builder, options, argv[3])) return 2;
  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) {
    std::fprintf(stderr, "Runtime startup failed (%s)\n",
                 xpp::runtime_error_message(runtime.unwrap_err()));
    return 1;
  }
  auto result = runtime->block_on([&] { return run(builder, argv[1], options).into_result(); });
  return result.unwrap_or(1);
}
