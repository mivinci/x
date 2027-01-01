/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_EXAMPLES_DROP_TRANSFER_H
#define XPP_EXAMPLES_DROP_TRANSFER_H

#include "drop_files.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/arc.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/rtc/data_channel.h>
#include <xpp/rtc/message.h>
#include <xpp/rtc/types.h>
#include <xpp/serde/error.h>
#include <xpp/serde/json.h>
#include <xpp/serde/macros.h>
#include <xpp/span.h>

namespace example {

struct DropInfo {
  xpp::String name;
  uint64_t    size    = 0;
  bool        receive = false;
};

} // namespace example

XPP_SERDE(example::DropInfo, (name), (size), (receive))

namespace example {

struct Share {
  DropFiles files;
  DropInfo  info;
  bool      busy = false;

  xpp::Result<xpp::String, xpp::serde::Error> hello() {
    // A fresh tab should not offer another upload to an occupied path.
    // A reconnect with the original upload ID may still need its final ack.
    auto available = info;
    if (files.published()) available.receive = false;
    return xpp::serde::json::to_string(available);
  }
};

// One ordered channel, one request at a time. The browser retains the
// download offset. Only the host knows how much of an upload reached disk.
class Transfer {
public:
  Transfer(xpp::Arc<Share> share, xpp::rtc::DataChannel channel)
      : share(std::move(share)), channel(std::move(channel)) {}

  xpp::Promise<xpp::rtc::Result<void>> operator()(xpp::rtc::Result<xpp::rtc::Message> item) {
    if (!item) return xpp::resolve(xpp::rtc::Result<void>(xpp::err, item.unwrap_err()));
    const auto &message = item.unwrap();
    if (!message.is_text()) {
      if (!uploading || !message.data().size() || message.data().size() > chunk_size)
        return reply("error Unexpected file data");
      return share->files.append(message.data()).then(Acknowledge{channel});
    }

    auto frame = message.data().to_string();
    if (!frame) return reply("error Invalid command");
    const auto &command = frame.unwrap();
    if (command == "cancel") {
      uploading = false;
      // The file may already be in place if its final confirmation was lost.
      if (share->files.published()) return reply("done");
      share->files.reset();
      return reply("cancelled");
    }
    if (command == "finish" && uploading) {
      uploading   = false;
      auto output = channel;
      return share->files.finish().then([output](xpp::io::Result<void> result) {
        return output.send(xpp::rtc::Message::text(result ? "done" : "error Cannot save file"));
      });
    }

    uint64_t offset = 0;
    if (command.starts_with("get ") && number(command, 4, offset)) {
      if (share->info.name.empty() || offset >= share->info.size)
        return reply("error Invalid read offset");
      const size_t length =
        static_cast<size_t>(std::min<uint64_t>(chunk_size, share->info.size - offset));
      auto output = channel;
      return share->files.read(offset, length).then([output](xpp::io::Result<xpp::Bytes> result) {
        if (!result) return output.send(xpp::rtc::Message::text("error Cannot read file"));
        return output.send(xpp::rtc::Message::binary(std::move(result).unwrap()));
      });
    }
    // Bind every upload to a random ID for this exact File object. Neither
    // the command nor any data frame carries a destination path.
    if (share->info.receive && parse_put(command, offset)) {
      auto start = share->files.begin(command.substr(4, 32), offset);
      uploading  = start.is_ok();
      if (!uploading) return reply("error Cannot start upload. Cancel to discard a partial file.");
      return Acknowledge{channel}(std::move(start));
    }
    return reply("error Invalid command");
  }

  // JavaScript offsets must be exact integers.
  static constexpr uint64_t max_size = 9007199254740991ULL;

private:
  enum : size_t {
    chunk_size = 16 * 1024
  };

  struct Acknowledge {
    xpp::rtc::DataChannel                output;
    xpp::Promise<xpp::rtc::Result<void>> operator()(xpp::io::Result<uint64_t> offset) const {
      if (!offset) return output.send(xpp::rtc::Message::text("error Cannot write file"));
      char text[32];
      std::snprintf(text, sizeof(text), "ack %llu",
                    static_cast<unsigned long long>(offset.unwrap()));
      return output.send(xpp::rtc::Message::text(text));
    }
  };

public:
  static bool number(const xpp::String &line, size_t first, uint64_t &value) {
    if (line.len() <= first || line.len() - first > 16) return false;
    auto bytes = line.as_bytes();
    for (size_t i = first; i < bytes.size(); ++i) {
      if (bytes[i] < '0' || bytes[i] > '9') return false;
      value = value * 10 + bytes[i] - '0';
    }
    return value <= max_size;
  }

  static bool parse_put(const xpp::String &line, uint64_t &size) {
    auto bytes = line.as_bytes();
    return line.starts_with("put ") && bytes.size() >= 38 && bytes[36] == ' ' &&
           valid_id(bytes.subspan(4, 32)) && number(line, 37, size);
  }

  static bool valid_id(xpp::Span<const uint8_t> id) {
    if (id.size() != 32) return false;
    for (const auto c : id) {
      if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) return false;
    }
    return true;
  }

private:
  xpp::Promise<xpp::rtc::Result<void>> reply(const char *text) const {
    return channel.send(xpp::rtc::Message::text(text));
  }

  xpp::Arc<Share>       share;
  xpp::rtc::DataChannel channel;
  bool                  uploading = false;
};

inline xpp::Promise<void> transfer(xpp::Arc<Share> share, xpp::rtc::DataChannel channel) {
  auto hello = share->hello();
  if (!hello) return xpp::resolve();
  return channel.send(xpp::rtc::Message::text(std::move(hello).unwrap()))
    .and_then([share, channel]() { return channel.messages().for_each(Transfer(share, channel)); })
    .discard();
}

} // namespace example

#endif // XPP_EXAMPLES_DROP_TRANSFER_H
