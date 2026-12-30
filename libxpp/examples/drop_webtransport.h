/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_EXAMPLES_DROP_WEBTRANSPORT_H
#define XPP_EXAMPLES_DROP_WEBTRANSPORT_H

#ifdef X_HAS_WEBTRANSPORT

#include "drop_transfer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/io/error.h>
#include <xpp/io/utils.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/stream/core.h>
#include <xpp/string.h>
#include <xpp/vec.h>
#include <xpp/void.h>
#include <xpp/webtransport.h>

namespace example {
namespace _ {

class WebTransfer {
  using Reply    = xpp::Promise<xpp::String>;
  using Incoming = xpp::webtransport::Result<xpp::webtransport::RecvStream>;
  enum : size_t {
    kChunk  = 65536,
    kRanges = 4
  };

public:
  WebTransfer(xpp::webtransport::Session session, xpp::Arc<Share> share, xpp::Bytes key)
      : m_session(std::move(session)), m_share(std::move(share)), m_key(std::move(key)),
        m_uploads(m_session.incoming_uni()) {}

  WebTransfer(WebTransfer &&) = default;

  ~WebTransfer() {
    if (m_share && m_admitted) m_share->busy = false;
  }

  xpp::Promise<bool> operator()() {
    // Leave room between the page's 20 s keepalive and QUIC's 30 s idle
    // timeout. A batch gets its own deadline even after a long idle read.
    auto read = m_control ? read_line() : accept_control();
    return xpp::timeout(m_admitted ? kTimeout : 5000, std::move(read))
      .then([this](xpp::Option<xpp::Void> ready) {
        if (!m_control) return xpp::resolve(false);
        if (!ready) return send(text(m_admitted ? "error Timeout" : "error Unauthorized"));
        if (!m_used) return finish_control();
        return xpp::timeout(kTimeout, request()).then([this](xpp::Option<xpp::String> response) {
          return send(std::move(response).unwrap_or_else([] { return text("error Timeout"); }));
        });
      });
  }

private:
  static constexpr uint64_t kTimeout = 25000;

  xpp::Promise<void> accept_control() {
    return m_session.incoming_bi().next_result().then(
      [this](xpp::webtransport::Result<xpp::Option<xpp::webtransport::BiStream>> incoming) {
        XPP_IF_OK(stream, incoming) {
          m_control = std::move(*stream);
          if (m_control) return read_line();
        }
        return xpp::resolve();
      });
  }

  xpp::Promise<bool> send(xpp::String response) {
    m_reply = std::move(response);
    m_reply.push('\n');
    auto write = xpp::io::write_all(m_control.unwrap(), m_reply.as_bytes().data(), m_reply.len());
    return xpp::timeout(5000, std::move(write))
      .then([this](xpp::Option<xpp::io::Result<void>> sent) {
        XPP_IF_SOME(result, sent) {
          if (*result) return m_reply.starts_with("error ") ? finish_control() : xpp::resolve(true);
        }
        return xpp::resolve(false);
      });
  }

  xpp::Promise<bool> finish_control() {
    // Closing CONNECT resets streams with unsent bytes. Give the final
    // control line a bounded chance to reach the peer first.
    auto &control = m_control.unwrap();
    if (!control.finish() || !control.buffered()) return xpp::resolve(false);
    auto drain = xpp::repeat_while(
      [&control] { return xpp::after(10).then([&control] { return control.buffered() != 0; }); });
    return xpp::timeout(1000, std::move(drain)).then([](xpp::Option<xpp::Void>) { return false; });
  }

  xpp::Promise<void> read_line() {
    m_used = 0;
    return xpp::repeat_while([this] {
      auto *start = m_line + m_used;
      return m_control.unwrap()
        .read(start, sizeof(m_line) - m_used)
        .then([this, start](xpp::io::Result<size_t> n) {
          XPP_IF_OK(count, n) {
            m_used += *count;
            return *count && m_used < sizeof(m_line) && !std::memchr(start, '\n', *count);
          }
          return false;
        });
    });
  }

  Reply request() {
    // Bytes beyond the first LF would start a second outstanding request.
    if (std::memchr(m_line, '\n', m_used) == m_line + m_used - 1) {
      XPP_IF_OK(line, xpp::String::from_utf8(m_line, m_used - 1)) {
        if (!m_admitted) return login(*line);
        uint64_t length = 0;
        if (line->starts_with("data ") && m_uploading && Transfer::number(*line, 5, length) &&
            length && length <= kChunk)
          return upload(static_cast<size_t>(length));
        auto pending = xpp::resolve(std::move(*line)).then([this](xpp::String command) {
          return handle(command);
        });
        return reject_extra(std::move(pending));
      }
    }
    return reply(m_admitted ? "error Invalid command" : "error Unauthorized");
  }

  Reply login(const xpp::String &line) {
    if (line.len() != 32 || line.as_bytes() != m_key.as_span()) return reply("error Unauthorized");
    if (m_share->busy) return reply("error Busy");
    m_share->busy = m_admitted = true;
    XPP_IF_OK(hello, m_share->hello()) {
      return xpp::resolve(std::move(*hello));
    }
    return reply("error Cannot describe file");
  }

  // A payload may arrive before its data line. Once paired, any further
  // stream before the reply is surplus and must never feed another batch.
  Reply reject_extra(Reply operation) {
    auto extra = m_uploads.next().then(
      [](xpp::Option<Incoming>) { return text("error Unexpected file data"); });
    return xpp::race(std::move(extra), std::move(operation));
  }

  Reply handle(const xpp::String &line) {
    if (line == "ping") return reply("pong");
    if (line == "cancel get") return reply("cancelled");
    if (line.starts_with("cancel ") && Transfer::valid_id(line.as_bytes().subspan(7))) {
      const auto result = m_share->files.cancel(line.as_str().substr(7));
      // A retry from another tab must leave this session's data and finish valid.
      if (result != DropFiles::CancelResult::NoMatch) m_uploading = false;
      return reply(result == DropFiles::CancelResult::Published ? "done" : "cancelled");
    }
    if (line == "finish" && m_uploading) {
      m_uploading = false;
      return m_share->files.finish().then([](xpp::io::Result<void> saved) {
        return text(saved ? "done" : "error Cannot save file");
      });
    }

    uint64_t value = 0;
    if (line.starts_with("get ") && Transfer::number(line, 4, value)) return download(value);
    if (m_share->info.receive && Transfer::parse_put(line, value)) {
      XPP_IF_OK(offset, m_share->files.begin(line.substr(4, 32), value)) {
        m_uploading = true;
        return xpp::resolve(marker("ack ", *offset));
      }
      if (m_share->files.has_upload()) return reply("error Upload conflict");
      return reply("error Cannot start upload");
    }
    return reply("error Invalid command");
  }

  static xpp::io::Error stream_error(const xpp::webtransport::Error &error) {
    return xpp::io::Error::from_xerrno(error.status);
  }

  // Each lazy operation owns the stream and both borrowed write buffers.
  struct Range {
    xpp::webtransport::SendStream output;
    xpp::Bytes                    data;
    uint64_t                      offset;
    char                          header[24];

    xpp::Promise<xpp::io::Result<void>> operator()() {
      auto n =
        std::snprintf(header, sizeof(header), "%llu\n", static_cast<unsigned long long>(offset));
      return xpp::io::write_all(output, header, static_cast<size_t>(n))
        .and_then([this] { return xpp::io::write_all(output, data.data(), data.size()); })
        .and_then([this] { return output.finish().map_err(stream_error); });
    }
  };

  xpp::Promise<xpp::io::Result<void>> send_range(uint64_t offset) {
    const auto length =
      static_cast<size_t>(std::min<uint64_t>(kChunk, m_share->info.size - offset));
    return m_share->files.read(offset, length)
      .and_then([this, offset](xpp::Bytes data) {
        return m_session.open_uni()
          .map_err(stream_error)
          .and_then([offset, data](xpp::webtransport::SendStream output) mutable {
            return xpp::lazy(Range{std::move(output), std::move(data), offset, {}});
          });
      })
      .map_ok([this, offset, length] { progress("get ", offset + length); });
  }

  Reply download(uint64_t offset) {
    const auto size = m_share->info.size;
    if (m_share->info.name.empty() || offset >= size) return reply("error Invalid read offset");
    const auto end   = std::min<uint64_t>(size, offset + kRanges * kChunk);
    size_t     count = 0;
    for (auto at = offset; at < end; at += kChunk)
      m_offsets[count++] = at;
    return xpp::for_each_concurrent(m_offsets, m_offsets + count, kRanges,
                                    [this](uint64_t at) { return send_range(at); })
      .then([end](xpp::io::Result<void> sent) {
        return sent ? marker("sent ", end) : text("error Cannot send file");
      });
  }

  struct Upload {
    WebTransfer                  &transfer;
    xpp::webtransport::RecvStream input;
    xpp::Vec<uint8_t>             bytes;
    uint8_t                       extra;

    Reply operator()() {
      // Only append after FIN. A short, reset or oversized stream leaves
      // the confirmed offset available for a fresh put.
      return xpp::io::read_exact(input, bytes.data(), bytes.len())
        .and_then([this] { return input.read(&extra, 1); })
        .then([this](xpp::io::Result<size_t> tail) {
          if (!tail || *tail) return reply("error Invalid file data");
          return transfer.append(xpp::Bytes::from(std::move(bytes)));
        });
    }
  };

  Reply upload(size_t length) {
    return m_uploads.next().then([this, length](xpp::Option<Incoming> incoming) {
      XPP_IF_SOME(stream, incoming) {
        XPP_IF_OK(input, *stream) {
          xpp::Vec<uint8_t> bytes;
          if (bytes.try_resize(length, 0))
            return reject_extra(xpp::lazy(Upload{*this, std::move(*input), std::move(bytes), 0}));
        }
      }
      return reply("error Cannot receive file");
    });
  }

  Reply append(xpp::Bytes bytes) {
    return m_share->files.append(std::move(bytes)).then([this](xpp::io::Result<uint64_t> saved) {
      XPP_IF_OK(offset, saved) {
        progress("put ", *offset);
        return marker("ack ", *offset);
      }
      return text("error Cannot write file");
    });
  }

  static xpp::String text(const char *value) {
    xpp::String line;
    line.push_str(value);
    return line;
  }

  static Reply reply(const char *value) {
    return xpp::resolve(text(value));
  }

  static xpp::String marker(const char *prefix, uint64_t offset) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%s%llu", prefix,
                  static_cast<unsigned long long>(offset));
    return text(buffer);
  }

  void progress(const char *prefix, uint64_t offset) {
    m_session.try_send_datagram(xpp::Bytes::from(marker(prefix, offset)));
  }

  xpp::webtransport::Session               m_session;
  xpp::Arc<Share>                          m_share;
  xpp::Bytes                               m_key;
  xpp::Stream<Incoming>                    m_uploads;
  xpp::Option<xpp::webtransport::BiStream> m_control;
  bool                                     m_admitted  = false;
  bool                                     m_uploading = false;
  char                                     m_line[128] = {};
  size_t                                   m_used      = 0;
  xpp::String                              m_reply;
  uint64_t                                 m_offsets[kRanges] = {};
};

} // namespace _

// The first poll waits for the control stream on Drop's single server loop.
// repeat_while drops its pending batch before the callable releases admission.
inline xpp::Promise<void> drop_webtransport(xpp::webtransport::Session session,
                                            xpp::Arc<Share> share, xpp::Bytes key) {
  return xpp::repeat_while(_::WebTransfer(std::move(session), std::move(share), std::move(key)));
}

} // namespace example

#endif // X_HAS_WEBTRANSPORT
#endif // XPP_EXAMPLES_DROP_WEBTRANSPORT_H
