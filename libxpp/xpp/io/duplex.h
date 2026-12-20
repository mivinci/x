/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * duplex.h - xpp::io::duplex(): in-memory bidirectional pipe.
 *
 * Returns a pair of DuplexStreams connected by two internal RingBuf
 * instances. Each half satisfies both AsyncReader and AsyncWriter —
 * writing to one side makes data readable on the other, emulating
 * a pair of connected sockets.
 *
 * Like tokio's DuplexStream or Go's net.Pipe.
 *
 * Endpoints share one event loop. Each direction supports a single
 * pending read and a single pending write. Keep byte buffers alive
 * through completion and check the count returned by a short write.
 */

#ifndef XPP_IO_DUPLEX_H
#define XPP_IO_DUPLEX_H

#include <sys/types.h>

#include <cstddef>
#include <utility>

#include <xpp/arc.h>
#include <xpp/io/ring_buf.h>
#include <xpp/promise.h>

namespace xpp {
namespace io {

/* ── DuplexBuf ─────────────────────────────────────────────────────── */

namespace _ {

/** @brief Two RingBuf instances, one per direction. */
struct DuplexBuf {
  RingBuf buf[2];

  explicit DuplexBuf(size_t size) : buf{RingBuf(size), RingBuf(size)} {}
};

} // namespace _

/* ── Class declaration ─────────────────────────────────────────────── */

/**
 * @brief One half of a duplex pipe. Satisfies AsyncReader and AsyncWriter.
 *
 * Writing to this side makes data readable on the other side, and
 * vice versa — like a connected socket pair. Each side has its own
 * RingBuf for incoming data.
 */
class DuplexStream {
public:
  DuplexStream(DuplexStream &&) noexcept            = default;
  DuplexStream &operator=(DuplexStream &&) noexcept = default;
  DuplexStream(const DuplexStream &)                = delete;
  DuplexStream &operator=(const DuplexStream &)     = delete;

  ~DuplexStream() = default;

  /** @brief Read data written by the other side. Suspends when empty. */
  Promise<ssize_t> read(void *buf, size_t len);

  /** @brief Write up to len bytes to the other side. Suspends when full. */
  Promise<ssize_t> write(const void *buf, size_t len);

  /** @brief No-op — duplex data is always "flushed" on write. */
  Promise<void> flush() {
    return xpp::resolve();
  }

  /** @brief Close our write direction. The other side sees EOF on read. */
  void close();

private:
  friend std::pair<DuplexStream, DuplexStream> duplex(size_t size);

  Arc<_::DuplexBuf> m_dup;
  int               m_idx = 0;

  DuplexStream(Arc<_::DuplexBuf> dup, int idx) : m_dup(std::move(dup)), m_idx(idx) {}

  /** My inbound buffer (read side). */
  _::RingBuf &my_buf() {
    return m_dup->buf[m_idx];
  }
  /** The other side's inbound buffer (my write target). */
  _::RingBuf &other_buf() {
    return m_dup->buf[1 - m_idx];
  }
};

inline void DuplexStream::close() {
  if (m_dup) other_buf().close();
}

inline Promise<ssize_t> DuplexStream::read(void *buf, size_t len) {
  if (!m_dup) return xpp::resolve<ssize_t>(-1);
  if (!len) return xpp::resolve<ssize_t>(0);
  return _::operation<ssize_t, _::PipeRead<_::DuplexBuf>>(m_dup, my_buf(), buf, len);
}

inline Promise<ssize_t> DuplexStream::write(const void *buf, size_t len) {
  if (!m_dup) return xpp::resolve<ssize_t>(-1);
  if (!len) return xpp::resolve<ssize_t>(0);
  return _::operation<ssize_t, _::PipeWrite<_::DuplexBuf>>(m_dup, other_buf(), buf, len);
}

inline std::pair<DuplexStream, DuplexStream> duplex(size_t size) {
  auto dup = Arc<_::DuplexBuf>::make(size);
  return {DuplexStream(dup, 0), DuplexStream(std::move(dup), 1)};
}

} // namespace io
} // namespace xpp

#endif // XPP_IO_DUPLEX_H
