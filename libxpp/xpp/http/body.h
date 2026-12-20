/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * body.h - xpp::http::Body: HTTP message body.
 *
 * Three states: Empty, Once (a single Bytes), Channel (a stream of Bytes
 * fed by an mpsc::Receiver).
 *
 * Satisfies the AsyncReader concept: read(void*, size_t) → Promise<ssize_t>.
 * Empty returns 0 (EOF) immediately. Once slices the stored bytes.
 * Channel drains buffered chunks first, then awaits the receiver.
 *   - If a chunk is larger than the requested buffer, only len bytes are
 *     copied out and the remainder is kept in m_pending for the next read.
 *   - channel close reports EOF or a recorded transfer failure.
 *
 * Convenience aggregators:
 *   bytes() → Promise<Result<Bytes>>   — io::read_all + Bytes::from
 *   text()  → Promise<Result<String>> — bytes() + Bytes::to_string
 *
 * Mirrors hyper::Body. C++11-compatible. Header-only.
 */

#ifndef XPP_HTTP_BODY_H
#define XPP_HTTP_BODY_H

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/enum.h>
#include <xpp/http/error.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/sync/mpsc.h>
#include <xpp/vec.h>

// For io::read_all and io::copy — body.h needs them to implement bytes().
// They are templates and will be instantiated with Body as R.
#include <xpp/io/utils.h>

namespace xpp {
namespace http {

namespace _ {
struct ReqState;
}

/**
 * @brief HTTP message body. Empty / Once / Channel.
 *
 * @code
 *   // From a static buffer
 *   Body b = Body::from(Bytes::from("hello"));
 *
 *   // From a streaming source (e.g. xHttpClient on_data callback)
 *   auto channel = sync::mpsc::channel<Bytes>(64);
 *   Body stream = Body::from_channel(std::move(channel.second));
 *   channel.first.try_send(Bytes::from("chunk")).unwrap();
 *   channel.first.close();
 *
 *   // Read it
 *   char  buf[1024];
 *   ssize_t n = stream.read(buf, sizeof(buf)).await();
 *   // n == 0 means EOF
 *
 *   // Consume the separate static body as UTF-8 text
 *   String text = b.text().await().unwrap();
 * @endcode
 */
class Body {
public:
  /** @brief Construct an empty body (EOF on first read). */
  Body()                        = default;
  Body(const Body &)            = delete;
  Body &operator=(const Body &) = delete;

  /* ── Factories ─────────────────────────────────────────────────── */

  /** @brief Empty body. read() returns 0 (EOF) immediately. */
  static Body empty() {
    return Body();
  }

  /** @brief A body holding a single Bytes buffer. Read drains it. */
  static Body from(Bytes bytes) {
    if (bytes.size() == 0) return Body();
    Body b;
    b.m_storage = xpp::some(Storage(std::move(bytes)));
    return b;
  }

  /** @brief Convenience: take ownership of a Vec<uint8_t>. */
  static Body from(Vec<uint8_t> bytes) {
    return from(Bytes::from(std::move(bytes)));
  }

  /** @brief Convenience: from a UTF-8 String. */
  static Body from(String text) {
    return from(Bytes::from(std::move(text)));
  }

  /** @brief Convenience: from a C string (no trailing NUL). */
  static Body from(const char *text) {
    return from(Bytes::from(text));
  }

  /**
   * @brief A streaming body fed by an mpsc::Receiver<Bytes>.
   *
   * Empty chunks free a slot like any other chunk. When the channel closes
   * (recv() returns None), read() returns 0 for EOF or -1 on transfer failure.
   *
   * @param rx Receiver moved into the body.
   * @param on_drain Optional callback invoked on the reader's thread
   *        each time a chunk is removed, including an empty chunk.
   * @param xfer_error Optional shared error written by the transfer
   *        owner before closing the channel. If the transfer failed,
   *        the reader reports the error after draining buffered data.
   * @return A body that owns the receiver.
   */
  static Body from_channel(sync::mpsc::Receiver<Bytes> rx,
                           std::function<void()>       on_drain   = std::function<void()>(),
                           Arc<Option<Error>>          xfer_error = Arc<Option<Error>>::make()) {
    Body b;
    b.m_on_drain   = std::move(on_drain);
    b.m_xfer_error = std::move(xfer_error);
    b.m_storage    = xpp::some(Storage(std::move(rx)));
    return b;
  }

  ~Body() = default; // Enum + Option handle destruction

  /* ── Move constructor / assignment ──────────────────────────────── */

  Body(Body &&) noexcept            = default;
  Body &operator=(Body &&) noexcept = default;

  /* ── AsyncReader concept ──────────────────────────────────────── */

  /**
   * @brief Read up to @p len bytes into @p buf.
   *
   * Returns a Promise<ssize_t>:
   *   - n > 0: n bytes were read into @p buf.
   *   - n == 0: EOF (no more data).
   *   - n < 0: the transfer ended with an error.
   *
   * The promise may be Pending if the Channel has no buffered chunk yet;
   * the calling fiber/coroutine is suspended until a chunk arrives or
   * the sender closes the channel.
   *
   * The first poll starts the read. Dropping an unpolled read leaves the
   * body and destination untouched. Keep both alive and in place until
   * completion or cancellation. bytes() and text() take ownership instead.
   */
  Promise<ssize_t> read(void *buf, size_t len);

  /* ── Convenience aggregators ─────────────────────────────────── */

  /**
   * @brief Consume the entire body into a single Bytes.
   *
   * Uses io::read_all internally and returns the recorded body error
   * if the stream failed before EOF.
   *
   * After this call, the Body is consumed (reads will return 0).
   */
  Promise<http::Result<Bytes>> bytes() {
    if (m_storage && m_storage.unwrap().is<ClosedChannel>()) {
      m_storage = none;
      if (channel_eof() < 0) return xpp::resolve(http::Result<Bytes>(xpp::err, m_error.unwrap()));
      return xpp::resolve(http::Result<Bytes>(xpp::ok, std::move(m_pending)));
    }
    // Move *this into an Arc<Body> so the reader stays alive across the
    // async read loop. `io::read_all(*this)` only stores a reference; if
    // the Body is a temporary (e.g. `Response::bytes()` → `into_body().bytes()`)
    // it would be destroyed before the promise resolves. Holding `self`
    // in the .then() capture extends its lifetime to the full Promise chain.
    Arc<Body> self = Arc<Body>::make(std::move(*this));
    return io::read_all(*self).then([self](Vec<uint8_t> v) {
      if (self->m_error.is_some()) {
        return http::Result<Bytes>(xpp::err, self->m_error.unwrap());
      }
      return http::Result<Bytes>(xpp::ok, Bytes::from(std::move(v)));
    });
  }

  /**
   * @brief Consume the entire body and decode as UTF-8.
   *
   * Returns Err(Error{Kind::Body, ...}) if the body is not valid UTF-8.
   */
  Promise<http::Result<String>> text() {
    // bytes() keeps the body alive until the read chain completes.
    return bytes().then([](http::Result<Bytes> r) -> http::Result<String> {
      return r.and_then([](Bytes b) {
        return b.to_string().map_err([](Utf8Error) {
          return Error(Error::Kind::Body, String::from_utf8("invalid UTF-8 in body").unwrap());
        });
      });
    });
  }

  /* ── Observers ─────────────────────────────────────────────────── */

  /** @brief True if the body has no data (Empty kind or exhausted). */
  bool is_empty() const noexcept {
    return m_storage.is_none();
  }

  /** @brief True if the body is fed by a streaming channel. */
  bool is_channel() const noexcept {
    return m_storage && !m_storage.unwrap().is<Bytes>();
  }

  /**
   * @brief Take the stored bytes of a Once body, leaving the Body empty.
   *
   * Returns an empty Bytes for an Empty body, and an empty Bytes for a
   * Channel body (which must be drained asynchronously via read()/bytes()).
   * Used by Client::send to feed libcurl's synchronous upload callback.
   */
  Bytes into_once_bytes() noexcept {
    if (m_storage.is_none()) return Bytes();
    Storage &s = m_storage.unwrap();
    if (!s.is<Bytes>()) return Bytes();
    Bytes b   = std::move(s.get<Bytes>());
    m_storage = none;
    return b;
  }

private:
  friend struct _::ReqState;

  // A server upload may reach EOF before the handler starts. Preserve
  // channel semantics for forwarding, partial reads and into_once_bytes().
  struct ClosedChannel {};
  using Storage = Enum<Bytes, sync::mpsc::Receiver<Bytes>, ClosedChannel>;

  static Body closed_channel(Bytes remaining, Arc<Option<Error>> error) {
    Body body;
    body.m_storage    = xpp::some(Storage(ClosedChannel{}));
    body.m_pending    = std::move(remaining);
    body.m_xfer_error = std::move(error);
    return body;
  }

  // None = Empty; Some(Once|Channel) holds the active source.
  Option<Storage> m_storage;

  // Backpressure hook: fired after each successful recv (see from_channel).
  std::function<void()> m_on_drain;

  // Transfer-error flag (shared via Arc, see from_channel). Written by the transfer
  // owner; read at channel EOF. When set, read() returns -1 instead of 0.
  Option<Arc<Option<Error>>> m_xfer_error;
  Option<Error>              m_error; // surfaced to bytes()/text()

  // In Channel mode: leftover bytes from a chunk larger than the read
  // buffer. Drained first on the next read() before consulting m_rx.
  Bytes m_pending;

  /**
   * @brief Channel EOF handling: 0 for a clean close, -1 if the shared
   * transfer-error flag was set (recording the error for bytes()/text()).
   */
  ssize_t channel_eof() noexcept {
    const auto *error = m_xfer_error.as_deref();
    if (error && error->is_some()) {
      m_error = xpp::some(error->unwrap());
      return -1;
    }
    return 0;
  }

  /// Copy up to @p len bytes from a Once body, advancing its cursor.
  ssize_t read_once(Bytes &once, void *buf, size_t len) noexcept {
    size_t n = once.size() < len ? once.size() : len;
    if (n == 0) {
      m_storage = none;
      return 0;
    }
    std::memcpy(buf, once.data(), n);
    once = once.slice_from(n);
    if (once.size() == 0) m_storage = none;
    return static_cast<ssize_t>(n);
  }

  /// Drain leftover bytes from a chunk larger than the read buffer.
  ssize_t drain_pending(void *buf, size_t len) noexcept {
    size_t n = m_pending.size() < len ? m_pending.size() : len;
    std::memcpy(buf, m_pending.data(), n);
    m_pending = m_pending.slice_from(n);
    return static_cast<ssize_t>(n);
  }

  /// Copy up to @p len bytes from a received chunk, stashing the rest.
  ssize_t take_chunk(const Bytes &chunk, void *buf, size_t len) noexcept {
    size_t n = chunk.size() < len ? chunk.size() : len;
    std::memcpy(buf, chunk.data(), n);
    if (n < chunk.size()) m_pending = chunk.slice_from(n);
    return static_cast<ssize_t>(n);
  }
};

inline Promise<ssize_t> Body::read(void *buf, size_t len) {
  if (len == 0 || m_storage.is_none()) return xpp::resolve<ssize_t>(0);

  struct Read final : xpp::_::PromiseNode<ssize_t> {
    Read(Body &body, void *buf, size_t len) : body(body), buf(buf), len(len) {}

    Option<ssize_t> poll(const PromiseContext &cx) override {
      if (!body.m_storage) return 0;
      auto &source = body.m_storage.unwrap();
      if (source.is<Bytes>()) return body.read_once(source.get<Bytes>(), buf, len);
      if (body.m_pending.size()) return body.drain_pending(buf, len);
      if (source.is<ClosedChannel>()) return body.channel_eof();
      auto &rx = source.get<sync::mpsc::Receiver<Bytes>>();
      // A zero-byte message is not EOF. Bound the work if a producer
      // continually supplies empty chunks.
      for (unsigned i = 0; i < 64; ++i) {
        if (!pending) pending = xpp::_::_extract_node(rx.recv());
        auto next = pending->poll(cx);
        if (!next) return none;
        pending.reset();
        auto &chunk = next.unwrap();
        if (!chunk) return body.channel_eof();
        if (body.m_on_drain) body.m_on_drain();
        if (!chunk.unwrap().empty()) return body.take_chunk(chunk.unwrap(), buf, len);
      }
      cx.waker().wake();
      return none;
    }

    Body                                 &body;
    void                                 *buf;
    size_t                                len;
    xpp::_::OwnPromiseNode<Option<Bytes>> pending;
  };

  return io::_::operation<ssize_t, Read>(*this, buf, len);
}

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_BODY_H
