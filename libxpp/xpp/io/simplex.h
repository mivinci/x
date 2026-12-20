/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * simplex.h - xpp::io::simplex(): unidirectional in-memory pipe.
 *
 * Returns a reader/writer pair backed by a single RingBuf. Like
 * Go's io.Pipe — write on one end, read on the other. Simpler than
 * duplex() which provides bidirectional communication.
 *
 * Endpoints share one event loop. Each direction supports a single
 * pending read and a single pending write. Keep byte buffers alive
 * through completion and check the count returned by a short write.
 */

#ifndef XPP_IO_SIMPLEX_H
#define XPP_IO_SIMPLEX_H

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/arc.h>
#include <xpp/io/ring_buf.h>
#include <xpp/promise.h>

namespace xpp {
namespace io {

/* ── Class declarations ─────────────────────────────────────────────── */

class SimplexWriter;

/**
 * @brief Read half of a simplex pipe. Reads data written by SimplexWriter.
 *
 * Single class definition shared by both C++20 and C++11 builds.
 * m_dup uses xpp::Arc (atomic refcount).
 */
class SimplexReader {
public:
  /** @brief Read up to len bytes into buf. Suspends when empty. */
  Promise<ssize_t> read(void *buf, size_t len);

private:
  friend class SimplexWriter;
  friend std::pair<SimplexReader, SimplexWriter> simplex(size_t size);
  Arc<_::RingBuf>                                m_dup;
  explicit SimplexReader(Arc<_::RingBuf> dup) : m_dup(std::move(dup)) {}
};

/**
 * @brief Write half of a simplex pipe. Data written becomes readable.
 */
class SimplexWriter {
public:
  /** @brief Write up to len bytes from buf. Suspends when full. */
  Promise<ssize_t> write(const void *buf, size_t len);

  /** @brief No-op — simplex data is always "flushed" on write. */
  Promise<void> flush() {
    return xpp::resolve();
  }

  /** @brief Close the write end, waking blocked readers/writers. */
  void close();

private:
  friend class SimplexReader;
  friend std::pair<SimplexReader, SimplexWriter> simplex(size_t size);
  Arc<_::RingBuf>                                m_dup;
  explicit SimplexWriter(Arc<_::RingBuf> dup) : m_dup(std::move(dup)) {}
};

inline void SimplexWriter::close() {
  if (m_dup) m_dup->close();
}

inline Promise<ssize_t> SimplexReader::read(void *buf, size_t len) {
  if (!m_dup) return xpp::resolve<ssize_t>(-1);
  if (!len) return xpp::resolve<ssize_t>(0);
  return _::operation<ssize_t, _::PipeRead<_::RingBuf>>(m_dup, *m_dup, buf, len);
}

inline Promise<ssize_t> SimplexWriter::write(const void *buf, size_t len) {
  if (!m_dup) return xpp::resolve<ssize_t>(-1);
  if (!len) return xpp::resolve<ssize_t>(0);
  return _::operation<ssize_t, _::PipeWrite<_::RingBuf>>(m_dup, *m_dup, buf, len);
}

inline std::pair<SimplexReader, SimplexWriter> simplex(size_t size) {
  auto dup = Arc<_::RingBuf>::make(size);
  return {SimplexReader(dup), SimplexWriter(std::move(dup))};
}

} // namespace io
} // namespace xpp

#endif // XPP_IO_SIMPLEX_H
