/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * buf_reader.h - xpp::io::BufReader<R>: buffered async reader.
 *
 * Wraps any AsyncReader (TcpStream, fs::File, etc.) with an 8KB
 * internal buffer. Reads drain buffered bytes first. With an empty buffer,
 * a request of at least 8 KiB goes directly to the inner reader.
 *
 * Primary use case: byte-at-a-time parsing over TCP (HTTP headers,
 * framed protocols) where calling read() directly on TcpStream
 * would create one Promise-chain node per byte. BufReader amortizes
 * these into ~8KB chunks.
 *
 * Composable: BufReader satisfies the AsyncReader concept, so it
 * works with io::read_all, io::copy, or nested in another BufReader.
 * Takes ownership of the inner reader via move semantics.
 *
 * Each pending operation retains the reader and buffer. The caller
 * supplies a writable destination that stays valid until completion.
 */

#ifndef XPP_IO_BUF_READER_H
#define XPP_IO_BUF_READER_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/arc.h>
#include <xpp/io/utils.h>

namespace xpp {
namespace io {

/**
 * @brief Buffered async reader.
 *
 * Maintains an 8KB internal buffer (`_::kBufSize`). The first call
 * to read() fills the buffer from the inner reader. Subsequent small
 * reads drain the buffer with zero additional I/O. When the buffer
 * is empty, it refills from the inner reader. Large reads (>= 8KB)
 * skip the buffer entirely after draining any pending data.
 *
 * @tparam R An asynchronous reader. Read failures propagate through io::Result.
 *
 * Usage:
 * @code
 *   auto conn = co_await TcpStream::connect("host:port");
 *   BufReader<TcpStream> buf(std::move(conn).unwrap());
 *
 *   // Byte-at-a-time parsing using the buffer
 *   char c; co_await buf.read(&c, 1);   // fills buffer from TCP
 *   char d; co_await buf.read(&d, 1);   // copies from buffer
 *
 *   // Composable with other io utilities
 *   auto all = co_await io::read_all(buf);
 * @endcode
 */
template <class R> class BufReader {
public:
  /** @brief Wrap an existing reader (takes ownership). */
  explicit BufReader(R reader) : m_inner(Arc<Inner>::make(std::move(reader))) {}

  BufReader(BufReader &&) noexcept            = default;
  BufReader &operator=(BufReader &&) noexcept = default;
  BufReader(const BufReader &)                = delete;
  BufReader &operator=(const BufReader &)     = delete;

  ~BufReader() = default;

  /**
   * @brief Read up to `len` bytes into `buf`.
   *
   * Three paths:
   *   1. Buffered data available → copy + resolve (zero I/O).
   *   2. len >= 8KB → bypass buffer, read directly from inner.
   *   3. Buffer empty → refill from inner reader, then copy.
   */
  Promise<Result<size_t>> read(void *buf, size_t len) {
    if (!m_inner) return xpp::resolve(Result<size_t>(err, Error::from_errno(EBADF)));
    return _::operation<Result<size_t>, Read>(m_inner, buf, len);
  }

  /** @brief Access the inner reader (non-const). */
  R &inner() {
    return m_inner->reader;
  }

  /** @brief Access the inner reader (const). */
  const R &inner() const {
    return m_inner->reader;
  }

private:
  struct Inner;
  using Read = _::BufferedIo<Inner, void *>;

  struct Inner {
    explicit Inner(R &&reader) : reader(std::move(reader)) {}

    Option<Result<size_t>> transfer(const PromiseContext &cx, _::PendingIo &pending, void *dst,
                                    size_t len) {
      if (!len) return Result<size_t>(ok, 0);
      if (buffer.pos == buffer.end) {
        if (len >= _::kBufSize) return pending.read(cx, reader, dst, len);
        auto n = pending.read(cx, reader, buffer.data, sizeof(buffer.data));
        if (!n || !n.unwrap() || !*n.unwrap()) return n;
        buffer.pos = 0;
        buffer.end = *n.unwrap();
      }
      size_t available = buffer.end - buffer.pos;
      size_t count     = len < available ? len : available;
      std::memcpy(dst, buffer.data + buffer.pos, count);
      buffer.pos += count;
      return Result<size_t>(ok, count);
    }

    R         reader;
    _::Buffer buffer;
    Read     *active = nullptr;
  };
  Arc<Inner> m_inner;
};

} // namespace io
} // namespace xpp

#endif // XPP_IO_BUF_READER_H
